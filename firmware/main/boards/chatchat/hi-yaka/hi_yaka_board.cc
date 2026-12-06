#include "application.h"
#include "backlight.h"
#include "codecs/box_audio_codec.h"
#include "codecs/dummy_audio_codec.h"
#include "config.h"
#include "display/lcd_display.h"
#include "hi_yaka_adc.h"
#include "hi_yaka_audio_ab.h"
#include "hi_yaka_barge_in.h"
#include "hi_yaka_expander_lcd_io.h"
#include "hi_yaka_feedback.h"
#include "hi_yaka_input.h"
#include "hi_yaka_launcher.h"
#include "hi_yaka_pca9557.h"
#include "hi_yaka_pn532.h"
#include "hi_yaka_qmi8658a.h"
#include "hi_yaka_storage.h"
#include "hi_yaka_tf_player.h"
#include "hi_yaka_wav_writer.h"
#include "recording_store.h"
#include "runtime_adapter.h"
#include "wifi_board.h"

#include <inttypes.h>
#include <sys/stat.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <sdkconfig.h>
#if CONFIG_HI_YAKA_FIRST_ARTICLE
#include <esp_crc.h>
#include <mbedtls/base64.h>
#include <unistd.h>
#endif
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#if CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS
#include <driver/pulse_cnt.h>
#include <esp_rom_sys.h>
#endif
#include <esp_err.h>
#include <esp_flash.h>
#include <esp_heap_caps.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <esp_random.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
#include <esp_vfs_fat.h>
#include <dirent.h>
#include <freertos/stream_buffer.h>
#include <wifi_manager.h>
#endif

#define TAG "HiYaKa"

#if !defined(CONFIG_IDF_TARGET_ESP32C6) || !CONFIG_IDF_TARGET_ESP32C6
#error "hi-yaka is defined only for ESP32-C6"
#endif

#if defined(CONFIG_SPIRAM) && CONFIG_SPIRAM
#error "ESP32-C6 does not support external PSRAM; hi-yaka must remain a no-PSRAM build"
#endif

namespace {

struct ExpectedI2cDevice {
    uint8_t address;
    const char* name;
};

constexpr std::array<ExpectedI2cDevice, 5> kExpectedI2cDevices = {{
    {YAKA_ES8311_I2C_ADDRESS, "ES8311"},
    {YAKA_PCA9557_I2C_ADDRESS, "PCA9557"},
    {YAKA_PN532_I2C_ADDRESS, "PN532"},
    {YAKA_ES7210_I2C_ADDRESS, "ES7210"},
    {YAKA_QMI8658A_I2C_ADDRESS, "QMI8658A"},
}};

const char* PhysicalKeyName(hi_yaka::PhysicalKey key) {
    constexpr std::array<const char*, 8> kNames = {{
        "UP", "DOWN", "LEFT", "RIGHT", "ACT_A", "ACT_B", "PWR_A", "PWR_B",
    }};
    const auto index = static_cast<std::size_t>(key);
    return index < kNames.size() ? kNames[index] : "UNKNOWN";
}

const char* NfcPollResultName(HiYaKaNfcPollResult result) {
    switch (result) {
        case HiYaKaNfcPollResult::kFound:
            return "found";
        case HiYaKaNfcPollResult::kNoTarget:
            return "no-target";
        case HiYaKaNfcPollResult::kTimeout:
            return "timeout";
        case HiYaKaNfcPollResult::kTransportError:
            return "transport-error";
        case HiYaKaNfcPollResult::kProtocolError:
            return "protocol-error";
        case HiYaKaNfcPollResult::kNoMemory:
            return "no-memory";
        case HiYaKaNfcPollResult::kInvalidState:
            return "invalid-state";
    }
    return "unknown";
}

uint32_t NfcUidFingerprint(const HiYaKaNfcTag& tag) {
    // FNV-1a is deliberately non-reversible in normal logs. The full UID is
    // retained only in RAM for the future approved business mapping.
    uint32_t hash = 2166136261U;
    for (uint8_t index = 0; index < tag.uid_length; ++index) {
        hash = (hash ^ tag.uid[index]) * 16777619U;
    }
    return hash;
}

class ExpanderBacklight final : public Backlight {
public:
    explicit ExpanderBacklight(HiYaKaPca9557& expander) : expander_(expander) {}

protected:
    void SetBrightnessImpl(uint8_t brightness) override {
        // Hardware provides a binary backlight gate, not a PWM connection.
        const esp_err_t result = expander_.SetOutputBit(YAKA_PCA9557_LCD_BL_BIT,
                                                        brightness > 0);
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "backlight update failed: %s", esp_err_to_name(result));
        }
    }

private:
    HiYaKaPca9557& expander_;
};

#if CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS
void LogPadEdges(const char* bus, const char* signal, gpio_num_t pin, uint32_t sample_us) {
    pcnt_unit_config_t unit_config = {};
    unit_config.high_limit = 30000;
    unit_config.low_limit = -1;
    pcnt_unit_handle_t unit = nullptr;
    pcnt_channel_handle_t channel = nullptr;
    esp_err_t result = pcnt_new_unit(&unit_config, &unit);
    bool enabled = false;
    bool started = false;
    int rising_edges = 0;
    int64_t elapsed_us = 0;

    if (result == ESP_OK) {
        pcnt_chan_config_t channel_config = {};
        channel_config.edge_gpio_num = pin;
        channel_config.level_gpio_num = -1;
        result = pcnt_new_channel(unit, &channel_config, &channel);
    }
    if (result == ESP_OK) {
        result = pcnt_channel_set_edge_action(channel, PCNT_CHANNEL_EDGE_ACTION_INCREASE,
                                              PCNT_CHANNEL_EDGE_ACTION_HOLD);
    }
    if (result == ESP_OK) {
        result = pcnt_unit_enable(unit);
        enabled = result == ESP_OK;
    }
    if (result == ESP_OK) {
        result = pcnt_unit_clear_count(unit);
    }
    if (result == ESP_OK) {
        result = pcnt_unit_start(unit);
        started = result == ESP_OK;
    }
    if (result == ESP_OK) {
        const int64_t started_at = esp_timer_get_time();
        esp_rom_delay_us(sample_us);
        elapsed_us = esp_timer_get_time() - started_at;
        result = pcnt_unit_get_count(unit, &rising_edges);
    }

    if (started) {
        pcnt_unit_stop(unit);
    }
    if (enabled) {
        pcnt_unit_disable(unit);
    }
    if (channel != nullptr) {
        pcnt_del_channel(channel);
    }
    if (unit != nullptr) {
        pcnt_del_unit(unit);
    }
    ESP_LOGI(TAG, "BRINGUP %s pad edges: %s GPIO%d result=%s rising=%d elapsed_us=%lld", bus,
             signal, static_cast<int>(pin), esp_err_to_name(result), rising_edges,
             static_cast<long long>(elapsed_us));
}

[[maybe_unused]] void LogI2sPadEdges(const char* signal, gpio_num_t pin, uint32_t sample_us) {
    LogPadEdges("I2S", signal, pin, sample_us);
}

class HiYaKaDiagnosticAudioCodec final : public BoxAudioCodec {
public:
    using BoxAudioCodec::BoxAudioCodec;

#if CONFIG_HI_YAKA_SPEECH_INTERRUPT
    void SetPlaybackSpeechHelper(HiYaKaBargeIn& helper) { playback_speech_ = &helper; }

    bool EnablePlaybackSpeechDetection(bool enable) override {
        if (!playback_speech_ || !i2s_event_callbacks_ready())
            return false;
        if (enable)
            return playback_speech_->Start();
        playback_speech_->Stop();
        return false;
    }

    bool DetectPlaybackSpeech(std::vector<int16_t>& data) override {
        return playback_speech_ && playback_speech_->DetectPlaybackSpeech(data);
    }
#endif

#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
    // Wake and the lab recorder share the AudioService input read. The writer
    // task receives copies without holding up I2S or writing to TF on that path.
    bool InputData(std::vector<int16_t>& data) override {
        if (!BoxAudioCodec::InputData(data))
            return false;
        std::lock_guard<std::mutex> lock(input_tap_mutex_);
        if (!input_tap_accepting_ || input_tap_overflow_)
            return true;
        const size_t bytes = data.size() * sizeof(int16_t);
        if (xStreamBufferSpacesAvailable(input_tap_) < bytes ||
            xStreamBufferSend(input_tap_, data.data(), bytes, 0) != bytes) {
            input_tap_overflow_ = true;
        }
        return true;
    }

    bool StartInputTap() {
        {
            std::lock_guard<std::mutex> lock(input_tap_mutex_);
            if (input_tap_ != nullptr)
                return false;
            // Absorb bounded SD write stalls without blocking the I2S producer.
            constexpr size_t kBufferMs = 480;
            const size_t bytes =
                input_sample_rate() * input_channels() * sizeof(int16_t) * kBufferMs / 1000;
            input_tap_ = xStreamBufferCreate(bytes, 1);
            if (input_tap_ == nullptr)
                return false;
            input_tap_overflow_ = false;
            input_tap_accepting_ = true;
        }
        Application::GetInstance().GetAudioService().EnableLocalRecording(true);
        return true;
    }

    enum class TapRead { Ok, Timeout, Overflow };

    TapRead ReadInputTap(std::vector<int16_t>& data) {
        auto* dest = reinterpret_cast<uint8_t*>(data.data());
        const size_t bytes = data.size() * sizeof(int16_t);
        const int64_t deadline = esp_timer_get_time() + 500000;
        for (size_t offset = 0; offset < bytes;) {
            if (input_tap_overflow_)
                return TapRead::Overflow;
            if (esp_timer_get_time() >= deadline)
                return TapRead::Timeout;
            offset +=
                xStreamBufferReceive(input_tap_, dest + offset, bytes - offset, pdMS_TO_TICKS(30));
        }
        return input_tap_overflow_ ? TapRead::Overflow : TapRead::Ok;
    }

    void FreezeInputTap() {
        {
            std::lock_guard<std::mutex> lock(input_tap_mutex_);
            input_tap_accepting_ = false;
        }
        Application::GetInstance().GetAudioService().EnableLocalRecording(false);
    }

    size_t ReadRemainingInputTap(std::vector<int16_t>& data) {
        return xStreamBufferReceive(input_tap_, data.data(), data.size() * sizeof(int16_t), 0) /
               sizeof(int16_t);
    }

    bool ReleaseInputTap() {
        std::lock_guard<std::mutex> lock(input_tap_mutex_);
        vStreamBufferDelete(input_tap_);
        input_tap_ = nullptr;
        return !input_tap_overflow_;
    }
#endif

    void OutputData(std::vector<int16_t>& data) override {
#if CONFIG_HI_YAKA_FIRST_ARTICLE
        std::lock_guard<std::mutex> lock(output_mutex_);
#endif
        BoxAudioCodec::OutputData(data);
#if !CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
        if (capture_complete_ || data.empty()) {
            return;
        }
        if (!capture_attempted_) {
            capture_attempted_ = true;
            if (!writer_.Open("/sdcard/diagnostics/decoded-output.wav",
                              output_sample_rate(), output_channels())) {
                capture_complete_ = true;
                return;
            }
        }
        constexpr uint32_t kMaximumSeconds = 30;
        const uint32_t maximum_bytes =
            output_sample_rate() * output_channels() * sizeof(int16_t) * kMaximumSeconds;
        const uint32_t remaining_bytes = maximum_bytes - writer_.data_bytes();
        const std::size_t samples_to_write =
            std::min<std::size_t>(data.size(), remaining_bytes / sizeof(int16_t));
        if (!writer_.Append(data.data(), samples_to_write) ||
            writer_.data_bytes() >= maximum_bytes) {
            writer_.Close();
            capture_complete_ = true;
        }
#endif
    }

    void EnableOutput(bool enable) override {
#if CONFIG_HI_YAKA_FIRST_ARTICLE
        std::lock_guard<std::mutex> lock(output_mutex_);
#endif
        BoxAudioCodec::EnableOutput(enable);
#if !CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
        if (!enable && writer_.open()) {
            writer_.Close();
            capture_complete_ = true;
        }
#endif
    }

#if CONFIG_HI_YAKA_FIRST_ARTICLE
    void PlaySpeakerProbe() {
        std::lock_guard<std::mutex> lock(output_mutex_);
        const auto state = Application::GetInstance().GetDeviceState();
        if (state != kDeviceStateIdle && state != kDeviceStateWifiConfiguring) {
            ESP_LOGW(TAG, "speaker probe skipped: application state=%d", static_cast<int>(state));
            return;
        }

        const bool was_enabled = output_enabled();
        BoxAudioCodec::EnableOutput(true);
        if (!output_enabled()) {
            ESP_LOGE(TAG, "speaker probe skipped: digital output is unavailable");
            return;
        }
        constexpr size_t kToneSamples = AUDIO_OUTPUT_SAMPLE_RATE / 10;
        constexpr std::array<int16_t, 16> kCycle = {0,     588,   1086,  1419, 1536,  1419,
                                                    1086,  588,   0,     -588, -1086, -1419,
                                                    -1536, -1419, -1086, -588};
        std::array<int16_t, kToneSamples> tone{};
        for (size_t i = 0; i < tone.size(); ++i) {
            tone[i] = kCycle[i % kCycle.size()];
        }

        esp_timer_create_args_t timer_args{};
        timer_args.callback = [](void*) { gpio_set_level(YAKA_AUDIO_PA_ENABLE_GPIO, 0); };
        timer_args.name = "hi_yaka_pa_off";
        esp_timer_handle_t cutoff = nullptr;
        esp_err_t result = esp_timer_create(&timer_args, &cutoff);
        if (result == ESP_OK)
            result = esp_timer_start_once(cutoff, 350000);
        if (result == ESP_OK) {
            result = esp_timer_is_active(cutoff) ? gpio_set_level(YAKA_AUDIO_PA_ENABLE_GPIO, 1)
                                                 : ESP_ERR_TIMEOUT;
        }
        size_t written = 0;
        if (result == ESP_OK && esp_timer_is_active(cutoff)) {
            vTaskDelay(pdMS_TO_TICKS(20));
            result = i2s_channel_write(tx_handle_, tone.data(), sizeof(tone), &written, 150);
            vTaskDelay(pdMS_TO_TICKS(80));
        }
        const esp_err_t off_result = gpio_set_level(YAKA_AUDIO_PA_ENABLE_GPIO, 0);
        if (cutoff != nullptr) {
            esp_timer_stop(cutoff);
            esp_timer_delete(cutoff);
        }
        if (!was_enabled)
            BoxAudioCodec::EnableOutput(false);
        ESP_LOGI(TAG, "BRINGUP speaker probe: result=%s bytes=%u/%u pa_off=%s",
                 esp_err_to_name(result), static_cast<unsigned>(written),
                 static_cast<unsigned>(sizeof(tone)), esp_err_to_name(off_result));
    }
#endif

private:
#if CONFIG_HI_YAKA_SPEECH_INTERRUPT
    HiYaKaBargeIn* playback_speech_ = nullptr;
#endif
#if CONFIG_HI_YAKA_FIRST_ARTICLE
    std::mutex output_mutex_;
#endif
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
    std::mutex input_tap_mutex_;
    StreamBufferHandle_t input_tap_ = nullptr;
    std::atomic<bool> input_tap_overflow_{false};
    bool input_tap_accepting_ = false;
#endif
#if !CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
    HiYaKaWavWriter writer_;
    bool capture_attempted_ = false;
    bool capture_complete_ = false;
#endif
};
#endif

}  // namespace

class HiYaKaBoard : public WifiBoard {
    enum class NfcMode : uint8_t { Scan, Read, Write, Emulate, Initialize };
    enum class NfcWritePhase : uint8_t { Waiting, Cancelled, Writing };
    static constexpr char kNfcSample[] = "HiYaKa";
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
    using LauncherPage = HiYaKaLauncher::Page;
    HiYaKaLauncher launcher_;
    HiYaKaTfPlayer player_;
    esp_timer_handle_t launcher_timer_ = nullptr;
    std::atomic<bool> launcher_tick_queued_{false};
    bool launcher_active_ = false;
    bool launcher_gyro_ = false;
    enum class LauncherProvisioning { Idle, Starting, StartingInBackground, Visible, Background };
    LauncherProvisioning launcher_provisioning_ = LauncherProvisioning::Idle;
    int64_t launcher_provision_requested_at_ = 0;
    bool launcher_provisioning_failed_ = false;
    bool launcher_music_from_storage_ = false;
    bool launcher_recorder_from_storage_ = false;
    unsigned launcher_selection_ = 0;
    int launcher_detail_ = -1;
    HiYaKaFeedback::Preview launcher_effect_state_ = HiYaKaFeedback::Preview::Ready;
    std::size_t launcher_track_ = 0;
    std::vector<std::string> launcher_tracks_;
    std::string launcher_nfc_heading_;
    std::size_t launcher_nfc_page_ = 0;
    bool launcher_nfc_confirming_ = false;
    std::optional<HiYaKaNfcTag> launcher_nfc_factory_tag_;
    std::vector<std::string> launcher_nfc_pages_;
    bool launcher_recording_ = false;
    const char* launcher_record_error_ = nullptr;
    int64_t launcher_record_started_us_ = 0;
    uint32_t launcher_saved_record_ms_ = 0;
    std::string launcher_record_file_;
    static constexpr char kUserRecordDirectory[] = "/sdcard/recordings";
    enum class RecorderView : uint8_t { Menu, Take, Library };
    struct RecordingList {
        std::array<std::string, 3> names;
        size_t offset = 0;
        size_t count = 0;
        bool more = false;
        bool readable = false;
    };
    RecorderView launcher_recorder_view_ = RecorderView::Menu;
    RecordingList launcher_recordings_;
    std::atomic<size_t> launcher_requested_record_offset_{0};
    std::string launcher_playing_record_;
    std::string launcher_last_key_;
    enum LauncherIo : uint32_t {
        kListTracks = 1,
        kReadSpace = 2,
        kReadMotion = 4,
        kListRecordings = 8,
    };
    TaskHandle_t launcher_io_task_ = nullptr;
    uint32_t launcher_io_pending_ = 0;
    bool launcher_space_requested_ = false;
    bool launcher_space_ok_ = false;
    uint64_t launcher_space_total_ = 0;
    uint64_t launcher_space_free_ = 0;
    bool launcher_motion_ok_ = false;
    bool launcher_motion_attempted_ = false;
    HiYaKaImuSample launcher_motion_{};

