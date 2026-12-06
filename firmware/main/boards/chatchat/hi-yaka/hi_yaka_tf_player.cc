#include "hi_yaka_tf_player.h"

#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
#include "application.h"
#include "audio/demuxer/ogg_demuxer.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>

namespace {
extern const uint8_t kDemoStart[] asm("_binary_hi_yaka_demo_ogg_start");
extern const uint8_t kDemoEnd[] asm("_binary_hi_yaka_demo_ogg_end");

constexpr uint32_t kRecordingRate = 16000;

uint16_t ReadLe16(const uint8_t* data) {
    return static_cast<uint16_t>(data[0]) | static_cast<uint16_t>(data[1]) << 8;
}

uint32_t ReadLe32(const uint8_t* data) {
    return static_cast<uint32_t>(ReadLe16(data)) | static_cast<uint32_t>(ReadLe16(data + 2)) << 16;
}

struct WavInfo {
    uint16_t channels = 0;
    uint32_t pcm_bytes = 0;
    long pcm_offset = 0;
};

bool ReadWavInfo(FILE* file, WavInfo& info) {
    if (std::fseek(file, 0, SEEK_END) != 0) {
        return false;
    }
    const long file_size = std::ftell(file);
    std::array<uint8_t, 12> riff{};
    if (file_size < static_cast<long>(riff.size()) || std::fseek(file, 0, SEEK_SET) != 0 ||
        std::fread(riff.data(), 1, riff.size(), file) != riff.size() ||
        std::memcmp(riff.data(), "RIFF", 4) != 0 || std::memcmp(riff.data() + 8, "WAVE", 4) != 0 ||
        uint64_t{ReadLe32(riff.data() + 4)} + 8 != static_cast<uint64_t>(file_size)) {
        return false;
    }

    // The recorder writes two chunks. Bound scanning of arbitrary TF files.
    constexpr unsigned kMaxChunks = 64;
    long offset = riff.size();
    for (unsigned count = 0; offset < file_size && count < kMaxChunks; ++count) {
        std::array<uint8_t, 8> header{};
        if (file_size - offset < static_cast<long>(header.size()) ||
            std::fseek(file, offset, SEEK_SET) != 0 ||
            std::fread(header.data(), 1, header.size(), file) != header.size()) {
            return false;
        }
        offset += header.size();
        const uint32_t length = ReadLe32(header.data() + 4);
        const uint64_t padded = uint64_t{length} + (length & 1U);
        if (padded > static_cast<uint64_t>(file_size - offset)) {
            return false;
        }
        if (std::memcmp(header.data(), "fmt ", 4) == 0) {
            std::array<uint8_t, 16> format{};
            if (info.channels != 0 || length < format.size() ||
                std::fread(format.data(), 1, format.size(), file) != format.size()) {
                return false;
            }
            const auto channels = ReadLe16(format.data() + 2);
            const auto frame_bytes = channels * sizeof(int16_t);
            if (ReadLe16(format.data()) != 1 || (channels != 1 && channels != 2) ||
                ReadLe32(format.data() + 4) != kRecordingRate ||
                ReadLe32(format.data() + 8) != kRecordingRate * frame_bytes ||
                ReadLe16(format.data() + 12) != frame_bytes || ReadLe16(format.data() + 14) != 16) {
                return false;
            }
            info.channels = channels;
        } else if (std::memcmp(header.data(), "data", 4) == 0) {
            if (info.pcm_offset != 0 || length == 0) {
                return false;
            }
            info.pcm_offset = offset;
            info.pcm_bytes = length;
        }
        offset += static_cast<long>(padded);
    }
    return offset == file_size && info.channels != 0 && info.pcm_bytes != 0 &&
           info.pcm_bytes % (info.channels * sizeof(int16_t)) == 0 &&
           std::fseek(file, info.pcm_offset, SEEK_SET) == 0;
}

uint32_t RecordingFramesToMs(uint32_t frames) {
    constexpr uint32_t kFramesPerMs = kRecordingRate / 1000;
    return (frames + kFramesPerMs - 1) / kFramesPerMs;
}
}  // namespace

bool HiYaKaTfPlayer::Start(const std::string& path) {
    return !path.empty() && StartSource(Source::Ogg, path);
}