    std::vector<std::string> ListLauncherTracks() {
        std::vector<std::string> tracks;
        if (!storage_ || !storage_->ready())
            return tracks;
        const char* directories[] = {"/sdcard/music", "/sdcard"};
        constexpr size_t kMaxTracks = 32;
        for (const char* directory : directories) {
            DIR* opened = opendir(directory);
            if (!opened)
                continue;
            while (tracks.size() < kMaxTracks) {
                const auto* entry = readdir(opened);
                if (!entry)
                    break;
                std::string_view name(entry->d_name);
                if (name.empty() || name.front() == '.')
                    continue;
                const auto dot = name.rfind('.');
                if (dot == std::string_view::npos)
                    continue;
                auto extension = std::string(name.substr(dot));
                for (char& ch : extension)
                    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (extension != ".ogg" && extension != ".opus")
                    continue;
                auto path = std::string(directory) + "/" + std::string(name);
                struct stat info{};
                if (stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode))
                    tracks.push_back(std::move(path));
            }
            closedir(opened);
            if (tracks.size() == kMaxTracks)
                break;
        }
        std::sort(tracks.begin(), tracks.end());
        return tracks;
    }

    RecordingList ListLauncherRecordings(size_t offset) {
        RecordingList list{};
        list.offset = offset;
        if (!storage_ || !storage_->ready())
            return list;
        DIR* directory = opendir(kUserRecordDirectory);
        if (!directory) {
            list.readable = errno == ENOENT;
            return list;
        }
        size_t skipped = 0;
        list.readable = true;
        while (const auto* entry = readdir(directory)) {
            const std::string_view name(entry->d_name);
            if (name.empty() || name.front() == '.' ||
                (!name.ends_with(".wav") && !name.ends_with(".WAV")))
                continue;
            const auto path = std::string(kUserRecordDirectory) + "/" + std::string(name);
            struct stat info{};
            if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode))
                continue;
            if (skipped < offset) {
                ++skipped;
                continue;
            }
            if (list.count == list.names.size()) {
                list.more = true;
                break;
            }
            list.names[list.count++] = name;
        }
        closedir(directory);
        return list;
    }

    void RequestRecordingList(size_t offset) {
        launcher_requested_record_offset_.store(offset);
        RequestLauncherIo(kListRecordings);
    }

    void RequestLauncherIo(LauncherIo request) {
        if (launcher_io_task_ == nullptr || (launcher_io_pending_ & request) != 0)
            return;
        launcher_io_pending_ |= request;
        xTaskNotify(launcher_io_task_, request, eSetBits);
    }

    void RunLauncherIo() {
        auto& app = Application::GetInstance();
        for (;;) {
            uint32_t requests = 0;
            xTaskNotifyWait(0, UINT32_MAX, &requests, portMAX_DELAY);
            if ((requests & kListTracks) != 0) {
                app.Schedule([this, tracks = ListLauncherTracks()]() mutable {
                    launcher_tracks_ = std::move(tracks);
                    launcher_track_ = 0;
                    launcher_io_pending_ &= ~kListTracks;
                });
            }
            if ((requests & kListRecordings) != 0) {
                app.Schedule([this, list = ListLauncherRecordings(
                                        launcher_requested_record_offset_.load())]() mutable {
                    launcher_io_pending_ &= ~kListRecordings;
                    if (launcher_.page() == LauncherPage::Recorder &&
                        launcher_recorder_view_ == RecorderView::Library) {
                        const auto requested = launcher_requested_record_offset_.load();
                        if (list.offset != requested) {
                            RequestRecordingList(requested);
                            return;
                        }
                        launcher_recordings_ = std::move(list);
                        launcher_selection_ = 0;
                    }
                });
            }
            if ((requests & kReadSpace) != 0) {
                uint64_t total = 0;
                uint64_t free = 0;
                const auto result = storage_ && storage_->ready()
                                        ? esp_vfs_fat_info("/sdcard", &total, &free)
                                        : ESP_ERR_INVALID_STATE;
                const auto card_bytes = storage_ ? storage_->CardCapacityBytes() : 0;
                ESP_LOGI(TAG,
                         "TF filesystem capacity: result=%s card=%" PRIu64 " total=%" PRIu64
                         " free=%" PRIu64,
                         esp_err_to_name(result), card_bytes, total, free);
                app.Schedule([this, result, total, free]() {
                    launcher_space_ok_ = result == ESP_OK;
                    launcher_space_total_ = total;
                    launcher_space_free_ = free;
                    launcher_io_pending_ &= ~kReadSpace;
                });
            }
            if ((requests & kReadMotion) != 0) {
                HiYaKaImuSample sample{};
                const bool ok = qmi8658a_ && !imu_monitoring_.load() &&
                                qmi8658a_->ReadSample(&sample, 25) == ESP_OK;
                app.Schedule([this, ok, sample]() {
                    launcher_motion_ok_ = ok;
                    launcher_motion_attempted_ = true;
                    launcher_motion_ = sample;
                    launcher_io_pending_ &= ~kReadMotion;
                });
            }
        }
    }

    void OpenLauncherPage(LauncherPage page) {
        const auto previous = launcher_.page();
        if (previous == LauncherPage::Effects && page != LauncherPage::Effects && feedback_)
            feedback_->StopPreview();
        {
            DisplayLockGuard lock(display_.get());
            if (!lock)
                return;
            launcher_.Show(page);
        }
        launcher_selection_ = 0;
        launcher_detail_ = -1;
        launcher_space_requested_ = false;
        launcher_motion_ok_ = false;
        launcher_motion_attempted_ = false;
        if (page == LauncherPage::Music) {
            launcher_music_from_storage_ = previous == LauncherPage::Storage;
            if (!player_.active()) {
                launcher_tracks_.clear();
                launcher_track_ = 0;
                RequestLauncherIo(kListTracks);
            }
        }
        if (page == LauncherPage::Nfc) {
            launcher_nfc_confirming_ = false;
            launcher_nfc_factory_tag_.reset();
            launcher_nfc_heading_.clear();
            launcher_nfc_pages_.clear();
            launcher_nfc_page_ = 0;
        }
        if (page == LauncherPage::Recorder) {
            launcher_recorder_from_storage_ = previous == LauncherPage::Storage;
            launcher_recorder_view_ = RecorderView::Menu;
        }
    }

    void SetLauncherNfcResult(std::string heading, std::string_view content = {}) {
        launcher_nfc_heading_ = std::move(heading);
        launcher_nfc_pages_.clear();
        launcher_nfc_page_ = 0;
        // The driver provides valid UTF-8. Fit up to three lines of full-width
        // characters and keep explicit newlines within the same bound.
        while (!content.empty()) {
            std::string page;
            unsigned column = 0;
            unsigned line = 0;
            while (!content.empty() && line < 3) {
                const char ch = content.front();
                std::size_t end = 1;
                while (end < content.size() && (static_cast<uint8_t>(content[end]) & 0xc0) == 0x80)
                    ++end;
                if (ch == '\n' || column == 13) {
                    ++line;
                    column = 0;
                    if (ch == '\n')
                        content.remove_prefix(1);
                    if (line < 3 && !content.empty())
                        page += '\n';
                    continue;
                }
                page.append(content.substr(0, end));
                content.remove_prefix(end);
                ++column;
            }
            launcher_nfc_pages_.push_back(std::move(page));
        }
    }

    void ShowLauncherNfc() {
        if (nfc_scan_running_ && nfc_scan_cancelled_) {
            launcher_.ShowDetail("正在结束 NFC 操作", "释放后可重新读卡", "B 返回");
        } else if (launcher_nfc_factory_tag_) {
            launcher_.ShowDetail("初始化并写入", "出厂空白 Classic\n写入 HiYaKa", "A 确认    B 取消", -1,
                                 true);
        } else if (launcher_nfc_confirming_) {
            launcher_.ShowDetail("写入 HiYaKa", "请使用可写的空白标签", "A 确认    B 取消");
        } else if (launcher_detail_ < 0) {
            launcher_.ShowList({"读取标签", "写入标签", "模拟标签"}, launcher_selection_,
                               "上下选模式    A 开始    B 返回");
        } else if (nfc_scan_running_) {
            if (launcher_detail_ == 1 && nfc_write_phase_.load() == NfcWritePhase::Writing) {
                launcher_.ShowDetail("正在写入并读回", "请保持标签不动", "等待完成");
            } else {
                launcher_.ShowDetail(launcher_detail_ == 2 ? "模拟标签中" : "请靠近标签",
                                     launcher_detail_ == 2 ? "用另一台设备读取 HiYaKa" : "",
                                     "B 取消");
            }
        } else {
            const bool multiple = launcher_nfc_pages_.size() > 1;
            const auto content = launcher_nfc_pages_.empty()
                                     ? std::string{}
                                     : launcher_nfc_pages_[launcher_nfc_page_];
            launcher_.ShowDetail(launcher_nfc_heading_, content,
                                 multiple ? "上下翻页    B 返回" : "A 重试    B 返回", -1,
                                 !content.empty());
        }
    }

    void StartLauncherNfc() {
        constexpr NfcMode modes[] = {NfcMode::Read, NfcMode::Write, NfcMode::Emulate};
        const auto factory_tag = std::exchange(launcher_nfc_factory_tag_, std::nullopt);
        const auto mode = factory_tag ? NfcMode::Initialize : modes[launcher_selection_];
        launcher_detail_ = launcher_selection_;
        launcher_nfc_confirming_ = false;
        SetLauncherNfcResult("");
        if (!BeginNfcScan(mode, factory_tag))
            SetLauncherNfcResult(nfc_scan_running_ ? "NFC 正在使用" : "NFC 暂不可用");
    }

    static std::string FormatPlaybackTime(uint32_t ms) {
        char text[16];
        const auto seconds = ms / 1000;
        std::snprintf(text, sizeof(text), "%02lu:%02lu", static_cast<unsigned long>(seconds / 60),
                      static_cast<unsigned long>(seconds % 60));
        return text;
    }

    static std::string FormatStorageSize(uint64_t bytes) {
        char text[24];
        constexpr uint64_t kMiB = 1024 * 1024;
        const auto mib = bytes / kMiB;
        if (mib < 1024)
            std::snprintf(text, sizeof(text), "%" PRIu64 " MiB", mib);
        else
            std::snprintf(text, sizeof(text), "%" PRIu64 ".%" PRIu64 " GiB", mib / 1024,
                          (mib % 1024) * 10 / 1024);
        return text;
    }

    std::string LauncherTrackName(size_t index) const {
        if (index == 0)
            return "内置试听曲";
        const auto& path = launcher_tracks_[index - 1];
        return path.substr(path.find_last_of('/') + 1);
    }

    void ShowLauncherPlayback(const std::string& name) {
        const auto duration = player_.duration_ms();
        const auto elapsed = player_.elapsed_ms();
        auto timing = FormatPlaybackTime(elapsed);
        if (duration > 0)
            timing += " / " + FormatPlaybackTime(duration);
        const bool paused = player_.state() == HiYaKaTfPlayer::State::Paused;
        const auto progress =
            duration > 0 ? static_cast<int>(uint64_t{elapsed} * 100 / duration) : -1;
        launcher_.ShowDetail(name, (paused ? "已暂停  " : "播放中  ") + timing,
                             paused ? "A 继续    B 停止" : "A 暂停    B 停止", progress);
    }

    void ShowLauncherMusic(bool card) {
        const auto state = player_.state();
        if (player_.active()) {
            ShowLauncherPlayback(LauncherTrackName(launcher_track_));
            return;
        }
        const auto start = (launcher_track_ / 3) * 3;
        std::array<std::string, 3> rows;
        for (std::size_t i = 0; i < rows.size() && start + i <= launcher_tracks_.size(); ++i)
            rows[i] = LauncherTrackName(start + i);
        const char* footer = "上下选曲    A 播放    B 返回";
        if (lab_record_active_.load())
            footer = "录音结束后可播放    B 返回";
        else if (state == HiYaKaTfPlayer::State::Failed)
            footer = "播放失败    A 重试    B 返回";
        else if (launcher_tracks_.empty())
            footer = !card                                       ? "无 TF 卡    A 试听    B 返回"
                     : (launcher_io_pending_ & kListTracks) != 0 ? "正在读取 TF    A 试听"
                                                                 : "TF 无曲目    A 试听    B 返回";
        launcher_.ShowList(rows, launcher_track_ - start, footer);
    }

    void ShowLauncherRecorder(bool card) {
        constexpr const char* kBack = "B 返回";
        if (player_.active() && !launcher_playing_record_.empty()) {
            ShowLauncherPlayback(launcher_playing_record_);
            return;
        }
        if (launcher_recording_) {
            const bool saving = lab_record_stop_requested_.load();
            const auto elapsed =
                static_cast<uint32_t>((esp_timer_get_time() - launcher_record_started_us_) / 1000);
            launcher_.ShowDetail(saving ? "正在保存" : "正在录音", FormatPlaybackTime(elapsed),
                                 saving ? "请等待保存结果" : "A 或 B 停止并保存");
            return;
        }
        if (!card) {
            launcher_.ShowDetail("TF 卡未挂载", "关机插卡后重新启动", kBack);
            return;
        }
        if (launcher_recorder_view_ == RecorderView::Menu) {
            launcher_.ShowList({"开始录音", "录音文件", ""}, launcher_selection_,
                               "上下选择    A 打开    B 返回");
            return;
        }
        if (launcher_recorder_view_ == RecorderView::Library) {
            if ((launcher_io_pending_ & kListRecordings) != 0) {
                launcher_.ShowDetail("正在读取录音文件", "", kBack);
            } else if (!launcher_recordings_.readable) {
                launcher_.ShowDetail("无法读取录音目录", "请检查 TF 卡", "A 重试    B 返回");
            } else if (launcher_recordings_.count == 0) {
                launcher_.ShowDetail("本页没有录音", "",
                                     launcher_recordings_.offset > 0 ? "左翻页    A 重读    B 返回"
                                                                     : "A 重读    B 返回");
            } else {
                const bool failed =
                    player_.state() == HiYaKaTfPlayer::State::Failed &&
                    launcher_playing_record_ == launcher_recordings_.names[launcher_selection_];
                launcher_.ShowList(launcher_recordings_.names, launcher_selection_,
                                   failed ? "无法播放    A 重试    B 返回"
                                   : launcher_recordings_.more || launcher_recordings_.offset > 0
                                       ? "左右翻页    上下选择    A 播放"
                                       : "上下选择    A 播放    B 返回");
            }
            return;
        }
        if (launcher_record_error_) {
            launcher_.ShowDetail("录音失败", launcher_record_error_, "A 重试    B 返回");
        } else if (!launcher_record_file_.empty()) {
            const bool failed = player_.state() == HiYaKaTfPlayer::State::Failed &&
                                launcher_playing_record_ == launcher_record_file_;
            launcher_.ShowDetail(
                failed ? "录音已保存，试听失败" : "已保存到 TF 卡",
                launcher_record_file_ + "  " + FormatPlaybackTime(launcher_saved_record_ms_),
                "A 试听    B 返回");
        } else if ((launcher_io_pending_ & kReadSpace) != 0) {
            launcher_.ShowDetail("TF 正在统计容量", "统计完成后可录音", kBack);
        } else if (lab_record_active_.load()) {
            launcher_.ShowDetail("麦克风正在使用", "", kBack);
        } else {
            launcher_.ShowDetail("录制双声道 WAV", "录音保存在 TF 卡", "A 开始    B 返回");
        }
    }

    bool HandleLauncherRecorderKey(hi_yaka::PhysicalKey key) {
        using K = hi_yaka::PhysicalKey;
        if (player_.active()) {
            if (key == K::kConfirm)
                player_.TogglePause();
            else if (key == K::kBack)
                player_.Stop();
            return true;
        }
        if (launcher_recording_) {
            if (key == K::kConfirm || key == K::kBack)
                lab_record_stop_requested_.store(true);
            return true;
        }
        if (key == K::kBack) {
            if (launcher_recorder_view_ == RecorderView::Menu)
                return false;
            launcher_selection_ = launcher_recorder_view_ == RecorderView::Library ? 1 : 0;
            launcher_recorder_view_ = RecorderView::Menu;
            return true;
        }
        if (!storage_ || !storage_->ready())
            return true;
        if (launcher_recorder_view_ == RecorderView::Menu) {
            if (key == K::kUp || key == K::kDown)
                launcher_selection_ = key == K::kDown ? 1 : 0;
            if (key == K::kConfirm) {
                launcher_playing_record_.clear();
                if (launcher_selection_ == 1) {
                    launcher_recorder_view_ = RecorderView::Library;
                    RequestRecordingList(0);
                } else {
                    launcher_recorder_view_ = RecorderView::Take;
                    launcher_record_error_ = nullptr;
                    launcher_record_file_.clear();
                    if (!lab_record_active_.load() && (launcher_io_pending_ & kReadSpace) == 0)
                        ToggleLabRecording(false, false, true);
                }
            }
            return true;
        }
        if (launcher_recorder_view_ == RecorderView::Library) {
            if ((launcher_io_pending_ & kListRecordings) != 0)
                return true;
            const auto& list = launcher_recordings_;
            if (key == K::kLeft && list.offset > 0)
                RequestRecordingList(list.offset - list.names.size());
            else if (key == K::kRight && list.more)
                RequestRecordingList(list.offset + list.names.size());
            else if (key == K::kUp && launcher_selection_ > 0)
                --launcher_selection_;
            else if (key == K::kDown && launcher_selection_ + 1 < list.count)
                ++launcher_selection_;
            else if (key == K::kConfirm) {
                if (list.count > 0)
                    PlayLauncherRecording(list.names[launcher_selection_]);
                else
                    RequestRecordingList(list.offset);
            }
            return true;
        }
        if (key == K::kConfirm) {
            if (!launcher_record_file_.empty())
                PlayLauncherRecording(launcher_record_file_);
            else if (!lab_record_active_.load() && (launcher_io_pending_ & kReadSpace) == 0)
                ToggleLabRecording(false, false, true);
        }
        return true;
    }

    struct EffectPreset {
        HiYaKaFeedback::Effect effect;
        const char* name;
    };

    std::span<const EffectPreset> LauncherEffectPresets() const {
        using Effect = HiYaKaFeedback::Effect;
        static constexpr EffectPreset light[] = {{Effect::StatusRgb, "状态灯红绿蓝"},
                                                 {Effect::ArrayChase, "五灯逐颗点亮"}};
        static constexpr EffectPreset motor[] = {{Effect::ShortPulse, "单短振 80 ms"},
                                                 {Effect::DoublePulse, "双短振"}};
        static constexpr EffectPreset combined[] = {{Effect::YellowPulse, "黄灯配短振"}};
        switch (launcher_detail_) {
            case 0:
                return light;
            case 1:
                return motor;
            case 2:
                return combined;
            default:
                return {};
        }
    }

    void ShowLauncherEffects() {
        using Preview = HiYaKaFeedback::Preview;
        if (!feedback_ || launcher_timer_ == nullptr) {
            launcher_.ShowDetail("效果不可用", "", "B 返回");
            return;
        }
        const auto presets = LauncherEffectPresets();
        if (presets.empty()) {
            launcher_.ShowList({"灯光", "振动", "组合"}, launcher_selection_, "A 打开    B 返回");
            return;
        }
        if (launcher_effect_state_ == Preview::Playing) {
            launcher_.ShowDetail(presets[launcher_selection_].name, "正在预览", "A 停止    B 返回");
            return;
        }
        const char* footer = "A 预览    B 返回";
        switch (launcher_effect_state_) {
            case Preview::Done:
                footer = "预览完成    A 重播    B 返回";
                break;
            case Preview::Failed:
                footer = "预览失败    A 重试    B 返回";
                break;
            case Preview::Busy:
                footer = "设备忙    A 重试    B 返回";
                break;
            default:
                break;
        }
        std::array<std::string, 3> rows{};
        for (size_t i = 0; i < presets.size(); ++i)
            rows[i] = presets[i].name;
        launcher_.ShowList(rows, launcher_selection_, footer);
    }

    bool HandleLauncherEffectsKey(hi_yaka::PhysicalKey key) {
        using K = hi_yaka::PhysicalKey;
        using Preview = HiYaKaFeedback::Preview;
        if (key == K::kBack) {
            if (launcher_detail_ < 0)
                return false;
            if (feedback_)
                feedback_->StopPreview();
            launcher_effect_state_ = Preview::Ready;
            launcher_selection_ = launcher_detail_;
            launcher_detail_ = -1;
            return true;
        }
        if (!feedback_ || launcher_timer_ == nullptr)
            return true;
        if (launcher_effect_state_ == Preview::Playing) {
            if (key == K::kConfirm)
                feedback_->StopPreview();
            return true;
        }
        const auto presets = LauncherEffectPresets();
        const size_t count = presets.empty() ? 3 : presets.size();
        if ((key == K::kUp || key == K::kLeft) && launcher_selection_ > 0)
            --launcher_selection_;
        else if ((key == K::kDown || key == K::kRight) && launcher_selection_ + 1 < count)
            ++launcher_selection_;
        else if (key == K::kConfirm) {
            if (presets.empty()) {
                launcher_detail_ = launcher_selection_;
                launcher_selection_ = 0;
            } else {
                feedback_->StartPreview(presets[launcher_selection_].effect);
            }
        }
        return true;
    }

    void PlayLauncherRecording(const std::string& name) {
        if (lab_record_active_.load())
            return;
        launcher_playing_record_ = name;
        player_.StartRecording(std::string(kUserRecordDirectory) + "/" + name);
    }

    void RefreshLauncher() {
        using Page = LauncherPage;
        auto& app = Application::GetInstance();
        const auto state = app.GetDeviceState();
        if ((state == kDeviceStateConnecting || state == kDeviceStateListening ||
             state == kDeviceStateSpeaking) &&
            launcher_.page() != Page::Voice) {
            if (launcher_.page() == Page::Nfc)
                CancelNfcScan();
            if (player_.active())
                player_.Stop();
            if (launcher_recording_)
                lab_record_stop_requested_.store(true);
            OpenLauncherPage(Page::Voice);
        }
        const auto page = launcher_.page();
        if (page == Page::Effects && feedback_)
            launcher_effect_state_ = feedback_->TickPreview();
        const bool online = WifiManager::GetInstance().IsConnected();
        const bool card = storage_ && storage_->ready();
        int battery = -1;
        bool charging = false;
        bool discharging = false;
        GetBatteryLevel(battery, charging, discharging);
        if (page == Page::Motion && qmi8658a_ && !imu_monitoring_.load())
            RequestLauncherIo(kReadMotion);
        if (page == Page::Storage && launcher_detail_ == 2 && card && !lab_record_active_.load() &&
            !launcher_space_requested_) {
            launcher_space_requested_ = true;
            launcher_space_ok_ = false;
            RequestLauncherIo(kReadSpace);
        }

        DisplayLockGuard lock(display_.get());
        if (!lock)
            return;
        const bool access_point = IsInWifiConfigMode();
        const bool starting_ap =
            launcher_provisioning_ == LauncherProvisioning::Starting ||
            launcher_provisioning_ == LauncherProvisioning::StartingInBackground;
        if (access_point) {
            if (launcher_provisioning_ == LauncherProvisioning::Idle ||
                launcher_provisioning_ == LauncherProvisioning::Starting)
                launcher_provisioning_ = LauncherProvisioning::Visible;
            if (launcher_provisioning_ == LauncherProvisioning::StartingInBackground)
                launcher_provisioning_ = LauncherProvisioning::Background;
        } else if (starting_ap) {
            if (esp_timer_get_time() - launcher_provision_requested_at_ > 3000000) {
                launcher_provisioning_ = LauncherProvisioning::Idle;
                launcher_provisioning_failed_ = true;
            }
        } else {
            launcher_provisioning_ = LauncherProvisioning::Idle;
        }
        launcher_.SetHidden(launcher_provisioning_ == LauncherProvisioning::Visible ||
                            page == Page::Voice || state == kDeviceStateUpgrading ||
                            state == kDeviceStateFatalError);
        if (page == Page::Voice)
            return;
        launcher_.ShowStatus(online, card, battery);
        constexpr const char* kBack = "B 返回";
        constexpr const char* kDetail = "A 详情    B 返回";
        switch (page) {
            case Page::Home:
                break;
            case Page::Voice:
                break;
            case Page::Music:
                ShowLauncherMusic(card);
                break;
            case Page::Storage:
                if (!card)
                    launcher_.ShowDetail("TF 卡未挂载", "关机插卡后重新启动", kBack);
                else if (launcher_detail_ == 2) {
                    const auto physical = storage_->CardCapacityBytes();
                    const auto total = launcher_space_ok_ ? launcher_space_total_ : physical;
                    std::string free_space = "可用空间读取失败";
                    if (lab_record_active_.load())
                        free_space = "录音结束后统计空间";
                    else if ((launcher_io_pending_ & kReadSpace) != 0)
                        free_space = "正在统计可用空间";
                    else if (launcher_space_ok_)
                        free_space = "可用 " + FormatStorageSize(launcher_space_free_);
                    launcher_.ShowDetail("容量 " + FormatStorageSize(total), free_space,
                                         "A 重新读取    B 返回");
                } else
                    launcher_.ShowList({"音乐", "录音", "容量"}, launcher_selection_,
                                       "A 打开    B 返回");
                break;
            case Page::Recorder:
                ShowLauncherRecorder(card);
                break;
            case Page::Effects:
                ShowLauncherEffects();
                break;
            case Page::Motion:
                if (launcher_motion_ok_ && !imu_monitoring_.load())
                    launcher_.ShowMotion(launcher_motion_.acceleration_g,
                                         launcher_motion_.angular_rate_dps, launcher_gyro_);
                else if (imu_monitoring_.load())
                    launcher_.ShowDetail("正在执行姿态自检", "自检完成后恢复读数", kBack);
                else if (!qmi8658a_)
                    launcher_.ShowDetail("姿态传感器不可用", "", kBack);
                else if (launcher_motion_attempted_)
                    launcher_.ShowDetail("姿态读取失败", "正在自动重试", kBack);
                else
                    launcher_.ShowDetail("正在获取姿态数据", "", kBack);
                break;
            case Page::Nfc:
                ShowLauncherNfc();
                break;
            case Page::Device:
                if (launcher_detail_ == 0) {
                    if (!access_point && starting_ap &&
                        launcher_provisioning_ != LauncherProvisioning::Idle)
                        launcher_.ShowDetail("网络", "正在启动配网热点", kBack);
                    else if (access_point)
                        launcher_.ShowDetail("配网热点运行中", "返回不会关闭热点",
                                             "A 查看配网    B 返回");
                    else if (state == kDeviceStateWifiConfiguring)
                        launcher_.ShowDetail("网络", "正在连接新网络", kBack);
                    else
                        launcher_.ShowDetail("网络",
                                             launcher_provisioning_failed_ ? "配网启动失败"
                                             : online                      ? "已连接"
                                                                           : "未连接",
                                             "A 配网    B 返回");
                } else if (launcher_detail_ == 1) {
                    char value[40];
                    std::snprintf(value, sizeof(value), "电量估计 %d%%", battery);
                    launcher_.ShowDetail("供电", battery >= 0 ? value : "电压读数暂不可用", kBack);
                } else if (launcher_detail_ == 2)
                    launcher_.ShowDetail("按键测试", launcher_last_key_, "长按 B 返回");
                else
                    launcher_.ShowList({"网络", "供电", "按键测试"}, launcher_selection_, kDetail);
                break;
        }
    }

    void HandleLauncherKey(hi_yaka::PhysicalKey key) {
        using K = hi_yaka::PhysicalKey;
        using Page = LauncherPage;
        launcher_last_key_ = PhysicalKeyName(key);
        auto& app = Application::GetInstance();
        if (launcher_provisioning_ == LauncherProvisioning::Visible) {
            if (key == K::kBack)
                launcher_provisioning_ = LauncherProvisioning::Background;
            return;
        }
        if (key == K::kBack && launcher_provisioning_ == LauncherProvisioning::Starting)
            launcher_provisioning_ = LauncherProvisioning::StartingInBackground;
        const auto page = launcher_.page();
        if (page == Page::Recorder && HandleLauncherRecorderKey(key))
            return;
        if (page == Page::Effects && HandleLauncherEffectsKey(key))
            return;
        if (key == K::kBack) {
            if (page == Page::Home) {
                DisplayLockGuard lock(display_.get());
                if (lock)
                    launcher_.ShowFirstHomePage();
                return;
            }
            if (page == Page::Voice)
                app.CloseLauncherVoiceSession();
            if (page == Page::Music) {
                if (player_.active()) {
                    player_.Stop();
                    return;
                }
                if (launcher_music_from_storage_) {
                    OpenLauncherPage(Page::Storage);
                    return;
                }
            }
            if (page == Page::Nfc && (launcher_detail_ >= 0 || launcher_nfc_confirming_)) {
                if (!CancelNfcScan())
                    return;
                launcher_detail_ = -1;
                launcher_nfc_confirming_ = false;
                launcher_nfc_factory_tag_.reset();
                SetLauncherNfcResult("");
                return;
            }
            if (page == Page::Recorder) {
                if (launcher_recorder_from_storage_) {
                    OpenLauncherPage(Page::Storage);
                    launcher_selection_ = 1;
                    return;
                }
            }
            if (page == Page::Storage || page == Page::Device) {
                if (launcher_detail_ >= 0) {
                    launcher_detail_ = -1;
                    launcher_space_requested_ = false;
                    return;
                }
            }
            OpenLauncherPage(Page::Home);
            return;
        }
        if (page == Page::Home) {
            if (key == K::kConfirm)
                OpenLauncherPage(launcher_.SelectedPage());
            else {
                DisplayLockGuard lock(display_.get());
                if (lock)
                    launcher_.MoveFocus(key);
            }
            return;
        }
        if ((page == Page::Storage || page == Page::Device ||
             (page == Page::Nfc && !launcher_nfc_confirming_)) &&
            launcher_detail_ < 0) {
            if (key == K::kUp && launcher_selection_ > 0)
                --launcher_selection_;
            if (key == K::kDown && launcher_selection_ < 2)
                ++launcher_selection_;
        }
        if (page == Page::Nfc && launcher_detail_ >= 0 && !nfc_scan_running_) {
            if (key == K::kUp && launcher_nfc_page_ > 0)
                --launcher_nfc_page_;
            if (key == K::kDown && launcher_nfc_page_ + 1 < launcher_nfc_pages_.size())
                ++launcher_nfc_page_;
        }
        if (page == Page::Music && !player_.active() &&
            (key == K::kUp || key == K::kDown || key == K::kLeft || key == K::kRight)) {
            const auto count = launcher_tracks_.size() + 1;
            const bool forward = key == K::kDown || key == K::kRight;
            launcher_track_ = (launcher_track_ + (forward ? 1 : count - 1)) % count;
        }
        if (key != K::kConfirm)
            return;
        if (page == Page::Voice) {
            if (app.GetDeviceState() == kDeviceStateListening)
                app.StopListening();
            else if (app.GetDeviceState() == kDeviceStateSpeaking)
                app.StartListening();
            else if (!WifiManager::GetInstance().IsConnected())
                display_->ShowNotification("尚未联网，请先配网");
            else if (app.GetDeviceState() == kDeviceStateIdle && !player_.active())
                app.StartListening();
            else if (app.GetDeviceState() == kDeviceStateActivating)
                display_->ShowNotification("服务正在连接");
        } else if (page == Page::Music) {
            if (player_.active())
                player_.TogglePause();
            else if (!lab_record_active_.load()) {
                const auto state = app.GetDeviceState();
                if (state == kDeviceStateIdle || state == kDeviceStateActivating ||
                    state == kDeviceStateWifiConfiguring) {
                    if (launcher_track_ == 0)
                        player_.StartDemo();
                    else if (storage_ && storage_->ready())
                        player_.Start(launcher_tracks_[launcher_track_ - 1]);
                }
            }
        } else if (page == Page::Storage && storage_ && storage_->ready()) {
            if (launcher_detail_ == 2)
                launcher_space_requested_ = false;
            else if (launcher_detail_ < 0 && launcher_selection_ == 0)
                OpenLauncherPage(Page::Music);
            else if (launcher_detail_ < 0 && launcher_selection_ == 1)
                OpenLauncherPage(Page::Recorder);
            else if (launcher_detail_ < 0)
                launcher_detail_ = launcher_selection_;
        } else if (page == Page::Motion) {
            launcher_gyro_ = !launcher_gyro_;
        } else if (page == Page::Nfc) {
            if (nfc_scan_running_ || launcher_nfc_pages_.size() > 1)
                return;
            if (launcher_selection_ == 1 && !launcher_nfc_confirming_ && !launcher_nfc_factory_tag_)
                launcher_nfc_confirming_ = true;
            else
                StartLauncherNfc();
        } else if (page == Page::Device) {
            if (launcher_detail_ < 0)
                launcher_detail_ = launcher_selection_;
            else if (launcher_detail_ == 0 &&
                     launcher_provisioning_ != LauncherProvisioning::Starting &&
                     launcher_provisioning_ != LauncherProvisioning::StartingInBackground) {
                if (IsInWifiConfigMode()) {
                    launcher_provisioning_ = LauncherProvisioning::Visible;
                } else if (app.GetDeviceState() == kDeviceStateIdle ||
                           app.GetDeviceState() == kDeviceStateStarting) {
                    launcher_provisioning_failed_ = false;
                    launcher_provisioning_ = LauncherProvisioning::Starting;
                    launcher_provision_requested_at_ = esp_timer_get_time();
                    EnterWifiConfigMode();
                } else {
                    display_->ShowNotification("请等待当前操作结束");
                }
            }
        }
    }
#endif
private:
    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    std::unique_ptr<HiYaKaPca9557> pca9557_;
    std::unique_ptr<SpiLcdDisplay> display_;
    std::unique_ptr<ExpanderBacklight> backlight_;
    std::unique_ptr<HiYaKaAdc> adc_;
    std::unique_ptr<HiYaKaInput> input_;
    std::unique_ptr<HiYaKaFeedback> feedback_;
#if CONFIG_HI_YAKA_SPEECH_INTERRUPT
    HiYaKaBargeIn playback_speech_;
#endif
    std::unique_ptr<BoxAudioCodec> audio_codec_;
    std::unique_ptr<HiYaKaStorage> storage_;
    std::unique_ptr<HiYaKaPn532> pn532_;
    std::unique_ptr<HiYaKaQmi8658a> qmi8658a_;
    std::unique_ptr<hi_yaka::RecordingStore> recording_store_;
    std::unique_ptr<hi_yaka::RecordingStoragePortAdapter> recording_port_;
    bool pca_safe_state_verified_ = false;
    std::atomic<bool> nfc_scan_running_{false};
    std::atomic<bool> nfc_scan_cancelled_{false};
    std::atomic<NfcWritePhase> nfc_write_phase_{NfcWritePhase::Waiting};
    NfcMode nfc_mode_ = NfcMode::Scan;
    std::optional<HiYaKaNfcTag> nfc_initialize_expected_;
    std::atomic<bool> imu_monitoring_{false};
    std::atomic<bool> imu_task_running_{false};