bool HiYaKaTfPlayer::StartDemo() { return StartSource(Source::Demo, {}); }

bool HiYaKaTfPlayer::StartRecording(const std::string& path) {
    return !path.empty() && StartSource(Source::Recording, path);
}

bool HiYaKaTfPlayer::StartSource(Source source, const std::string& path) {
    if (active_.exchange(true)) {
        return false;
    }
    path_ = path;
    source_ = source;
    stop_ = false;
    elapsed_ms_ = 0;
    duration_ms_ = 0;
    auto& audio = Application::GetInstance().GetAudioService();
    playback_id_ = audio.OpenLocalPlayback();
    if (playback_id_ == 0) {
        active_ = false;
        state_ = State::Failed;
        return false;
    }

    state_ = State::Playing;
    restore_wake_ = audio.IsWakeWordRunning();
    audio.EnableWakeWordDetection(false);
    if (xTaskCreate(
            [](void* context) {
                static_cast<HiYaKaTfPlayer*>(context)->Play();
                vTaskDelete(nullptr);
            },
            "yaka_tf_music", 6144, this, 3, nullptr) == pdPASS) {
        return true;
    }
    audio.CloseLocalPlayback(playback_id_);
    active_ = false;
    state_ = State::Failed;
    if (restore_wake_) {
        audio.EnableWakeWordDetection(true);
    }
    return false;
}

void HiYaKaTfPlayer::TogglePause() {
    const auto current = state_.load();
    if (current == State::Playing || current == State::Paused) {
        const bool pause = current == State::Playing;
        Application::GetInstance().GetAudioService().SetLocalPlaybackPaused(playback_id_, pause);
        state_ = pause ? State::Paused : State::Playing;
    }
}

void HiYaKaTfPlayer::Stop() {
    if (active_) {
        stop_ = true;
        Application::GetInstance().GetAudioService().CloseLocalPlayback(playback_id_);
    }
    state_ = State::Idle;
    elapsed_ms_ = 0;
    duration_ms_ = 0;
}

int HiYaKaTfPlayer::progress() const {
    const uint32_t duration = duration_ms_;
    return duration == 0
               ? 0
               : static_cast<int>(uint64_t{std::min(elapsed_ms(), duration)} * 100 / duration);
}

void HiYaKaTfPlayer::Play() {
    auto& app = Application::GetInstance();
    auto& audio = app.GetAudioService();
    const auto result = StreamTrack();
    audio.CloseLocalPlayback(playback_id_);
    app.Schedule([this, result]() {
        auto& app = Application::GetInstance();
        const auto state = app.GetDeviceState();
        if (restore_wake_ && (state == kDeviceStateIdle || state == kDeviceStateActivating ||
                              state == kDeviceStateWifiConfiguring)) {
            app.GetAudioService().EnableWakeWordDetection(true);
        }
        if (stop_) {
            state_ = State::Idle;
            elapsed_ms_ = 0;
            duration_ms_ = 0;
        } else {
            state_ = result;
        }
        active_ = false;
    });
}