#if CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS
    std::atomic<bool> lab_record_active_{false};
    std::atomic<bool> lab_record_stop_requested_{false};
    uint32_t lab_record_sequence_ = 0;
    uint32_t lab_record_probe_id_ = 0;
    bool lab_record_meter_only_ = false;
    std::atomic<uint32_t> lab_last_probe_id_{0};

    static void FormatMicProbePath(char (&path)[72], uint32_t id) {
        std::snprintf(path, sizeof(path), "/sdcard/diagnostics/mic-probe-%08" PRIx32 ".wav", id);
    }
#endif
#if CONFIG_HI_YAKA_FIRST_ARTICLE
    static constexpr int kImuProbeTileSize = 48;
    static constexpr int64_t kImuSampleWindowUs = 5000000;
    esp_lcd_panel_handle_t imu_probe_panel_ = nullptr;  // Owned by display_.
#if !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
    esp_lcd_panel_io_handle_t imu_probe_io_ = nullptr;  // Owned by display_.
#endif
    std::atomic<bool> speaker_probe_running_{false};
    std::atomic<bool> imu_lcd_probe_running_{false};
    bool pa_gpio_ready_ = false;

    bool RunImuLcdWindow(unsigned sequence, bool refresh, uint16_t* pixels) {
        DisplayLockGuard display_lock(display_.get());
        if (!display_lock || !SetImuMonitoring(true)) {
            ESP_LOGW(TAG, "BRINGUP IMU/LCD window=%u unavailable", sequence);
            return false;
        }

        constexpr int kX = (YAKA_LCD_VIEW_WIDTH - kImuProbeTileSize) / 2;
        constexpr int kY = (YAKA_LCD_VIEW_HEIGHT - kImuProbeTileSize) / 2;
        const uint32_t pca_start = PcaTransactionSequence();
        const int64_t started = esp_timer_get_time();
        const int64_t deadline = started + kImuSampleWindowUs + 1500000;
        unsigned frames = 0;
        int64_t max_draw_us = 0;
#if !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
        HiYaKaLcdTransferProfile slowest_draw{};
#endif
        esp_err_t result = ESP_OK;
        while (imu_task_running_.load() && esp_timer_get_time() < deadline) {
            if (refresh && result == ESP_OK) {
                const uint16_t color = frames % 2 == 0 ? 0xF800 : 0x07E0;
                std::fill_n(pixels, kImuProbeTileSize * kImuProbeTileSize,
                            __builtin_bswap16(color));
#if !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
                hi_yaka_start_lcd_transfer_profile(imu_probe_io_);
#endif
                const int64_t begin = esp_timer_get_time();
                result = esp_lcd_panel_draw_bitmap(imu_probe_panel_, kX, kY, kX + kImuProbeTileSize,
                                                   kY + kImuProbeTileSize, pixels);
                const int64_t duration = esp_timer_get_time() - begin;
#if !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
                const auto profile = hi_yaka_end_lcd_transfer_profile(imu_probe_io_);
                if (duration > max_draw_us) {
                    slowest_draw = profile;
                }
#endif
                max_draw_us = std::max(max_draw_us, duration);
                if (result == ESP_OK)
                    ++frames;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (refresh)
            lv_obj_invalidate(lv_screen_active());
        const bool imu_done = !imu_task_running_.load();
#if !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
        if (refresh && max_draw_us != 0) {
            ESP_LOGI(TAG,
                     "BRINGUP LCD slowest: window=%u draw_us=%" PRId64 " control_us=%" PRId64
                     " max_control_us=%" PRId64 " encode_us=%" PRId64 " cmd_dma_us=%" PRId64
                     " pixel_dma_us=%" PRId64 " control_calls=%u",
                     sequence, max_draw_us, slowest_draw.control_us, slowest_draw.max_control_us,
                     slowest_draw.encode_us, slowest_draw.command_dma_us, slowest_draw.pixel_dma_us,
                     slowest_draw.control_calls);
        }
#endif
        ESP_LOGI(TAG,
                 "BRINGUP IMU/LCD window=%u mode=%s frames=%u max_draw_us=%lld elapsed_us=%lld "
                 "pca_seq=%" PRIu32 "->%" PRIu32 " draw=%s imu_done=%d",
                 sequence, refresh ? "refresh" : "idle", frames,
                 static_cast<long long>(max_draw_us),
                 static_cast<long long>(esp_timer_get_time() - started), pca_start,
                 PcaTransactionSequence(), esp_err_to_name(result), imu_done);
        return imu_done && result == ESP_OK;
    }

    void RunImuLcdAb() {
        if (!display_ || !imu_probe_panel_ || !display_->IsSetupUICalled() ||
            imu_task_running_.load()) {
            ESP_LOGW(TAG, "BRINGUP IMU/LCD A/B unavailable");
            return;
        }
        std::unique_ptr<uint16_t[]> pixels(new (std::nothrow)
                                               uint16_t[kImuProbeTileSize * kImuProbeTileSize]);
        if (!pixels) {
            ESP_LOGW(TAG, "BRINGUP IMU/LCD A/B buffer unavailable");
            return;
        }

        constexpr unsigned kWindowCount = 6;
        unsigned completed = 0;
        for (unsigned index = 0; index < kWindowCount; ++index) {
            if (!RunImuLcdWindow(index + 1, index % 2 != 0, pixels.get()))
                break;
            ++completed;
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        ESP_LOGI(TAG, "BRINGUP IMU/LCD A/B complete: windows=%u/%u", completed, kWindowCount);
    }

    void RunTfWavProbe(std::optional<uint32_t> saved_id = {}) {
        if (!storage_ || !storage_->ready()) {
            ESP_LOGW(TAG, "BRINGUP TF/WAV unavailable: card not mounted");
            return;
        }

        constexpr std::size_t kSamplesPerBlock = 640;
        constexpr std::size_t kBlocks = 50;
        using SampleBlock = std::array<int16_t, kSamplesPerBlock>;
        std::unique_ptr<SampleBlock[]> blocks(new (std::nothrow) SampleBlock[2]);
        if (!blocks) {
            ESP_LOGW(TAG, "BRINGUP TF/WAV unavailable: no buffer");
            return;
        }
        SampleBlock& expected = blocks[0];
        SampleBlock& readback = blocks[1];
        const auto fill_samples = [&expected](std::size_t block) {
            for (std::size_t index = 0; index < expected.size(); ++index) {
                const auto sample_index = block * expected.size() + index;
                expected[index] =
                    static_cast<int16_t>(static_cast<int>((sample_index * 97U) & 0x7FFFU) - 16384);
            }
        };

        char path[64];
        std::snprintf(path, sizeof(path), "/sdcard/diagnostics/tf-probe-%08" PRIx32 ".wav",
                      saved_id ? *saved_id : esp_random());
        int64_t write_us = 0;
        if (!saved_id) {
            HiYaKaWavWriter writer;
            const int64_t write_started = esp_timer_get_time();
            if (!writer.Open(path, 16000, 2, true)) {
                ESP_LOGW(TAG, "BRINGUP TF/WAV create failed: %s", path);
                return;
            }
            std::size_t written = 0;
            for (; written < kBlocks; ++written) {
                fill_samples(written);
                if (!writer.Append(expected.data(), expected.size()))
                    break;
            }
            const bool closed = writer.Close();
            write_us = esp_timer_get_time() - write_started;
            if (!closed || written != kBlocks) {
                ESP_LOGW(TAG, "BRINGUP TF/WAV write failed: blocks=%u closed=%d path=%s",
                         static_cast<unsigned>(written), closed, path);
                return;
            }
        }

        // Independent oracle for a one-second, 16 kHz, stereo PCM16 file.
        constexpr std::array<uint8_t, 44> kHeader = {{
            'R',
            'I',
            'F',
            'F',
            0x24,
            0xFA,
            0,
            0,
            'W',
            'A',
            'V',
            'E',
            'f',
            'm',
            't',
            ' ',
            16,
            0,
            0,
            0,
            1,
            0,
            2,
            0,
            0x80,
            0x3E,
            0,
            0,
            0,
            0xFA,
            0,
            0,
            4,
            0,
            16,
            0,
            'd',
            'a',
            't',
            'a',
            0,
            0xFA,
            0,
            0,
        }};
        const int64_t read_started = esp_timer_get_time();
        FILE* reopened = std::fopen(path, "rb");
        if (!reopened) {
            ESP_LOGW(TAG, "BRINGUP TF/WAV reopen failed: %s", path);
            return;
        }
        std::array<uint8_t, kHeader.size()> header;
        const bool header_ok =
            std::fread(header.data(), 1, header.size(), reopened) == header.size() &&
            header == kHeader;
        std::size_t verified = 0;
        for (; header_ok && verified < kBlocks; ++verified) {
            fill_samples(verified);
            if (std::fread(readback.data(), sizeof(int16_t), readback.size(), reopened) !=
                    readback.size() ||
                readback != expected) {
                break;
            }
        }
        const bool exact_end = std::fgetc(reopened) == EOF && !std::ferror(reopened);
        const bool read_closed = std::fclose(reopened) == 0;
        const bool passed = header_ok && verified == kBlocks && exact_end && read_closed;
        ESP_LOGI(TAG,
                 "BRINGUP TF/WAV verify: result=%s header=%d pcm_bytes=%u exact_end=%d "
                 "write_us=%lld read_us=%lld source=%s path=%s",
                 passed ? "ok" : "failed", header_ok,
                 static_cast<unsigned>(verified * kSamplesPerBlock * sizeof(int16_t)), exact_end,
                 static_cast<long long>(write_us),
                 static_cast<long long>(esp_timer_get_time() - read_started),
                 saved_id ? "existing" : "fresh", path);
    }

    void ExportLabMicWav() {
        const uint32_t id = lab_last_probe_id_.load();
        if (id == 0) {
            ESP_LOGW(TAG, "BRINGUP MIC WAV unavailable");
            return;
        }
        char path[72];
        FormatMicProbePath(path, id);
        FILE* opened = std::fopen(path, "rb");
        if (!opened) {
            ESP_LOGW(TAG, "BRINGUP MIC WAV reopen failed: %s", path);
            return;
        }
        std::unique_ptr<FILE, decltype(&std::fclose)> file(opened, std::fclose);
        constexpr long kMaxWavBytes = 256044;  // Four seconds of 16 kHz stereo PCM16.
        const long length = std::fseek(file.get(), 0, SEEK_END) == 0 ? std::ftell(file.get()) : -1;
        if (length <= 44 || length > kMaxWavBytes || std::fseek(file.get(), 0, SEEK_SET) != 0) {
            ESP_LOGW(TAG, "BRINGUP MIC WAV invalid length: %ld", length);
            return;
        }

        ESP_LOGI(TAG, "BRINGUP MIC WAV BEGIN id=%08" PRIx32 " bytes=%ld", id, length);
        std::array<uint8_t, 384> raw;
        std::array<unsigned char, 513> encoded;
        uint32_t crc = 0;
        long offset = 0;
        while (offset < length) {
            const auto count =
                static_cast<std::size_t>(std::min(static_cast<long>(raw.size()), length - offset));
            std::size_t produced = 0;
            if (std::fread(raw.data(), 1, count, file.get()) != count ||
                mbedtls_base64_encode(encoded.data(), encoded.size(), &produced, raw.data(),
                                      count) != 0) {
                ESP_LOGW(TAG, "BRINGUP MIC WAV stream failed at offset=%ld", offset);
                return;
            }
            crc = esp_crc32_le(crc, raw.data(), count);
            ESP_LOGI(TAG, "BRINGUP MIC WAV DATA offset=%ld %.*s", offset,
                     static_cast<int>(produced), reinterpret_cast<const char*>(encoded.data()));
            offset += static_cast<long>(count);
        }
        ESP_LOGI(TAG, "BRINGUP MIC WAV END id=%08" PRIx32 " bytes=%ld crc32=%08" PRIx32, id, length,
                 crc);
    }

    void StartImuLcdProbe() {
        if (imu_lcd_probe_running_.exchange(true)) {
            ESP_LOGW(TAG, "BRINGUP IMU/LCD A/B already running");
            return;
        }
        const BaseType_t created = xTaskCreate(
            [](void* context) {
                auto* self = static_cast<HiYaKaBoard*>(context);
                self->RunImuLcdAb();
                self->imu_lcd_probe_running_.store(false);
                vTaskDelete(nullptr);
            },
            "hi_yaka_imu_lcd", 4096, this, 2, nullptr);
        if (created != pdPASS) {
            imu_lcd_probe_running_.store(false);
            ESP_LOGE(TAG, "BRINGUP IMU/LCD A/B task creation failed");
        }
    }

    void StartImuConsole() {
        const BaseType_t created = xTaskCreate(
            [](void* context) {
                auto* self = static_cast<HiYaKaBoard*>(context);
                std::array<char, 16> command{};
                size_t length = 0;
                ESP_LOGI(TAG, "BRINGUP UART imu-sample ready");
                ESP_LOGI(TAG, "BRINGUP UART imu-lcd-ab ready");
                ESP_LOGI(TAG,
                         "BRINGUP UART tf-wav ready; tf-read accepts an eight-digit fixture ID");
                ESP_LOGI(TAG, "BRINGUP UART nfc-scan nfc-stop mic-probe mic-wav ready");
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
                ESP_LOGI(TAG, "BRINGUP UART mic-level ready");
                ESP_LOGI(TAG, "BRINGUP UART tf-info ready");
#endif
                // The default UART console VFS reads its FIFO without blocking.
                for (;;) {
                    char input[32];
                    const ssize_t bytes = read(STDIN_FILENO, input, sizeof(input));
                    for (ssize_t i = 0; i < bytes; ++i) {
                        const char value = input[i];
                        if (value == '\r' || value == '\n') {
                            if (length <= command.size()) {
                                const std::string_view request(command.data(), length);
                                if (request == "imu-sample") {
                                    const bool started = !self->imu_lcd_probe_running_.load() &&
                                                         self->SetImuMonitoring(true);
                                    ESP_LOGI(TAG, "BRINGUP UART imu-sample result=%s",
                                             started ? "started" : "busy-or-unavailable");
                                } else if (request == "imu-lcd-ab") {
                                    self->StartImuLcdProbe();
                                } else if (request == "tf-wav") {
                                    self->RunTfWavProbe();
                                } else if (request.starts_with("tf-read ") &&
                                           request.size() == 16) {
                                    uint32_t id = 0;
                                    const char* const end = request.data() + request.size();
                                    const auto parsed =
                                        std::from_chars(request.data() + 8, end, id, 16);
                                    if (parsed.ec == std::errc{} && parsed.ptr == end) {
                                        self->RunTfWavProbe(id);
                                    } else {
                                        ESP_LOGW(TAG, "BRINGUP TF/WAV invalid fixture ID");
                                    }
                                } else if (request == "nfc-scan") {
                                    ESP_LOGI(TAG, "BRINGUP UART nfc-scan started=%d",
                                             self->BeginNfcScan());
                                } else if (request == "nfc-stop") {
                                    self->CancelNfcScan();
                                    ESP_LOGI(TAG, "BRINGUP UART nfc-stop requested");
                                } else if (request == "mic-probe") {
                                    Application::GetInstance().Schedule(
                                        [self]() { self->ToggleLabRecording(true); });
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
                                } else if (request == "mic-level") {
                                    Application::GetInstance().Schedule(
                                        [self]() { self->ToggleLabRecording(true, true); });
                                } else if (request == "tf-info") {
                                    Application::GetInstance().Schedule([self]() {
                                        if (!self->lab_record_active_.load() &&
                                            !self->player_.active())
                                            self->RequestLauncherIo(kReadSpace);
                                        else
                                            ESP_LOGW(TAG, "BRINGUP TF info busy");
                                    });
#endif
                                } else if (request == "mic-wav") {
                                    self->ExportLabMicWav();
                                }
                            }
                            length = 0;
                        } else if (length <= command.size()) {
                            if (length < command.size())
                                command[length] = value;
                            ++length;
                        }
                    }
                    vTaskDelay(pdMS_TO_TICKS(30));
                }
            },
            "hi_yaka_console", 4096, this, 2, nullptr);
        if (created != pdPASS) {
            ESP_LOGE(TAG, "BRINGUP UART imu-sample task creation failed");
        }
    }

    uint32_t PcaTransactionSequence() const {
        return pca9557_ != nullptr ? pca9557_->transaction_sequence() : 0;
    }
#endif

    void ForcePaDisabled() {
        // Preload the low output latch before enabling the PA pin's output driver.
        esp_err_t result = gpio_set_level(YAKA_AUDIO_PA_ENABLE_GPIO, 0);
        gpio_config_t config = {};
        config.pin_bit_mask = 1ULL << YAKA_AUDIO_PA_ENABLE_GPIO;
        config.mode = GPIO_MODE_OUTPUT;
        config.pull_up_en = GPIO_PULLUP_DISABLE;
        config.pull_down_en = GPIO_PULLDOWN_ENABLE;
        config.intr_type = GPIO_INTR_DISABLE;
        if (result == ESP_OK)
            result = gpio_config(&config);
#if CONFIG_HI_YAKA_FIRST_ARTICLE
        pa_gpio_ready_ = result == ESP_OK;
#endif
        if (result == ESP_OK) {
            ESP_LOGI(TAG, "PA safety interlock active: GPIO%d forced low",
                     static_cast<int>(YAKA_AUDIO_PA_ENABLE_GPIO));
        } else {
            ESP_LOGE(TAG, "PA safety interlock failed: %s", esp_err_to_name(result));
        }
    }

    void LogPlatformBaseline() {
        uint32_t flash_id = 0;
        uint32_t flash_size = 0;
        esp_err_t id_result = esp_flash_read_id(nullptr, &flash_id);
        esp_err_t size_result = esp_flash_get_size(nullptr, &flash_size);

        ESP_LOGI(TAG, "M1 board=hi-yaka target=esp32c6 psram=unsupported");
        ESP_LOGI(TAG, "Reset reason=%d", static_cast<int>(esp_reset_reason()));
        if (id_result == ESP_OK && size_result == ESP_OK) {
            ESP_LOGI(TAG, "Flash id=0x%08" PRIx32 " size=%" PRIu32 " bytes", flash_id,
                     flash_size);
        } else {
            ESP_LOGE(TAG, "Flash query failed: id=%s size=%s", esp_err_to_name(id_result),
                     esp_err_to_name(size_result));
        }

        ESP_LOGI(TAG, "Internal heap free=%u largest=%u",
                 static_cast<unsigned>(
                     heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 static_cast<unsigned>(
                     heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    }

    void InitializeI2c() {
        i2c_master_bus_config_t config = {};
        config.i2c_port = YAKA_I2C_PORT;
        config.sda_io_num = YAKA_I2C_SDA_GPIO;
        config.scl_io_num = YAKA_I2C_SCL_GPIO;
        config.clk_source = I2C_CLK_SRC_DEFAULT;
        config.glitch_ignore_cnt = 7;
        config.intr_priority = 0;
        config.trans_queue_depth = 0;
        config.flags.enable_internal_pullup = 0;
        ESP_ERROR_CHECK(i2c_new_master_bus(&config, &i2c_bus_));
        ESP_LOGI(TAG, "I2C initialized: port=%d SDA=%d SCL=%d frequency=%d Hz",
                 static_cast<int>(YAKA_I2C_PORT), static_cast<int>(YAKA_I2C_SDA_GPIO),
                 static_cast<int>(YAKA_I2C_SCL_GPIO), YAKA_I2C_FREQUENCY_HZ);
    }

    void InitializePca9557SafeState() {
        pca_safe_state_verified_ = false;
        pca9557_ = std::make_unique<HiYaKaPca9557>(i2c_bus_);
        esp_err_t result = ESP_FAIL;
        for (int attempt = 0; attempt < 5; ++attempt) {
            result = pca9557_->InitializeSafe();
            if (result == ESP_OK) {
                if (attempt > 0) {
                    ESP_LOGW(TAG, "PCA9557 safe state recovered on attempt %d", attempt + 1);
                }
                break;
            }
            if (attempt < 4) {
                vTaskDelay(pdMS_TO_TICKS(25));
            }
        }
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "PCA9557 safe initialization failed: %s", esp_err_to_name(result));
            pca9557_.reset();
            return;
        }

        // InitializeSafe already reads back the output and configuration. An
        // extra I2C read here can fail transiently after a verified safe write.
        pca_safe_state_verified_ = true;
        ESP_LOGI(TAG, "PCA9557 safe state confirmed by InitializeSafe");
    }

#if CONFIG_HI_YAKA_ENABLE_DISPLAY
    void InitializeDisplay() {
        if (pca9557_ == nullptr || !pca9557_->ready()) {
            ESP_LOGE(TAG, "display skipped: PCA9557 is not ready");
            return;
        }

#if CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
        ESP_LOGI(TAG, "LCD transport: slow GPIO diagnostic");
#else
        ESP_LOGI(TAG, "LCD transport: PARLIO clock_hz=%d", YAKA_LCD_PIXEL_CLOCK_HZ);
#endif
#if CONFIG_HI_YAKA_FIRST_ARTICLE
        ESP_LOGI(TAG, "first-article LCD: MOSI=%d SCLK=%d view=%dx%d gap_y=%d", YAKA_LCD_MOSI_GPIO,
                 YAKA_LCD_SCLK_GPIO, YAKA_LCD_VIEW_WIDTH, YAKA_LCD_VIEW_HEIGHT,
                 YAKA_LCD_VIEW_GAP_Y);
#endif

        esp_lcd_panel_io_handle_t panel_io = nullptr;
        esp_err_t result = hi_yaka_new_expander_lcd_io(
            pca9557_.get(), YAKA_LCD_PIXEL_CLOCK_HZ, &panel_io);
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "LCD expander IO initialization failed: %s", esp_err_to_name(result));
            return;
        }

#if CONFIG_HI_YAKA_FIRST_ARTICLE && !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
        // Compare the outputs while the panel is held in reset by the expander.
        const auto audit_clock = [](esp_lcd_panel_io_handle_t io, const char* mode) {
            ESP_LOGI(TAG, "LCD idle clock audit: %s", mode);
            LogPadEdges("LCD", "before NOP", YAKA_LCD_SCLK_GPIO, 200);
            const esp_err_t nop = esp_lcd_panel_io_tx_param(io, 0x00, nullptr, 0);
            ESP_LOGI(TAG, "LCD idle clock audit NOP: %s", esp_err_to_name(nop));
            LogPadEdges("LCD", "after NOP", YAKA_LCD_SCLK_GPIO, 200);
        };
        audit_clock(panel_io, "native clock out");
        result = esp_lcd_panel_io_del(panel_io);
        if (result == ESP_OK) {
            result = hi_yaka_new_expander_lcd_io(pca9557_.get(), YAKA_LCD_PIXEL_CLOCK_HZ, &panel_io,
                                                 true);
        }
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "LCD PARLIO data-clock initialization failed: %s",
                     esp_err_to_name(result));
            return;
        }
        audit_clock(panel_io, "data-line clock");
        ESP_LOGI(TAG, "LCD transport: PARLIO data-line clock_hz=%d", YAKA_LCD_PIXEL_CLOCK_HZ);
#endif

        // Hold reset low, then release it. Safe initialization already placed it low.
        result = pca9557_->SetOutputBit(YAKA_PCA9557_LCD_RST_BIT, false);
        if (result == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(20));
            result = pca9557_->SetOutputBit(YAKA_PCA9557_LCD_RST_BIT, true);
            vTaskDelay(pdMS_TO_TICKS(120));
        }
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "LCD reset sequence failed: %s", esp_err_to_name(result));
            esp_lcd_panel_io_del(panel_io);
            return;
        }

        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
        panel_config.bits_per_pixel = 16;
        esp_lcd_panel_handle_t panel = nullptr;
#if CONFIG_HI_YAKA_FIRST_ARTICLE
        // Rotate the revised module 180 degrees in landscape so the buttons
        // sit below the text. Use the same transform for LVGL and the probe.
        constexpr bool kMirrorX = false;
        constexpr bool kMirrorY = true;
#else
        constexpr bool kMirrorX = true;
        constexpr bool kMirrorY = false;
#endif
        constexpr bool kSwapXY = true;
        result = esp_lcd_new_panel_st7789(panel_io, &panel_config, &panel);
        if (result == ESP_OK) {
            result = esp_lcd_panel_reset(panel);
        }
        if (result == ESP_OK) {
            result = esp_lcd_panel_init(panel);
        }
        if (result == ESP_OK) {
            result = esp_lcd_panel_swap_xy(panel, kSwapXY);
        }
        if (result == ESP_OK) {
            result = esp_lcd_panel_mirror(panel, kMirrorX, kMirrorY);
        }
        if (result == ESP_OK) {
            result = esp_lcd_panel_set_gap(
                panel, YAKA_LCD_VIEW_GAP_X, YAKA_LCD_VIEW_GAP_Y);
        }
#if CONFIG_HI_YAKA_FIRST_ARTICLE
        if (result == ESP_OK)
            result = esp_lcd_panel_invert_color(panel, true);
#endif
        if (result == ESP_OK) {
            // esp_lcd_panel_init() leaves ST7789 display output disabled.
            // Enable it before the visual color probe; otherwise successful
            // RAM writes cannot be interpreted as a visible-panel test.
            result = esp_lcd_panel_disp_on_off(panel, true);
        }
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "ST7789 initialization failed: %s", esp_err_to_name(result));
            if (panel != nullptr) {
                esp_lcd_panel_del(panel);
            }
            esp_lcd_panel_io_del(panel_io);
            return;
        }

#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
        // The product launcher is the first LVGL screen in this build.