HiYaKaTfPlayer::State HiYaKaTfPlayer::StreamTrack() {
    auto& audio = Application::GetInstance().GetAudioService();
    const bool demo = source_ == Source::Demo;
    std::unique_ptr<FILE, decltype(&std::fclose)> file(
        demo ? nullptr : std::fopen(path_.c_str(), "rb"), &std::fclose);
    if (!demo && !file) {
        return State::Failed;
    }

    if (source_ == Source::Recording) {
        if (!QueueRecording(file.get())) {
            return State::Failed;
        }
        file.reset();
        return WaitForPlaybackEnd();
    }

    auto demux = std::make_unique<OggDemuxer>();
    uint32_t queued_ms = 0;
    bool valid = true;
    demux->OnPacket([&](const uint8_t* bytes, int rate, int duration, size_t size) {
        if (!valid || stop_ || duration <= 0 ||
            queued_ms > std::numeric_limits<uint32_t>::max() - static_cast<uint32_t>(duration)) {
            valid = false;
            return;
        }
        auto packet = std::make_unique<AudioStreamPacket>();
        packet->sample_rate = rate;
        packet->frame_duration = duration;
        packet->media_position_ms = queued_ms + static_cast<uint32_t>(duration);
        packet->payload.assign(bytes, bytes + size);
        using Push = AudioService::LocalPlaybackPush;
        while (UpdatePlaybackPosition()) {
            const auto result = audio.PushLocalPlaybackPacket(playback_id_, packet);
            if (result == Push::Queued) {
                queued_ms += static_cast<uint32_t>(duration);
                return;
            }
            if (result == Push::Closed) {
                break;
            }
            vTaskDelay(1);
        }
        valid = false;
    });
    std::array<uint8_t, 1024> buffer{};
    const auto* demo_cursor = kDemoStart;
    while (valid && !demux->HasError() && UpdatePlaybackPosition()) {
        if (state_ == State::Paused) {
            vTaskDelay(1);
            continue;
        }
        const auto* data = demo ? demo_cursor : buffer.data();
        const size_t read =
            demo ? std::min(buffer.size(), static_cast<size_t>(kDemoEnd - demo_cursor))
                 : std::fread(buffer.data(), 1, buffer.size(), file.get());
        if (read == 0) {
            break;
        }
        if (demo) {
            demo_cursor += read;
        }
        demux->Process(data, read);
    }
    const bool at_end =
        demo ? demo_cursor == kDemoEnd : std::feof(file.get()) && !std::ferror(file.get());
    if (!valid || !at_end || !demux->Finish()) {
        return State::Failed;
    }
    duration_ms_ = queued_ms;
    // Release the TF file before waiting for the final PCM block or a paused player.
    file.reset();
    return WaitForPlaybackEnd();
}

bool HiYaKaTfPlayer::QueueRecording(FILE* file) {
    WavInfo info;
    if (!ReadWavInfo(file, info)) {
        return false;
    }
    const auto frame_bytes = info.channels * sizeof(int16_t);
    const uint32_t total_frames = info.pcm_bytes / frame_bytes;
    duration_ms_ = RecordingFramesToMs(total_frames);

    constexpr uint32_t kBlockFrames = kRecordingRate / 50;
    std::array<uint8_t, kBlockFrames * 2 * sizeof(int16_t)> bytes{};
    auto& audio = Application::GetInstance().GetAudioService();
    uint32_t queued_frames = 0;
    while (queued_frames < total_frames && UpdatePlaybackPosition()) {
        if (state_ == State::Paused) {
            vTaskDelay(1);
            continue;
        }
        const auto frames = std::min(kBlockFrames, total_frames - queued_frames);
        if (std::fread(bytes.data(), frame_bytes, frames, file) != frames) {
            return false;
        }

        std::vector<int16_t> pcm(frames);
        for (uint32_t frame = 0; frame < frames; ++frame) {
            const auto* sample = bytes.data() + frame * frame_bytes;
            const int32_t left = static_cast<int16_t>(ReadLe16(sample));
            pcm[frame] =
                info.channels == 1
                    ? left
                    : (left + static_cast<int16_t>(ReadLe16(sample + sizeof(int16_t)))) / 2;
        }

        using Push = AudioService::LocalPlaybackPush;
        const auto position_ms = RecordingFramesToMs(queued_frames + frames);
        while (UpdatePlaybackPosition()) {
            const auto result =
                audio.PushLocalPlaybackPcm(playback_id_, kRecordingRate, position_ms, pcm);
            if (result == Push::Queued) {
                queued_frames += frames;
                break;
            }
            if (result == Push::Closed) {
                return false;
            }
            vTaskDelay(1);
        }
    }
    return queued_frames == total_frames;
}

bool HiYaKaTfPlayer::UpdatePlaybackPosition() {
    auto& audio = Application::GetInstance().GetAudioService();
    uint32_t position;
    if (stop_ || !audio.GetLocalPlaybackPosition(playback_id_, position)) {
        return false;
    }
    elapsed_ms_ = position;
    return true;
}

HiYaKaTfPlayer::State HiYaKaTfPlayer::WaitForPlaybackEnd() {
    while (UpdatePlaybackPosition()) {
        if (elapsed_ms() == duration_ms()) {
            return State::Finished;
        }
        vTaskDelay(1);
    }
    return State::Failed;
}
#endif