#elif CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS
        // Show unmistakable colors before LVGL can replace the panel contents.
        // The panel has no readback path, so API success is only transport evidence.
        constexpr size_t kRowsPerTransfer = 20;
        constexpr std::array<uint16_t, 6> kTestColors = {0xF800, 0x07E0, 0x001F,
                                                         0xFFFF, 0x0000, 0x0000};
        constexpr std::array<const char*, 6> kColorNames = {"red",   "green", "blue",
                                                            "white", "black", "border"};
        auto* test_pixels = static_cast<uint16_t*>(heap_caps_malloc(
            YAKA_LCD_VIEW_WIDTH * kRowsPerTransfer * sizeof(uint16_t),
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        if (test_pixels != nullptr) {
            for (size_t color_index = 0; color_index < kTestColors.size();
                 ++color_index) {
                std::fill_n(test_pixels, YAKA_LCD_VIEW_WIDTH * kRowsPerTransfer,
                            __builtin_bswap16(kTestColors[color_index]));
                esp_err_t draw_result = ESP_OK;
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                const int64_t frame_start = esp_timer_get_time();
                int64_t transfer_us = 0;
                unsigned rows_drawn = 0;
#endif
                for (int y = 0; y < YAKA_LCD_VIEW_HEIGHT;
                     y += static_cast<int>(kRowsPerTransfer)) {
                    const int end =
                        std::min(y + static_cast<int>(kRowsPerTransfer), YAKA_LCD_VIEW_HEIGHT);
                    if (color_index == kTestColors.size() - 1) {
                        for (int row = y; row < end; ++row) {
                            auto* pixels = test_pixels + (row - y) * YAKA_LCD_VIEW_WIDTH;
                            const bool edge = row < 2 || row >= YAKA_LCD_VIEW_HEIGHT - 2;
                            std::fill_n(pixels, YAKA_LCD_VIEW_WIDTH, edge ? 0xffff : 0);
                            std::fill_n(pixels, 2, 0xffff);
                            std::fill_n(pixels + YAKA_LCD_VIEW_WIDTH - 2, 2, 0xffff);
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                            if (row >= YAKA_LCD_VIEW_HEIGHT - 14 &&
                                row < YAKA_LCD_VIEW_HEIGHT - 6) {
                                std::fill_n(pixels + 8, 24, 0xffff);
                            }
#endif
                        }
                    }
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                    const int64_t draw_start = esp_timer_get_time();
#endif
                    draw_result = esp_lcd_panel_draw_bitmap(panel, 0, y, YAKA_LCD_VIEW_WIDTH, end,
                                                            test_pixels);
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                    transfer_us += esp_timer_get_time() - draw_start;
#endif
                    if (draw_result != ESP_OK) {
                        break;
                    }
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                    rows_drawn += end - y;
#endif
                    vTaskDelay(1);
                }
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                ESP_LOGI(TAG,
                         "LCD benchmark frame: color=%s rows=%u payload_bytes=%u draw_us=%lld "
                         "wall_us=%lld result=%s",
                         kColorNames[color_index], rows_drawn,
                         static_cast<unsigned>(rows_drawn * YAKA_LCD_VIEW_WIDTH * sizeof(uint16_t)),
                         static_cast<long long>(transfer_us),
                         static_cast<long long>(esp_timer_get_time() - frame_start),
                         esp_err_to_name(draw_result));
#endif
                ESP_LOGI(TAG, "LCD color test %s: %s",
                         kColorNames[color_index],
                         esp_err_to_name(draw_result));
                if (color_index == 0 && draw_result == ESP_OK) {
                    ESP_LOGI(
                        TAG, "LCD color test backlight=%s",
                        esp_err_to_name(pca9557_->SetOutputBit(YAKA_PCA9557_LCD_BL_BIT, true)));
                }
                vTaskDelay(pdMS_TO_TICKS(1500));
            }
#if CONFIG_HI_YAKA_FIRST_ARTICLE
            constexpr int kTileSize = 48;
            constexpr int kTileX = (YAKA_LCD_VIEW_WIDTH - kTileSize) / 2;
            constexpr int kTileY = (YAKA_LCD_VIEW_HEIGHT - kTileSize) / 2;
            constexpr unsigned kTileDraws = 12;
            static_assert(kTileSize * kTileSize <= YAKA_LCD_VIEW_WIDTH * kRowsPerTransfer);
            for (unsigned i = 0; i < kTileDraws; ++i) {
                const uint16_t color = kTestColors[i % 3];
                std::fill_n(test_pixels, kTileSize * kTileSize, __builtin_bswap16(color));
                const int64_t draw_start = esp_timer_get_time();
                const esp_err_t draw_result = esp_lcd_panel_draw_bitmap(
                    panel, kTileX, kTileY, kTileX + kTileSize, kTileY + kTileSize, test_pixels);
                ESP_LOGI(TAG,
                         "LCD benchmark tile: index=%u payload_bytes=%u draw_us=%lld result=%s",
                         i + 1, static_cast<unsigned>(kTileSize * kTileSize * sizeof(uint16_t)),
                         static_cast<long long>(esp_timer_get_time() - draw_start),
                         esp_err_to_name(draw_result));
                vTaskDelay(pdMS_TO_TICKS(150));
            }
#endif
            free(test_pixels);
        } else {
            ESP_LOGE(TAG, "LCD color test skipped: no internal buffer");
        }
#endif

        // Landscape orientation and the centered RAM gap were visually checked
        // on one board; repeated cold starts and refresh stability remain open.
#if CONFIG_HI_YAKA_FIRST_ARTICLE && !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
        // CS and D/C use I2C, so start the UI with one transaction per strip.
        constexpr int kStartupClearRows = 20;
#else
        constexpr int kStartupClearRows = 1;
#endif
        display_ = std::make_unique<SpiLcdDisplay>(
            panel_io, panel, YAKA_LCD_VIEW_WIDTH, YAKA_LCD_VIEW_HEIGHT, YAKA_LCD_OFFSET_X,
            YAKA_LCD_OFFSET_Y, kMirrorX, kMirrorY, kSwapXY, kStartupClearRows);
#if CONFIG_HI_YAKA_FIRST_ARTICLE
        imu_probe_panel_ = panel;
#if !CONFIG_HI_YAKA_LCD_GPIO_DIAGNOSTIC
        imu_probe_io_ = panel_io;
#endif
#endif
        backlight_ = std::make_unique<ExpanderBacklight>(*pca9557_);
        backlight_->RestoreBrightness();
        uint8_t output = 0;
        uint8_t configuration = 0;
        const esp_err_t backlight_readback =
            pca9557_->ReadBack(&output, &configuration);
        ESP_LOGI(TAG, "LCD backlight latch: result=%s output=0x%02X config=0x%02X BL=%u",
                 esp_err_to_name(backlight_readback), output, configuration,
                 static_cast<unsigned>((output >> YAKA_PCA9557_LCD_BL_BIT) & 1U));
        uint8_t pin_levels = 0;
        const esp_err_t pin_readback = pca9557_->ReadPinLevels(&pin_levels);
        ESP_LOGI(TAG, "LCD PCA9557 pin levels: result=%s input=0x%02X RST=%u CS=%u DC=%u BL=%u",
                 esp_err_to_name(pin_readback), pin_levels,
                 static_cast<unsigned>((pin_levels >> YAKA_PCA9557_LCD_RST_BIT) & 1U),
                 static_cast<unsigned>((pin_levels >> YAKA_PCA9557_LCD_CS_BIT) & 1U),
                 static_cast<unsigned>((pin_levels >> YAKA_PCA9557_LCD_DC_BIT) & 1U),
                 static_cast<unsigned>((pin_levels >> YAKA_PCA9557_LCD_BL_BIT) & 1U));
        ESP_LOGW(TAG, "LCD candidate enabled: orientation/color/inversion require L1 verification");
    }
#endif

#if CONFIG_HI_YAKA_ENABLE_AUXILIARY_SENSORS
    void InitializeAuxiliarySensors() {
        const esp_err_t imu_probe =
            i2c_master_probe(i2c_bus_, YAKA_QMI8658A_I2C_ADDRESS, 100);
        if (imu_probe == ESP_OK) {
            qmi8658a_ = std::make_unique<HiYaKaQmi8658a>(i2c_bus_);
            const esp_err_t result = qmi8658a_->Initialize();
            if (result != ESP_OK) {
                ESP_LOGE(TAG, "QMI8658A initialization failed: %s", esp_err_to_name(result));
                qmi8658a_.reset();
            }
        } else {
            ESP_LOGW(TAG, "QMI8658A unavailable at 0x%02X: %s",
                     YAKA_QMI8658A_I2C_ADDRESS, esp_err_to_name(imu_probe));
        }

        // A PN532 leaving low-power may NACK the address-only probe that wakes
        // it. Do not gate the real transport on that probe: the driver performs
        // the required wake delay, retries and firmware-version transaction.
        pn532_ = std::make_unique<HiYaKaPn532>(i2c_bus_);
        const esp_err_t nfc_result = pn532_->Initialize();
        if (nfc_result != ESP_OK) {
            ESP_LOGE(TAG, "PN532 initialization failed: %s",
                     esp_err_to_name(nfc_result));
            pn532_.reset();
        }
    }
#endif

#if CONFIG_HI_YAKA_ENABLE_STORAGE
    void InitializeStorage() {
        storage_ = std::make_unique<HiYaKaStorage>();
        const esp_err_t result = storage_->Mount();
        if (result != ESP_OK) {
            storage_.reset();
            return;
        }
        recording_store_ = std::make_unique<hi_yaka::RecordingStore>(*storage_);
        const auto recovery = recording_store_->RecoverPending();
        ESP_LOGI(TAG, "recording recovery: recovered=%lu discarded=%lu failed=%lu",
                 static_cast<unsigned long>(recovery.recovered),
                 static_cast<unsigned long>(recovery.discarded),
                 static_cast<unsigned long>(recovery.failed));
        recording_port_ =
            std::make_unique<hi_yaka::RecordingStoragePortAdapter>(*recording_store_);
    }
#endif

#if CONFIG_HI_YAKA_ENABLE_AUDIO
    esp_err_t ProbeAudioAddressTwice(uint8_t address, const char* name) {
        esp_err_t result = ESP_ERR_NOT_FOUND;
        for (int attempt = 0; attempt < 5; ++attempt) {
            const esp_err_t first = i2c_master_probe(i2c_bus_, address, 100);
            const esp_err_t second = i2c_master_probe(i2c_bus_, address, 100);
            ESP_LOGI(TAG, "audio I2C 2xACK probe %s 0x%02X attempt=%d/5 first=%s second=%s",
                     name, address, attempt + 1, esp_err_to_name(first),
                     esp_err_to_name(second));
            if (first == ESP_OK && second == ESP_OK) {
                return ESP_OK;
            }
            result = second != ESP_OK ? second : first;
            if (attempt < 4) {
                vTaskDelay(pdMS_TO_TICKS(25));
            }
        }
        return result;
    }

    bool VerifyAudioIdentity(uint8_t address, const char* name, uint32_t clock_hz,
                             bool split_read, uint8_t first_reg, uint8_t first_expected,
                             uint8_t second_reg, uint8_t second_expected) {
        i2c_device_config_t config = {};
        config.dev_addr_length = I2C_ADDR_BIT_LEN_7;
        config.device_address = address;
        config.scl_speed_hz = clock_hz;
        i2c_master_dev_handle_t device = nullptr;
        const esp_err_t add_result = i2c_master_bus_add_device(i2c_bus_, &config, &device);
        if (add_result != ESP_OK) {
            ESP_LOGE(TAG, "%s identity device creation failed: %s", name,
                     esp_err_to_name(add_result));
            return false;
        }

        auto read_register = [device, split_read](uint8_t reg, uint8_t* value) {
            if (!split_read) {
                return i2c_master_transmit_receive(device, &reg, 1, value, 1, 100);
            }
            const esp_err_t pointer_result = i2c_master_transmit(device, &reg, 1, 100);
            if (pointer_result != ESP_OK) {
                return pointer_result;
            }
            return i2c_master_receive(device, value, 1, 100);
        };

        int valid_windows = 0;
        bool verified = false;
        for (int attempt = 0; attempt < 5 && !verified; ++attempt) {
            uint8_t primer_value = 0;
            const esp_err_t primer_result = read_register(first_reg, &primer_value);
            bool window_match = false;
            esp_err_t first_results[2] = {};
            esp_err_t second_results[2] = {};
            uint8_t first_ids[2] = {};
            uint8_t second_ids[2] = {};
            for (int round = 0; round < 2; ++round) {
                first_results[round] = read_register(first_reg, &first_ids[round]);
                second_results[round] = read_register(second_reg, &second_ids[round]);
                const bool match = first_results[round] == ESP_OK &&
                                   second_results[round] == ESP_OK &&
                                   first_ids[round] == first_expected &&
                                   second_ids[round] == second_expected;
                window_match = window_match || match;
            }
            if (window_match) {
                ++valid_windows;
            }
            verified = valid_windows >= 2;
            ESP_LOGI(TAG,
                     "%s identity attempt=%d/5 primer=%s rounds="
                     "[%s:0x%02X,%s:0x%02X][%s:0x%02X,%s:0x%02X] "
                     "window_match=%d valid_windows=%d/2",
                     name, attempt + 1, esp_err_to_name(primer_result),
                     esp_err_to_name(first_results[0]), first_ids[0],
                     esp_err_to_name(second_results[0]), second_ids[0],
                     esp_err_to_name(first_results[1]), first_ids[1],
                     esp_err_to_name(second_results[1]), second_ids[1],
                     window_match, valid_windows);
            if (!verified && attempt < 4) {
                vTaskDelay(pdMS_TO_TICKS(25));
            }
        }
        i2c_master_bus_rm_device(device);
        if (!verified) {
            ESP_LOGE(TAG, "%s identity not verified; audio codec construction blocked", name);
        }
        return verified;
    }

    void InitializeAudio() {
        const esp_err_t output_probe =
            ProbeAudioAddressTwice(YAKA_ES8311_I2C_ADDRESS, "ES8311");
        const esp_err_t input_probe =
            ProbeAudioAddressTwice(YAKA_ES7210_I2C_ADDRESS, "ES7210");
        ESP_LOGI(TAG, "audio address observations: ES8311=%s ES7210=%s",
                 esp_err_to_name(output_probe), esp_err_to_name(input_probe));

        // Address ACK may be a false positive or miss a responsive device.
        // Require two independent windows with complete, genuine ID pairs.
        const bool output_identity = VerifyAudioIdentity(
            YAKA_ES8311_I2C_ADDRESS, "ES8311", YAKA_I2C_FREQUENCY_HZ, false,
            0xFD, 0x83, 0xFE, 0x11);
        const bool input_identity = VerifyAudioIdentity(
            YAKA_ES7210_I2C_ADDRESS, "ES7210", 25000, true,
            0x3D, 0x72, 0x3E, 0x10);
        if (!output_identity || !input_identity) {
            ESP_LOGE(TAG, "real audio skipped: ES8311 identity=%d ES7210 identity=%d",
                     output_identity, input_identity);
            return;
        }

#if CONFIG_HI_YAKA_AUDIO_AB_DIAGNOSTICS
        HiYaKaRunAudioAbDiagnostics(i2c_bus_);
#endif

        // Lab builds isolate both physical microphones on a standard stereo
        // frame. This distinguishes a TDM/clock mismatch from a dead SDOUT1
        // path; the production candidate retains its three-channel TDM plan.
#if CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS
        audio_codec_ = std::make_unique<HiYaKaDiagnosticAudioCodec>(
#else
        audio_codec_ = std::make_unique<BoxAudioCodec>(
#endif
            i2c_bus_, AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE, YAKA_AUDIO_MCLK_GPIO,
            YAKA_AUDIO_BCLK_GPIO, YAKA_AUDIO_WS_GPIO,
#if CONFIG_HI_YAKA_FIRST_ARTICLE && !CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
            YAKA_AUDIO_DOUT_GPIO, YAKA_AUDIO_DIN_GPIO, GPIO_NUM_NC,
#else
            YAKA_AUDIO_DOUT_GPIO, YAKA_AUDIO_DIN_GPIO, YAKA_AUDIO_PA_ENABLE_GPIO,
#endif
            YAKA_ES8311_CODEC_ADDRESS, YAKA_ES7210_CODEC_ADDRESS,
#if CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS
            // Capture both ES7210 slots in the lab image. A single selected
            // slot makes esp_codec_dev reconfigure the RX interface to mono,
            // which hides whether MIC2 appears in the other physical slot.
            true, 24.0f, 1, 24.0f, YAKA_I2C_PORT, ES7210_SEL_MIC1 | ES7210_SEL_MIC2,
#if CONFIG_HI_YAKA_FIRST_ARTICLE
            true,  // Keep digital output available. The launcher also assigns PA_EN.
#else
            false,
#endif
            true, true
#if CONFIG_HI_YAKA_SPEECH_INTERRUPT
            ,
            &playback_speech_.callbacks(), &playback_speech_
#endif
        );
#else
            true, 24.0f, 2, 0.0f, YAKA_I2C_PORT,
            ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3, false, false, true);
#endif
        if (!audio_codec_->ready()) {
            ESP_LOGE(TAG, "audio codec initialization failed; audio disabled for this boot");
            audio_codec_.reset();
            ForcePaDisabled();
            return;
        }
#if CONFIG_HI_YAKA_SPEECH_INTERRUPT
        static_cast<HiYaKaDiagnosticAudioCodec*>(audio_codec_.get())
            ->SetPlaybackSpeechHelper(playback_speech_);
#endif
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
        ESP_LOGI(TAG, "audio codec ready; ES8311 controls PA_EN during output");
#elif CONFIG_HI_YAKA_FIRST_ARTICLE
        ESP_LOGI(TAG, "audio codec ready; speaker PA stays off until ACT_A long press");
#else
        ESP_LOGW(TAG, "audio codec/I2S candidate enabled; speaker PA is hard-disabled");
#endif
#if CONFIG_HI_YAKA_AUDIO_AB_DIAGNOSTICS || CONFIG_HI_YAKA_AUDIO_BASELINE_DIAGNOSTICS
        audio_codec_->EnableInput(true);
        vTaskDelay(pdMS_TO_TICKS(150));
        audio_codec_->LogInputDiagnostics();
        std::vector<int16_t> baseline(512, 0);
        const bool baseline_read = audio_codec_->InputData(baseline);
        std::size_t baseline_nonzero = 0;
        int baseline_peak = 0;
        for (int16_t sample : baseline) {
            baseline_nonzero += sample != 0;
            baseline_peak = std::max(baseline_peak, sample < 0 ? -static_cast<int>(sample)
                                                       : static_cast<int>(sample));
        }
        ESP_LOGI(TAG, "audio C paired baseline: read=%d nonzero=%u peak=%d first=%d,%d,%d,%d",
                 baseline_read, static_cast<unsigned>(baseline_nonzero), baseline_peak,
                 baseline[0], baseline[1], baseline[2], baseline[3]);
        vTaskDelay(pdMS_TO_TICKS(25000));
        audio_codec_->LogInputDiagnostics();
        LogI2sPadEdges("MCLK", YAKA_AUDIO_MCLK_GPIO, 1000);
        LogI2sPadEdges("BCLK", YAKA_AUDIO_BCLK_GPIO, 10000);
        LogI2sPadEdges("WS", YAKA_AUDIO_WS_GPIO, 20000);
        LogI2sPadEdges("SDOUT1", YAKA_AUDIO_DIN_GPIO, 20000);
        ESP_LOGI(TAG, "C GPIO13 weak pulldown set=%s",
                 esp_err_to_name(gpio_set_pull_mode(YAKA_AUDIO_DIN_GPIO, GPIO_PULLDOWN_ONLY)));
        vTaskDelay(pdMS_TO_TICKS(100));
        audio_codec_->LogInputDiagnostics();
        ESP_LOGI(TAG, "C GPIO13 weak pullup set=%s",
                 esp_err_to_name(gpio_set_pull_mode(YAKA_AUDIO_DIN_GPIO, GPIO_PULLUP_ONLY)));
        vTaskDelay(pdMS_TO_TICKS(100));
        audio_codec_->LogInputDiagnostics();
        ESP_LOGI(TAG, "C GPIO13 restore floating=%s",
                 esp_err_to_name(gpio_set_pull_mode(YAKA_AUDIO_DIN_GPIO, GPIO_FLOATING)));
        audio_codec_->EnableInput(false);
#endif
    }
#endif

#if CONFIG_HI_YAKA_ENABLE_INPUT || CONFIG_HI_YAKA_ENABLE_BATTERY
    void InitializeAdc() {
        adc_ = std::make_unique<HiYaKaAdc>();
        const esp_err_t result = adc_->Initialize();
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "ADC initialization failed: %s", esp_err_to_name(result));
            adc_.reset();
            return;
        }
        ESP_LOGI(TAG, "ADC ready: calibration=%d", adc_->calibrated());
    }
#endif

#if CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS
    void ToggleLabRecording(bool automatic = false, bool meter_only = false,
                            [[maybe_unused]] bool from_launcher = false) {
        if (lab_record_active_.load()) {
            if (automatic) {
                ESP_LOGW(TAG, "BRINGUP MIC probe busy");
                return;
            }
            lab_record_stop_requested_.store(true);
            if (feedback_ != nullptr) {
                feedback_->SetLabRecordingIndicator(false);
            }
            ESP_LOGI(TAG, "BRINGUP ACT_B microphone stop requested");
            return;
        }
        if (audio_codec_ == nullptr || feedback_ == nullptr ||
            (!meter_only && (storage_ == nullptr || !storage_->ready()))) {
            ESP_LOGE(TAG, "BRINGUP ACT_B microphone unavailable: codec=%d TF=%d light=%d",
                     audio_codec_ != nullptr, storage_ != nullptr && storage_->ready(),
                     feedback_ != nullptr);
            return;
        }
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
        if (!meter_only && (launcher_io_pending_ & kReadSpace) != 0) {
            ESP_LOGW(TAG, "BRINGUP microphone recording deferred while reading TF capacity");
            return;
        }
#endif

        lab_record_stop_requested_.store(false);
        lab_record_active_.store(true);
        lab_record_probe_id_ = automatic && !meter_only ? (esp_random() | 1U) : 0;
        lab_record_meter_only_ = meter_only;
        if (!automatic)
            ++lab_record_sequence_;
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
        if (from_launcher) {
            launcher_recording_ = true;
            launcher_record_error_ = nullptr;
            launcher_record_started_us_ = esp_timer_get_time();
            launcher_record_file_.clear();
            launcher_saved_record_ms_ = 0;
        }
#endif
        const BaseType_t created = xTaskCreate(
            [](void* context) {
                auto* self = static_cast<HiYaKaBoard*>(context);
                const uint32_t probe_id = self->lab_record_probe_id_;
                const bool meter_only = self->lab_record_meter_only_;
                char path[72] = {};
                bool user_recording = false;
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
                user_recording = self->launcher_recording_;
#endif
                char final_path[72] = {};
                bool path_ready = true;
                if (probe_id != 0) {
                    FormatMicProbePath(path, probe_id);
                } else if (user_recording) {
                    constexpr char kDirectory[] = "/sdcard/recordings";
                    const auto id = esp_random();
                    std::snprintf(path, sizeof(path), "%s/rec-%08" PRIx32 ".tmp", kDirectory, id);
                    std::snprintf(final_path, sizeof(final_path), "%s/rec-%08" PRIx32 ".wav",
                                  kDirectory, id);
                    struct stat existing{};
                    path_ready = (mkdir(kDirectory, 0775) == 0 || errno == EEXIST) &&
                                 stat(final_path, &existing) != 0 && errno == ENOENT;
                } else if (!meter_only) {
                    std::snprintf(path, sizeof(path), "/sdcard/diagnostics/act-b-%03lu.wav",
                                  static_cast<unsigned long>(self->lab_record_sequence_));
                }
                HiYaKaWavWriter writer;
                const std::size_t channels = self->audio_codec_->input_channels();
                uint64_t samples_written = 0;
                int64_t max_write_us = 0;
                int peak = 0;
                std::array<int, 2> channel_peaks{};
                std::array<uint64_t, 2> channel_squares{};
                bool complete = false;
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
                // Group several PCM frames per FAT write without growing the input ring.
                const std::size_t frames_per_chunk = meter_only ? 320 : 2048;
#else
                constexpr std::size_t frames_per_chunk = 320;
#endif
                constexpr uint32_t kMaximumSeconds = 180;
                constexpr uint32_t kProbeSeconds = 4;
                const uint32_t maximum_seconds =
                    probe_id != 0 || meter_only ? kProbeSeconds : kMaximumSeconds;
                const uint64_t sample_limit =
                    static_cast<uint64_t>(self->audio_codec_->input_sample_rate()) * channels *
                    maximum_seconds;
                const bool opened = !meter_only && path_ready &&
                                    writer.Open(path, self->audio_codec_->input_sample_rate(),
                                                channels, probe_id != 0 || user_recording);
                const char* failure = "无法创建录音文件";
                if (opened || (meter_only && channels == channel_peaks.size())) {
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
                    auto* diagnostic =
                        static_cast<HiYaKaDiagnosticAudioCodec*>(self->audio_codec_.get());
                    const bool capture_started = diagnostic->StartInputTap();
#else
                    const bool capture_started = true;
                    self->audio_codec_->EnableInput(true);
                    vTaskDelay(pdMS_TO_TICKS(150));
                    self->audio_codec_->LogInputDiagnostics();
                    LogI2sPadEdges("MCLK", YAKA_AUDIO_MCLK_GPIO, 1000);
                    LogI2sPadEdges("BCLK", YAKA_AUDIO_BCLK_GPIO, 10000);
                    LogI2sPadEdges("WS", YAKA_AUDIO_WS_GPIO, 20000);
                    LogI2sPadEdges("SDOUT1", YAKA_AUDIO_DIN_GPIO, 20000);
                    ESP_LOGI(TAG, "BRINGUP I2S GPIO13 input level=%d; GPIO12/13 routing follows",
                             gpio_get_level(YAKA_AUDIO_DIN_GPIO));
                    gpio_dump_io_configuration(stdout,
                                               (1ULL << YAKA_AUDIO_WS_GPIO) |
                                               (1ULL << YAKA_AUDIO_DIN_GPIO));
#endif
                    failure = capture_started ? "未取得音频样本" : "无法启动录音缓冲";
                    if (capture_started) {
                        if (meter_only) {
                            ESP_LOGI(TAG, "BRINGUP MIC level begin: channels=%u rate=%d",
                                     static_cast<unsigned>(channels),
                                     self->audio_codec_->input_sample_rate());
                        } else {
                            ESP_LOGI(TAG, "BRINGUP MIC RECORD START: %s channels=%u", path,
                                     static_cast<unsigned>(channels));
                        }
                    }
                    const auto batch_samples = frames_per_chunk * channels;
                    std::vector<int16_t> samples(batch_samples);
                    const auto store_samples = [&](size_t count) {
                        if (!meter_only) {
                            const auto started_at = esp_timer_get_time();
                            const bool appended = writer.Append(samples.data(), count);
                            max_write_us =
                                std::max(max_write_us, esp_timer_get_time() - started_at);
                            if (!appended) {
                                failure = "TF 卡写入失败";
                                ESP_LOGE(TAG, "BRINGUP MIC WAV append failed");
                                return false;
                            }
                        }
                        if (meter_only) {
                            for (size_t i = 0; i < count; ++i) {
                                const int sample = samples[i];
                                const size_t channel = i % channel_peaks.size();
                                channel_peaks[channel] =
                                    std::max(channel_peaks[channel], std::abs(sample));
                                channel_squares[channel] += static_cast<uint64_t>(sample * sample);
                            }
                        } else {
                            for (size_t i = 0; i < count; ++i)
                                peak = std::max(peak, std::abs(static_cast<int>(samples[i])));
                        }
                        samples_written += count;
                        return true;
                    };
                    bool read_ok = capture_started;
                    while (read_ok && !self->lab_record_stop_requested_.load() &&
                           samples_written < sample_limit) {
                        samples.resize(
                            std::min<uint64_t>(batch_samples, sample_limit - samples_written));
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
                        using TapRead = HiYaKaDiagnosticAudioCodec::TapRead;
                        const auto tap = diagnostic->ReadInputTap(samples);
                        const bool read = tap == TapRead::Ok;
                        if (!read) {
                            failure = tap == TapRead::Overflow ? "录音缓冲已满" : "采样等待超时";
                            ESP_LOGE(TAG, "BRINGUP MIC capture failure: %s",
                                     tap == TapRead::Overflow ? "input overflow" : "input timeout");
                        }
#else
                        const bool read = self->audio_codec_->InputData(samples);
                        if (!read)
                            ESP_LOGE(TAG, "BRINGUP MIC codec read failed");
#endif
                        read_ok = read && store_samples(samples.size());
                    }
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
                    if (capture_started) {
                        diagnostic->FreezeInputTap();
                        while (read_ok && user_recording && samples_written < sample_limit) {
                            samples.resize(
                                std::min<uint64_t>(batch_samples, sample_limit - samples_written));
                            const size_t count = diagnostic->ReadRemainingInputTap(samples);
                            if (count == 0)
                                break;
                            read_ok = store_samples(count);
                        }
                        if (!diagnostic->ReleaseInputTap() && read_ok) {
                            failure = "录音缓冲已满";
                            ESP_LOGE(TAG, "BRINGUP MIC input overflow at stop");
                            read_ok = false;
                        }
                    }
#else
                    self->audio_codec_->EnableInput(false);
#endif
                    complete = read_ok && (samples_written == sample_limit ||
                                           (probe_id == 0 && !meter_only && samples_written != 0));
                }
                std::string saved_file;
                if (meter_only) {
                    const auto frames = samples_written / channel_peaks.size();
                    const double divisor = frames == 0 ? 1 : frames;
                    ESP_LOGI(
                        TAG,
                        "BRINGUP MIC level result: ok=%d frames=%llu peaks=%d,%d rms=%.2f,%.2f",
                        complete, static_cast<unsigned long long>(frames), channel_peaks[0],
                        channel_peaks[1], std::sqrt(channel_squares[0] / divisor),
                        std::sqrt(channel_squares[1] / divisor));
                } else {
                    const bool closed = writer.Close();
                    ESP_LOGI(TAG,
                             "BRINGUP MIC RECORD STOP: %s samples=%llu peak=%d wav_closed=%d "
                             "complete=%d max_write_us=%" PRId64,
                             path, static_cast<unsigned long long>(samples_written), peak, closed,
                             complete, max_write_us);
                    if (probe_id != 0 && closed && complete) {
                        self->lab_last_probe_id_.store(probe_id);
                        ESP_LOGI(TAG, "BRINGUP MIC probe saved id=%08" PRIx32 " pcm_bytes=%lu",
                                 probe_id, static_cast<unsigned long>(writer.data_bytes()));
                    }
                    if (user_recording && opened) {
                        if (closed && complete && std::rename(path, final_path) == 0) {
                            const std::string_view saved(final_path);
                            saved_file = saved.substr(saved.find_last_of('/') + 1);
                        } else {
                            if (!closed || complete) {
                                failure = "无法提交录音文件";
                                ESP_LOGE(TAG, "BRINGUP MIC WAV commit failed: close=%d errno=%d",
                                         closed, errno);
                            }
                            std::remove(path);
                        }
                    }
                }
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
                const auto sample_rate = self->audio_codec_->input_sample_rate();
                const uint32_t recorded_ms = channels > 0 && sample_rate > 0
                                                 ? samples_written * 1000 / (channels * sample_rate)
                                                 : 0;
                Application::GetInstance().Schedule(
                    [self, user_recording, failure, recorded_ms, file = std::move(saved_file)] {
                        if (user_recording) {
                            self->launcher_record_file_ = file;
                            self->launcher_record_error_ = file.empty() ? failure : nullptr;
                            self->launcher_saved_record_ms_ = recorded_ms;
                            self->launcher_recording_ = false;
                        }
#else
                Application::GetInstance().Schedule([self] {
#endif
                        if (self->feedback_ != nullptr) {
                            self->feedback_->SetLabRecordingIndicator(false);
                        }
                        self->lab_record_active_.store(false);
                    });
                vTaskDelete(nullptr);
            },
            "hi_yaka_mic_act_b", 6144, this, 5, nullptr);
        if (created != pdPASS) {
            lab_record_active_.store(false);
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
            if (from_launcher) {
                launcher_recording_ = false;
                launcher_record_error_ = "无法启动录音任务";
            }
#endif
            ESP_LOGE(TAG, "BRINGUP ACT_B microphone task creation failed");
            return;
        }
        feedback_->SetLabRecordingIndicator(true);
        ESP_LOGI(TAG, "BRINGUP ACT_B microphone start requested; red LEDs on");
    }
#endif

#if CONFIG_HI_YAKA_ENABLE_INPUT
    void InitializeInput() {
        if (adc_ == nullptr) {
            ESP_LOGE(TAG, "input skipped: ADC unavailable");
            return;
        }
        input_ = std::make_unique<HiYaKaInput>(*adc_);
        const esp_err_t result = input_->Initialize(
            [this](hi_yaka::PhysicalKey key, hi_yaka::KeyGesture gesture) {
                Application::GetInstance().Schedule([this, key, gesture]() {
#if CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS
                    ESP_LOGI(TAG, "BRINGUP key: name=%s gesture=%s",
                             PhysicalKeyName(key),
                             gesture == hi_yaka::KeyGesture::kLongPress ? "LONG" : "PRESS");
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
                    if (launcher_active_ && launcher_.page() == LauncherPage::Device &&
                        launcher_detail_ == 2) {
                        if (gesture == hi_yaka::KeyGesture::kPress) {
                            launcher_last_key_ = PhysicalKeyName(key);
                        } else if (gesture == hi_yaka::KeyGesture::kLongPress &&
                                   key == hi_yaka::PhysicalKey::kBack) {
                            launcher_detail_ = -1;
                        }
                        RefreshLauncher();
                        return;
                    }
                    if (launcher_active_ && gesture == hi_yaka::KeyGesture::kPress) {
                        launcher_last_key_ = PhysicalKeyName(key);
                    }
                    if (launcher_active_ && gesture == hi_yaka::KeyGesture::kPress &&
                        key != hi_yaka::PhysicalKey::kPrimary &&
                        key != hi_yaka::PhysicalKey::kSecondary) {
                        HandleLauncherKey(key);
                        RefreshLauncher();
                        return;
                    }
#endif
#if CONFIG_HI_YAKA_ENABLE_FEEDBACK
                    if (key == hi_yaka::PhysicalKey::kPrimary &&
                        gesture == hi_yaka::KeyGesture::kPress && feedback_ != nullptr) {
                        ESP_LOGI(TAG, "BRINGUP motor: PWR_A -> warning pulse 80 ms");
                        feedback_->Emit(hi_yaka::FeedbackSignal::kWarning);
                    }
#endif
                    if (key == hi_yaka::PhysicalKey::kBack &&
                        gesture == hi_yaka::KeyGesture::kPress) {
                        ToggleLabRecording();
                    }
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                    if (key == hi_yaka::PhysicalKey::kConfirm &&
                        gesture == hi_yaka::KeyGesture::kPress) {
                        ESP_LOGI(TAG, "BRINGUP NFC scan requested: started=%d", BeginNfcScan());
                    }
                    if (key == hi_yaka::PhysicalKey::kSecondary &&
                        gesture == hi_yaka::KeyGesture::kPress) {
                        SetImuMonitoring(true);
                    }
#if !CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
                    if (key == hi_yaka::PhysicalKey::kConfirm &&
                        gesture == hi_yaka::KeyGesture::kLongPress && pa_gpio_ready_ &&
                        audio_codec_ != nullptr && !lab_record_active_ &&
                        !speaker_probe_running_.exchange(true)) {
                        const BaseType_t created = xTaskCreate(
                            [](void* context) {
                                auto* self = static_cast<HiYaKaBoard*>(context);
                                static_cast<HiYaKaDiagnosticAudioCodec*>(self->audio_codec_.get())
                                    ->PlaySpeakerProbe();
                                self->speaker_probe_running_ = false;
                                vTaskDelete(nullptr);
                            },
                            "hi_yaka_pa", 6144, this, 4, nullptr);
                        if (created != pdPASS) {
                            speaker_probe_running_ = false;
                            ESP_LOGE(TAG, "speaker probe task creation failed");
                        }
                    }
#endif
#endif
#endif
#if CONFIG_HI_YAKA_ENABLE_PRODUCT_RUNTIME
                    hi_yaka::RuntimeAdapter::Get().OnPhysicalInput(key, gesture);
#else
                    ESP_LOGI(TAG, "physical key=%s gesture=%s", PhysicalKeyName(key),
                             gesture == hi_yaka::KeyGesture::kLongPress ? "LONG" : "PRESS");
#endif
                });
            });
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "input initialization failed: %s", esp_err_to_name(result));
            input_.reset();
        }
    }
#endif

#if CONFIG_HI_YAKA_ENABLE_FEEDBACK
    void InitializeFeedback() {
        if (pca9557_ == nullptr) {
            ESP_LOGE(TAG, "feedback skipped: PCA9557 unavailable");
            return;
        }
        feedback_ = std::make_unique<HiYaKaFeedback>(*pca9557_);
        const esp_err_t result = feedback_->Initialize();
        if (result != ESP_OK) {
            ESP_LOGE(TAG, "feedback initialization failed: %s", esp_err_to_name(result));
            feedback_.reset();
        }
    }
#endif

    void ProbeExpectedI2cDevices() {
        for (const auto& device : kExpectedI2cDevices) {
#if CONFIG_HI_YAKA_FIRST_ARTICLE
            vTaskDelay(pdMS_TO_TICKS(20) + 1);
            const esp_err_t first = i2c_master_probe(i2c_bus_, device.address, 100);
            const esp_err_t immediate = i2c_master_probe(i2c_bus_, device.address, 100);
            ESP_LOGI(TAG, "first-article I2C %s 0x%02X: idle_first=%s immediate=%s", device.name,
                     device.address, esp_err_to_name(first), esp_err_to_name(immediate));
#else
            esp_err_t result = i2c_master_probe(i2c_bus_, device.address, 100);
            if (result == ESP_OK) {
                ESP_LOGI(TAG, "I2C present: %s at 0x%02X", device.name, device.address);
            } else {
                ESP_LOGW(TAG, "I2C missing: %s at 0x%02X (%s)", device.name, device.address,
                         esp_err_to_name(result));
            }
#endif
        }
    }

#if CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS
    void ScanI2cBusForDiagnostics() {
        unsigned found = 0;
        ESP_LOGI(TAG, "BRINGUP I2C scan begin: 0x08..0x77");
        for (uint8_t address = 0x08; address <= 0x77; ++address) {
            if (i2c_master_probe(i2c_bus_, address, 10) == ESP_OK) {
                ESP_LOGI(TAG, "BRINGUP I2C scan found: 0x%02X", address);
                ++found;
            }
        }
        ESP_LOGI(TAG, "BRINGUP I2C scan complete: found=%u", found);
    }
#endif

#if CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS
    void StartBringupDiagnostics() {
        const BaseType_t created = xTaskCreate(
            [](void* context) {
                auto* self = static_cast<HiYaKaBoard*>(context);
                vTaskDelay(pdMS_TO_TICKS(4000));
                ESP_LOGI(TAG, "BRINGUP BEGIN: bounded unified peripheral diagnostics");

#if !CONFIG_HI_YAKA_FIRST_ARTICLE
                if (self->backlight_ != nullptr) {
                    uint8_t output = 0;
                    uint8_t configuration = 0;
                    esp_err_t result = self->pca9557_->SetOutputBit(
                        YAKA_PCA9557_LCD_BL_BIT, false);
                    ESP_LOGI(TAG, "BRINGUP backlight OFF: write=%s", esp_err_to_name(result));
                    vTaskDelay(pdMS_TO_TICKS(500));
                    result = self->pca9557_->SetOutputBit(
                        YAKA_PCA9557_LCD_BL_BIT, true);
                    const esp_err_t readback =
                        self->pca9557_->ReadBack(&output, &configuration);
                    ESP_LOGI(TAG,
                             "BRINGUP backlight ON: write=%s read=%s output=0x%02X config=0x%02X BL=%u",
                             esp_err_to_name(result), esp_err_to_name(readback), output,
                             configuration,
                             static_cast<unsigned>((output >> YAKA_PCA9557_LCD_BL_BIT) & 1U));
                }
#endif

                ESP_LOGI(TAG, "BRINGUP PN532 delayed address probe: %s",
                         esp_err_to_name(i2c_master_probe(self->i2c_bus_,
                                                           YAKA_PN532_I2C_ADDRESS, 100)));

                if (self->adc_ != nullptr) {
                    int keys_mv = 0;
                    int battery_divider_mv = 0;
                    const esp_err_t keys_result =
                        self->adc_->ReadMillivolts(YAKA_DPAD_ADC_CHANNEL, &keys_mv);
                    const esp_err_t battery_result =
                        self->adc_->ReadMillivolts(YAKA_BATTERY_ADC_CHANNEL,
                                                  &battery_divider_mv);
                    ESP_LOGI(TAG,
                             "BRINGUP ADC idle: keys=%d mV (%s), battery-divider=%d mV (%s)",
                             keys_mv, esp_err_to_name(keys_result), battery_divider_mv,
                             esp_err_to_name(battery_result));
                }

                if (self->feedback_ != nullptr) {
                    self->feedback_->RunBringupSelfTest();
                }

                ESP_LOGI(TAG,
                         "BRINGUP microphone: press ACT_B to start/stop WAV; steady red RGB and LED array mean MICBIAS is active");

                if (self->qmi8658a_ != nullptr) {
                    HiYaKaImuSample sample{};
                    const esp_err_t result = self->qmi8658a_->ReadSample(&sample, 200);
                    ESP_LOGI(TAG,
                             "BRINGUP IMU: result=%s accel_g=[%.3f %.3f %.3f] gyro_dps=[%.2f %.2f %.2f] temp=%.2fC",
                             esp_err_to_name(result), sample.acceleration_g[0],
                             sample.acceleration_g[1], sample.acceleration_g[2],
                             sample.angular_rate_dps[0], sample.angular_rate_dps[1],
                             sample.angular_rate_dps[2], sample.temperature_c);
                }

#if !CONFIG_HI_YAKA_FIRST_ARTICLE
                if (self->pn532_ != nullptr) {
                    HiYaKaNfcTag tag{};
                    const HiYaKaNfcPollResult result =
                        self->pn532_->PollIso14443A(&tag, 1000);
                    if (result == HiYaKaNfcPollResult::kFound) {
                        ESP_LOGI(TAG,
                                 "BRINGUP NFC: result=found targets=%u uid_length=%u fingerprint=%08" PRIx32 " ATQA=%04X SAK=%02X",
                                 tag.target_count, tag.uid_length, NfcUidFingerprint(tag),
                                 tag.atqa, tag.sak);
                    } else {
                        ESP_LOGI(TAG, "BRINGUP NFC: result=%s",
                                 NfcPollResultName(result));
                    }
                    self->pn532_->SetRfOff();
                }
#endif

                ESP_LOGI(TAG,
                         "BRINGUP READY: PWR_A pulses motor; ACT_B toggles microphone WAV and red lights");
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                ESP_LOGI(TAG,
                         "BRINGUP ACT_A scans NFC; PWR_B samples IMU; hold ACT_A for speaker after "
                         "power checks");
                self->SetImuMonitoring(true);
                self->StartImuConsole();
#endif
                vTaskDelete(nullptr);
            },
            "hi_yaka_diag", 6144, this, 4, nullptr);
        if (created != pdPASS) {
            ESP_LOGE(TAG, "failed to start bounded bring-up diagnostics");
        }
    }
#endif

public:
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
    void OnApplicationReady() override {
        if (!display_ || launcher_active_)
            return;
        {
            DisplayLockGuard lock(display_.get());
            if (!lock)
                return;
            launcher_.Initialize(*display_);
        }
        if (xTaskCreate([](void* context) { static_cast<HiYaKaBoard*>(context)->RunLauncherIo(); },
                        "yaka_launcher_io", 4096, this, 2, &launcher_io_task_) != pdPASS) {
            ESP_LOGE(TAG, "failed to start launcher I/O task");
        }
        esp_timer_create_args_t args{};
        args.callback = [](void* context) {
            auto* self = static_cast<HiYaKaBoard*>(context);
            if (self->launcher_tick_queued_.exchange(true))
                return;
            Application::GetInstance().Schedule([self]() {
                self->launcher_tick_queued_ = false;
                self->RefreshLauncher();
            });
        };
        args.arg = this;
        args.name = "yaka_launcher";
        launcher_active_ = true;
        if (esp_timer_create(&args, &launcher_timer_) == ESP_OK &&
            esp_timer_start_periodic(launcher_timer_, 250000) != ESP_OK) {
            esp_timer_delete(launcher_timer_);
            launcher_timer_ = nullptr;
        }
    }
#endif
    HiYaKaBoard() {
        ForcePaDisabled();
        LogPlatformBaseline();
        InitializeI2c();
        InitializePca9557SafeState();
#if !CONFIG_HI_YAKA_AUDIO_AB_DIAGNOSTICS
        ProbeExpectedI2cDevices();
#else
        ESP_LOGI(TAG, "audio A/B: startup address scans skipped");
#endif
#if CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS && !CONFIG_HI_YAKA_AUDIO_AB_DIAGNOSTICS && \
    !CONFIG_HI_YAKA_FIRST_ARTICLE
        ScanI2cBusForDiagnostics();
#endif
#if CONFIG_HI_YAKA_ENABLE_DISPLAY
        InitializeDisplay();
#endif
#if CONFIG_HI_YAKA_ENABLE_INPUT || CONFIG_HI_YAKA_ENABLE_BATTERY
        InitializeAdc();
#endif
#if CONFIG_HI_YAKA_ENABLE_INPUT
        InitializeInput();
#endif
#if CONFIG_HI_YAKA_ENABLE_FEEDBACK
        InitializeFeedback();
#endif
#if CONFIG_HI_YAKA_ENABLE_AUDIO
        InitializeAudio();
#endif
#if CONFIG_HI_YAKA_ENABLE_STORAGE
        InitializeStorage();
#endif
#if CONFIG_HI_YAKA_ENABLE_AUXILIARY_SENSORS
        InitializeAuxiliarySensors();
#endif
#if CONFIG_HI_YAKA_BRINGUP_DIAGNOSTICS
        StartBringupDiagnostics();
#endif
        ESP_LOGW(TAG,
                 "pre-board candidate: enabled modules are L0 only until physical-board verification");
    }

    Display* GetDisplay() override {
        return display_ != nullptr ? display_.get() : Board::GetDisplay();
    }

    Backlight* GetBacklight() override { return backlight_.get(); }

    Led* GetLed() override {
        return feedback_ != nullptr ? feedback_.get() : Board::GetLed();
    }

    bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
#if CONFIG_HI_YAKA_ENABLE_BATTERY
        if (adc_ == nullptr) {
            return false;
        }
        int divider_mv = 0;
        if (adc_->ReadMillivolts(YAKA_BATTERY_ADC_CHANNEL, &divider_mv) != ESP_OK) {
            return false;
        }
        // Divider is 1 Mohm upper / 2 Mohm lower: ADC sees two thirds of BAT.
        const int battery_mv = divider_mv * 3 / 2;
        constexpr int kEmptyMillivolts = 3300;
        constexpr int kFullMillivolts = 4200;
        level = std::clamp((battery_mv - kEmptyMillivolts) * 100 /
                               (kFullMillivolts - kEmptyMillivolts),
                           0, 100);
        // No charging-state signal is connected to the MCU. Never infer a
        // charging/full state from voltage alone.
        charging = false;
        discharging = true;
        return true;
#else
        return Board::GetBatteryLevel(level, charging, discharging);
#endif
    }

    AudioCodec* GetAudioCodec() override {
#if CONFIG_HI_YAKA_ENABLE_AUDIO
        if (audio_codec_ != nullptr) {
            return audio_codec_.get();
        }
#endif
        static DummyAudioCodec codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE);
        return &codec;
    }

    bool CapabilityReady(hi_yaka::CapabilityId capability) const {
        switch (capability) {
            case hi_yaka::CapabilityId::kDisplay:
                return display_ != nullptr;
            case hi_yaka::CapabilityId::kInput:
                return input_ != nullptr;
            case hi_yaka::CapabilityId::kAudioCapture:
            case hi_yaka::CapabilityId::kAudioPlayback:
                return audio_codec_ != nullptr;
            case hi_yaka::CapabilityId::kStorage:
                return recording_port_ != nullptr;
            case hi_yaka::CapabilityId::kNetwork:
                return true;
            case hi_yaka::CapabilityId::kNfc:
                return pn532_ != nullptr && pn532_->ready();
            case hi_yaka::CapabilityId::kImu:
                return qmi8658a_ != nullptr && qmi8658a_->ready();
            case hi_yaka::CapabilityId::kFeedback:
                return feedback_ != nullptr;
            case hi_yaka::CapabilityId::kPower:
                return true;
            case hi_yaka::CapabilityId::kUpdate:
            case hi_yaka::CapabilityId::kCount:
                return false;
        }
        return false;
    }

    void SetInputEnabled(bool enabled) {
        if (input_ != nullptr) {
            input_->SetEnabled(enabled);
        }
    }

#if CONFIG_HI_YAKA_ENABLE_AUXILIARY_SENSORS
    static std::pair<std::string, std::string> NfcTagResult(HiYaKaPn532& device,
                                                            const HiYaKaNfcTag& tag, NfcMode mode,
                                                            std::optional<HiYaKaNfcTag>* factory_tag) {
        HiYaKaNdefDetails details{};
        const bool writing = mode != NfcMode::Read;
        const auto status = mode == NfcMode::Initialize ? device.InitializeClassicNdefText(tag, kNfcSample)
                            : writing                 ? device.WriteNdefText(tag, kNfcSample)
                                                      : device.ReadNdef(tag, &details);
        const auto type =
            details.card_type.empty() ? HiYaKaPn532::DescribeTag(tag) : details.card_type;
        char fields[44];
        std::snprintf(fields, sizeof(fields), "ATQA %04X  SAK %02X  UID %u B", tag.atqa, tag.sak,
                      tag.uid_length);
        ESP_LOGI(TAG, "NFC NDEF %s: type=%s status=%u records=%u",
                 mode == NfcMode::Initialize ? "initialize" : (writing ? "write" : "read"), type.c_str(),
                 static_cast<unsigned>(status), details.record_count);
        const auto identify = [&type, &fields](std::string reason) {
            return std::pair{type, std::move(reason) + "\n" + fields};
        };
        switch (status) {
            case HiYaKaNdefStatus::kOk:
                if (writing)
                    return {type, std::string("写入并读回成功\n") + kNfcSample};
                if (details.content_type.empty())
                    return {type, details.content};
                if (details.record_count > 1)
                    return {type + "  " + std::to_string(details.record_count) + " 条",
                            details.content};
                return {type, details.content_type + "\n" + details.content};
            case HiYaKaNdefStatus::kEmpty:
                return identify("标签没有 NDEF 内容");
            case HiYaKaNdefStatus::kUnformatted:
                if (mode == NfcMode::Write && device.IsFactoryBlankClassic(tag)) {
                    *factory_tag = tag;
                    ESP_LOGI(TAG, "NFC Classic factory blank confirmed; waiting for confirmation");
                }
                return identify("未格式化为公开 NDEF");
            case HiYaKaNdefStatus::kUnsupported:
                return identify(writing ? "此类标签暂不支持写入" : "此类标签暂不支持读取内容");
            case HiYaKaNdefStatus::kReadOnly:
                return identify("标签只读或写入受保护");
            case HiYaKaNdefStatus::kOccupied:
                return identify(mode == NfcMode::Initialize ? "未确认空白，未写入" : "标签已有内容，未写入");
            case HiYaKaNdefStatus::kTooLarge:
                return identify("内容超出容量");
            case HiYaKaNdefStatus::kIoError:
                return identify(writing ? "写入或读回失败" : "读取失败");
            case HiYaKaNdefStatus::kInitializationIncomplete:
                return {type, "写入中断\n标签可能部分初始化"};
        }
        return {"NFC 操作失败", ""};
    }
#endif

    bool BeginNfcScan(NfcMode mode = NfcMode::Scan,
                      std::optional<HiYaKaNfcTag> initialize_expected = {}) {
#if CONFIG_HI_YAKA_ENABLE_AUXILIARY_SENSORS
        if (pn532_ == nullptr || !pn532_->ready()) {
            return false;
        }
        bool expected = false;
        if (!nfc_scan_running_.compare_exchange_strong(expected, true)) {
            return false;
        }
        nfc_scan_cancelled_.store(false);
        nfc_write_phase_.store(NfcWritePhase::Waiting);
        nfc_mode_ = mode;
        nfc_initialize_expected_ = std::move(initialize_expected);
        const BaseType_t created = xTaskCreate(
            [](void* context) {
                auto* self = static_cast<HiYaKaBoard*>(context);
                const auto operation = self->nfc_mode_;
                const auto initialize_expected = self->nfc_initialize_expected_;
                auto& device = *self->pn532_;
                std::pair<std::string, std::string> display;
                std::optional<HiYaKaNfcTag> factory_tag;
                bool found = false;
                HiYaKaNfcTag tag{};
                HiYaKaNfcPollResult result = HiYaKaNfcPollResult::kNoTarget;
                const int64_t deadline_us = esp_timer_get_time() + 10LL * 1000 * 1000;
                if (operation == NfcMode::Emulate) {
                    const auto result =
                        device.EmulateNdefText(kNfcSample, self->nfc_scan_cancelled_);
                    switch (result) {
                        case HiYaKaNfcEmulationResult::kRead:
                            display.first = "读取设备已收到内容";
                            break;
                        case HiYaKaNfcEmulationResult::kTimeout:
                            display.first = "模拟超时";
                            break;
                        case HiYaKaNfcEmulationResult::kCancelled:
                            break;
                        case HiYaKaNfcEmulationResult::kIoError:
                            display.first = "标签模拟失败";
                            break;
                    }
                }
                while (operation != NfcMode::Emulate && !self->nfc_scan_cancelled_.load() &&
                       esp_timer_get_time() < deadline_us) {
                    result = device.PollIso14443A(&tag, 250);
                    if (result == HiYaKaNfcPollResult::kFound) {
                        found = true;
                        break;
                    }
                    if (result == HiYaKaNfcPollResult::kTransportError ||
                        result == HiYaKaNfcPollResult::kProtocolError ||
                        result == HiYaKaNfcPollResult::kNoMemory) {
                        break;
                    }
                    vTaskDelay(pdMS_TO_TICKS(50));
                }
                if (operation == NfcMode::Read || operation == NfcMode::Write ||
                    operation == NfcMode::Initialize) {
                    auto expected = NfcWritePhase::Waiting;
                    const bool same_tag =
                        operation != NfcMode::Initialize ||
                        (initialize_expected && tag.target_count == 1 &&
                         tag.uid_length == initialize_expected->uid_length &&
                         tag.uid == initialize_expected->uid && tag.sak == initialize_expected->sak &&
                         tag.atqa == initialize_expected->atqa);
                    const bool begin_io = found && !self->nfc_scan_cancelled_.load() &&
                                          same_tag && (operation == NfcMode::Read ||
                                           self->nfc_write_phase_.compare_exchange_strong(
                                               expected, NfcWritePhase::Writing));
                    if (begin_io)
                        display = NfcTagResult(device, tag, operation, &factory_tag);
                    else if (found && !same_tag) {
                        ESP_LOGI(TAG, "NFC initialization skipped: selected tag changed");
                        display.first = "标签已变化，未写入";
                    }
                    else
                        display.first =
                            result == HiYaKaNfcPollResult::kNoTarget ? "未检测到标签" : "寻卡失败";
                }
                if (operation != NfcMode::Emulate) {
                    const esp_err_t rf_off = device.SetRfOff();
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                    ESP_LOGI(TAG, "BRINGUP NFC RF off: %s", esp_err_to_name(rf_off));
#else
                    if (rf_off != ESP_OK)
                        ESP_LOGW(TAG, "NFC RF off failed: %s", esp_err_to_name(rf_off));
#endif
                }
                const bool cancelled = self->nfc_scan_cancelled_.load();
                if (found) {
                    ESP_LOGI(TAG,
                             "NFC tag: targets=%u uid_length=%u fingerprint=%08" PRIx32 " ATQA=%04X SAK=%02X",
                             tag.target_count, tag.uid_length, NfcUidFingerprint(tag),
                             tag.atqa, tag.sak);
                } else if (operation != NfcMode::Emulate) {
                    ESP_LOGI(TAG, "NFC scan ended: result=%s cancelled=%d",
                             NfcPollResultName(result), cancelled);
                }
                Application::GetInstance().Schedule(
                    [self, operation, found, display = std::move(display), factory_tag]() mutable {
                        const bool cancelled = self->nfc_scan_cancelled_.load();
                        self->nfc_scan_running_.store(false);
                        if (cancelled)
                            return;
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
                        if (operation != NfcMode::Scan) {
                            self->launcher_nfc_factory_tag_ = factory_tag;
                            self->SetLauncherNfcResult(std::move(display.first), display.second);
                        }
#endif
                        if (operation == NfcMode::Scan)
                            hi_yaka::RuntimeAdapter::Get().OnNfcScanCompleted(found);
                    });
                vTaskDelete(nullptr);
            },
            "hi_yaka_nfc", 6144, this, 4, nullptr);
        if (created != pdPASS) {
            nfc_scan_running_.store(false);
            return false;
        }
        return true;
#else
        return false;
#endif
    }

    bool CancelNfcScan() {
        if (nfc_scan_running_ && (nfc_mode_ == NfcMode::Write || nfc_mode_ == NfcMode::Initialize)) {
            auto expected = NfcWritePhase::Waiting;
            if (!nfc_write_phase_.compare_exchange_strong(expected, NfcWritePhase::Cancelled) &&
                expected == NfcWritePhase::Writing)
                return false;
        }
        nfc_scan_cancelled_.store(true);
        return true;
    }

    bool SetImuMonitoring(bool enabled) {
#if CONFIG_HI_YAKA_ENABLE_AUXILIARY_SENSORS
        imu_monitoring_.store(enabled);
        if (!enabled || qmi8658a_ == nullptr || !qmi8658a_->ready()) {
            return false;
        }
        bool expected = false;
        if (!imu_task_running_.compare_exchange_strong(expected, true)) {
            return false;
        }
        const BaseType_t created = xTaskCreate(
            [](void* context) {
                auto* self = static_cast<HiYaKaBoard*>(context);
                unsigned sample_index = 0;
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                const int64_t deadline = esp_timer_get_time() + kImuSampleWindowUs;
                unsigned failures = 0;
                const uint32_t pca_at_start = self->PcaTransactionSequence();
                ESP_LOGI(TAG, "BRINGUP IMU monitoring start: duration_ms=5000 poll_ticks=%u",
                         static_cast<unsigned>(pdMS_TO_TICKS(2)));
                while (self->imu_monitoring_.load() && esp_timer_get_time() < deadline) {
#else
                while (self->imu_monitoring_.load()) {
#endif
                    HiYaKaImuSample sample{};
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                    HiYaKaImuReadTrace trace{};
                    const uint32_t pca_before = self->PcaTransactionSequence();
                    const int64_t started = esp_timer_get_time();
                    const esp_err_t result = self->qmi8658a_->ReadSample(&sample, 100, &trace);
                    if (result != ESP_OK) {
                        ++failures;
                        ESP_LOGW(TAG,
                                 "IMU monitor read failed: %s stage=%s status=0x%02X reads=%u "
                                 "elapsed_us=%lld pca_seq=%" PRIu32 "->%" PRIu32,
                                 esp_err_to_name(result), trace.stage, trace.status,
                                 trace.status_reads,
                                 static_cast<long long>(esp_timer_get_time() - started), pca_before,
                                 self->PcaTransactionSequence());
                    }
#else
                    const esp_err_t result = self->qmi8658a_->ReadSample(&sample, 100);
                    if (result != ESP_OK) {
                        ESP_LOGW(TAG, "IMU monitor read failed: %s", esp_err_to_name(result));
                    }
#endif
                    if (result == ESP_OK && (sample_index++ % 10) == 0) {
                        ESP_LOGI(TAG,
                                 "IMU monitor: accel_g=[%.3f %.3f %.3f] gyro_dps=[%.2f %.2f %.2f]",
                                 sample.acceleration_g[0], sample.acceleration_g[1],
                                 sample.acceleration_g[2], sample.angular_rate_dps[0],
                                 sample.angular_rate_dps[1], sample.angular_rate_dps[2]);
                    }
                    vTaskDelay(pdMS_TO_TICKS(100));
                }
#if CONFIG_HI_YAKA_FIRST_ARTICLE
                self->imu_monitoring_.store(false);
                ESP_LOGI(TAG,
                         "BRINGUP IMU monitoring complete: samples=%u failures=%u pca_seq=%" PRIu32
                         "->%" PRIu32,
                         sample_index, failures, pca_at_start, self->PcaTransactionSequence());
#endif
                self->imu_task_running_.store(false);
                vTaskDelete(nullptr);
            },
            "hi_yaka_imu", 4096, this, 3, nullptr);
        if (created != pdPASS) {
            imu_task_running_.store(false);
            imu_monitoring_.store(false);
        }
        return created == pdPASS;
#else
        (void)enabled;
        return false;
#endif
    }

    hi_yaka::RecordingStoragePortAdapter* RecordingPort() {
        return recording_port_.get();
    }

    hi_yaka::FeedbackPort* FeedbackPort() { return feedback_.get(); }

    bool OtaFirstBootSelfTest() const {
        const bool heap_available =
            heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) >= 16384;
        ESP_LOGI(TAG, "OTA first-boot self-test: i2c=%d pca_safe=%d heap=%d",
                 i2c_bus_ != nullptr, pca_safe_state_verified_, heap_available);
        return i2c_bus_ != nullptr && pca_safe_state_verified_ && heap_available;
    }
};

DECLARE_BOARD(HiYaKaBoard);

bool hi_yaka_ota_first_boot_self_test() {
    return static_cast<HiYaKaBoard&>(Board::GetInstance()).OtaFirstBootSelfTest();
}

namespace hi_yaka {

bool BoardCapabilityReady(CapabilityId capability) {
    return static_cast<HiYaKaBoard&>(Board::GetInstance()).CapabilityReady(capability);
}

void SetBoardInputEnabled(bool enabled) {
    static_cast<HiYaKaBoard&>(Board::GetInstance()).SetInputEnabled(enabled);
}

bool BoardBeginNfcScan() {
    return static_cast<HiYaKaBoard&>(Board::GetInstance()).BeginNfcScan();
}

void BoardCancelNfcScan() {
    static_cast<HiYaKaBoard&>(Board::GetInstance()).CancelNfcScan();
}

void SetBoardImuMonitoring(bool enabled) {
    static_cast<HiYaKaBoard&>(Board::GetInstance()).SetImuMonitoring(enabled);
}

RecordingStoragePortAdapter* BoardRecordingPort() {
    return static_cast<HiYaKaBoard&>(Board::GetInstance()).RecordingPort();
}

FeedbackPort* BoardFeedbackPort() {
    return static_cast<HiYaKaBoard&>(Board::GetInstance()).FeedbackPort();
}

}  // namespace hi_yaka
