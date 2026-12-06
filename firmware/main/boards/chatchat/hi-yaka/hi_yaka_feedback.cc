#include "hi_yaka_feedback.h"

#include "application.h"
#include "config.h"

#include <algorithm>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace {
constexpr char kTag[] = "HiYaKaFeedback";
constexpr uint8_t kMaximumChannel = 8;
constexpr uint32_t kMaximumMotorPulseMs = 120;
constexpr uint32_t kWarningIndicatorPulseUs = 250 * 1000;
}  // namespace

HiYaKaFeedback::HiYaKaFeedback(HiYaKaPca9557& expander) : expander_(expander) {}

HiYaKaFeedback::~HiYaKaFeedback() {
    if (indicator_restore_timer_ != nullptr) {
        esp_timer_stop(indicator_restore_timer_);
        esp_timer_delete(indicator_restore_timer_);
    }
    if (motor_timer_ != nullptr) {
        esp_timer_stop(motor_timer_);
        esp_timer_delete(motor_timer_);
    }
    if (status_rgb_ != nullptr) {
        led_strip_del(status_rgb_);
    }
    if (led_array_ != nullptr) {
        led_strip_del(led_array_);
    }
}

esp_err_t HiYaKaFeedback::Initialize() {
    led_strip_rmt_config_t rmt_config = {};
    rmt_config.resolution_hz = 10 * 1000 * 1000;

    led_strip_config_t strip_config = {};
    strip_config.strip_gpio_num = YAKA_STATUS_RGB_GPIO;
    strip_config.max_leds = 1;
    strip_config.led_model = LED_MODEL_WS2812;
    strip_config.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
    esp_err_t result = led_strip_new_rmt_device(&strip_config, &rmt_config, &status_rgb_);
    if (result != ESP_OK) {
        return result;
    }

    strip_config.strip_gpio_num = YAKA_LED_ARRAY_GPIO;
    strip_config.max_leds = YAKA_LED_ARRAY_COUNT;
    result = led_strip_new_rmt_device(&strip_config, &rmt_config, &led_array_);
    if (result != ESP_OK) {
        return result;
    }
    led_strip_clear(status_rgb_);
    led_strip_clear(led_array_);
    expander_.SetOutputBit(YAKA_PCA9557_MOTOR_BIT, false);

    esp_timer_create_args_t timer_config = {};
    timer_config.callback = [](void* context) {
        auto* self = static_cast<HiYaKaFeedback*>(context);
        std::lock_guard lock(self->output_mutex_);
        // A previous expiry can already be dispatched when a new pulse replaces it.
        if (esp_timer_get_time() >= self->motor_off_at_us_)
            self->MotorOff();
    };
    timer_config.arg = this;
    timer_config.dispatch_method = ESP_TIMER_TASK;
    timer_config.name = "hi_yaka_motor";
    timer_config.skip_unhandled_events = true;
    result = esp_timer_create(&timer_config, &motor_timer_);
    if (result != ESP_OK) {
        return result;
    }

    esp_timer_create_args_t restore_timer_config = {};
    restore_timer_config.callback = [](void* context) {
        auto* self = static_cast<HiYaKaFeedback*>(context);
        Application::GetInstance().Schedule([self]() {
            std::lock_guard lock(self->output_mutex_);
            if (self->lab_recording_indicator_override_.load()) {
                self->SetColor(self->lab_recording_indicator_active_.load() ? 8 : 0, 0, 0);
            }
        });
    };
    restore_timer_config.arg = this;
    restore_timer_config.dispatch_method = ESP_TIMER_TASK;
    restore_timer_config.name = "hi_yaka_feedback_restore";
    restore_timer_config.skip_unhandled_events = true;
    result = esp_timer_create(&restore_timer_config, &indicator_restore_timer_);
    if (result == ESP_OK) {
        ESP_LOGI(kTag, "feedback safe-off verified; RGB channel limit=%u", kMaximumChannel);
    }
    return result;
}

void HiYaKaFeedback::SetColor(uint8_t red, uint8_t green, uint8_t blue) {
    red = std::min(red, kMaximumChannel);
    green = std::min(green, kMaximumChannel);
    blue = std::min(blue, kMaximumChannel);
    const Color color{red, green, blue};
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
    system_color_ = color;
    if (preview_ == Preview::Playing && PreviewChangesLights())
        return;
#endif
    SetLights(color, color);
}

esp_err_t HiYaKaFeedback::SetLights(const Color& status, const Color& array, int array_pixel) {
    if (status_rgb_ == nullptr || led_array_ == nullptr)
        return ESP_ERR_INVALID_STATE;
    esp_err_t result = led_strip_set_pixel(status_rgb_, 0, status[0], status[1], status[2]);
    for (int index = 0; result == ESP_OK && index < YAKA_LED_ARRAY_COUNT; ++index) {
        const Color pixel = array_pixel < 0 || index == array_pixel ? array : Color{};
        result = led_strip_set_pixel(led_array_, index, pixel[0], pixel[1], pixel[2]);
    }
    if (result == ESP_OK)
        result = led_strip_refresh(status_rgb_);
    if (result == ESP_OK)
        result = led_strip_refresh(led_array_);
    return result;
}

esp_err_t HiYaKaFeedback::MotorOff() {
    motor_off_at_us_ = 0;
    motor_off_result_ = expander_.SetOutputBit(YAKA_PCA9557_MOTOR_BIT, false);
    if (motor_off_result_ != ESP_OK)
        ESP_LOGE(kTag, "motor shutoff failed: %s", esp_err_to_name(motor_off_result_));
    return motor_off_result_;
}

esp_err_t HiYaKaFeedback::PulseMotor(uint32_t duration_ms) {
    if (motor_timer_ == nullptr)
        return ESP_ERR_INVALID_STATE;
    const uint32_t duration_us = std::min(duration_ms, kMaximumMotorPulseMs) * 1000U;
    const auto result = expander_.SetOutputBit(YAKA_PCA9557_MOTOR_BIT, true);
    if (result != ESP_OK)
        return result;
    esp_timer_stop(motor_timer_);
    motor_off_at_us_ = esp_timer_get_time() + duration_us;
    const auto timer_result = esp_timer_start_once(motor_timer_, duration_us);
    if (timer_result != ESP_OK)
        MotorOff();
    return timer_result;
}

void HiYaKaFeedback::RunBringupSelfTest() {
    ESP_LOGI(kTag, "bring-up self-test: RGB red -> green -> blue, then motor 80 ms");
    for (const auto& color : {Color{8, 0, 0}, Color{0, 8, 0}, Color{0, 0, 8}}) {
        {
            std::lock_guard lock(output_mutex_);
            SetColor(color[0], color[1], color[2]);
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    {
        std::lock_guard lock(output_mutex_);
        SetColor(0, 0, 0);
        PulseMotor(80);
    }
    vTaskDelay(pdMS_TO_TICKS(180));
    ESP_LOGI(kTag, "bring-up self-test complete; feedback returned to safe-off");
}

void HiYaKaFeedback::SetLabRecordingIndicator(bool active) {
    std::lock_guard lock(output_mutex_);
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
    if (preview_ == Preview::Playing)
        FinishPreview(Preview::Busy);
#endif
    // Once the lab recorder is used, the RGB and LED array stay under its
    // explicit control. State updates must not hide the recording signal.
    if (indicator_restore_timer_ != nullptr) {
        esp_timer_stop(indicator_restore_timer_);
    }
    lab_recording_indicator_active_.store(active);
    lab_recording_indicator_override_.store(true);
    SetColor(active ? 8 : 0, 0, 0);
}

void HiYaKaFeedback::OnStateChanged() {
    std::lock_guard lock(output_mutex_);
    const auto state = Application::GetInstance().GetDeviceState();
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
    if (state != kDeviceStateIdle && preview_ == Preview::Playing)
        FinishPreview(Preview::Busy);
#endif
    if (lab_recording_indicator_override_.load()) {
        return;
    }
    switch (state) {
        case kDeviceStateStarting:
        case kDeviceStateWifiConfiguring:
        case kDeviceStateConnecting:
            SetColor(0, 0, 4);
            break;
        case kDeviceStateListening:
        case kDeviceStateAudioTesting:
            SetColor(6, 1, 0);
            break;
        case kDeviceStateSpeaking:
        case kDeviceStateNotifying:
            SetColor(0, 5, 0);
            break;
        case kDeviceStateUpgrading:
            SetColor(4, 4, 0);
            break;
        case kDeviceStateIdle:
        default:
            SetColor(0, 0, 0);
            break;
    }
}

void HiYaKaFeedback::Emit(hi_yaka::FeedbackSignal signal) {
    std::lock_guard lock(output_mutex_);
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
    if (preview_ == Preview::Playing)
        FinishPreview(Preview::Busy);
#endif
    if (lab_recording_indicator_override_.load()) {
        // Preserve the recording lamp (or its explicit off state) while
        // keeping the existing key/motor feedback available in the lab.
        switch (signal) {
            case hi_yaka::FeedbackSignal::kAccepted: PulseMotor(35); break;
            case hi_yaka::FeedbackSignal::kCompleted: PulseMotor(55); break;
            case hi_yaka::FeedbackSignal::kWarning:
                SetColor(6, 3, 0);
                PulseMotor(80);
                if (indicator_restore_timer_ != nullptr) {
                    esp_timer_stop(indicator_restore_timer_);
                    if (esp_timer_start_once(indicator_restore_timer_,
                                             kWarningIndicatorPulseUs) != ESP_OK) {
                        SetColor(lab_recording_indicator_active_.load() ? 8 : 0, 0, 0);
                    }
                }
                break;
            case hi_yaka::FeedbackSignal::kError: PulseMotor(kMaximumMotorPulseMs); break;
            case hi_yaka::FeedbackSignal::kCancelled: break;
        }
        return;
    }
    switch (signal) {
        case hi_yaka::FeedbackSignal::kAccepted:
            SetColor(0, 3, 3);
            PulseMotor(35);
            break;
        case hi_yaka::FeedbackSignal::kCompleted:
            SetColor(0, 5, 0);
            PulseMotor(55);
            break;
        case hi_yaka::FeedbackSignal::kCancelled:
            SetColor(2, 2, 2);
            break;
        case hi_yaka::FeedbackSignal::kWarning:
            SetColor(6, 3, 0);
            PulseMotor(80);
            break;
        case hi_yaka::FeedbackSignal::kError:
            SetColor(8, 0, 0);
            PulseMotor(kMaximumMotorPulseMs);
            break;
    }
}

#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
void HiYaKaFeedback::StartPreview(Effect effect) {
    std::lock_guard lock(output_mutex_);
    if (preview_ == Preview::Playing)
        return;
    if (lab_recording_indicator_active_.load() ||
        Application::GetInstance().GetDeviceState() != kDeviceStateIdle ||
        (motor_timer_ != nullptr && esp_timer_is_active(motor_timer_))) {
        preview_ = Preview::Busy;
        return;
    }
    effect_ = effect;
    effect_step_ = 0;
    preview_ = Preview::Playing;
    if (const auto result = ApplyPreviewStep(); result != ESP_OK) {
        ESP_LOGW(kTag, "effect preview could not start: %s", esp_err_to_name(result));
        FinishPreview(Preview::Failed);
        return;
    }
    ESP_LOGI(kTag, "effect preview started: preset=%u", static_cast<unsigned>(effect_));
}

void HiYaKaFeedback::StopPreview() {
    std::lock_guard lock(output_mutex_);
    if (preview_ == Preview::Playing)
        FinishPreview(Preview::Ready);
    else
        preview_ = Preview::Ready;
}

HiYaKaFeedback::Preview HiYaKaFeedback::TickPreview() {
    std::lock_guard lock(output_mutex_);
    if (preview_ != Preview::Playing)
        return preview_;
    if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle ||
        lab_recording_indicator_active_.load()) {
        FinishPreview(Preview::Busy);
        return preview_;
    }
    if (esp_timer_get_time() < effect_next_step_us_)
        return preview_;

    ++effect_step_;
    const unsigned steps = effect_ == Effect::StatusRgb     ? 3
                           : effect_ == Effect::ArrayChase  ? YAKA_LED_ARRAY_COUNT
                           : effect_ == Effect::DoublePulse ? 2
                                                            : 1;
    if (effect_step_ == steps) {
        FinishPreview(Preview::Done);
    } else if (const auto result = ApplyPreviewStep(); result != ESP_OK) {
        ESP_LOGW(kTag, "effect preview step failed: %s", esp_err_to_name(result));
        FinishPreview(Preview::Failed);
    }
    return preview_;
}

esp_err_t HiYaKaFeedback::ApplyPreviewStep() {
    constexpr int64_t kStepDurationUs = 250000;
    effect_next_step_us_ = esp_timer_get_time() + kStepDurationUs;
    constexpr Color off{};
    constexpr Color white{kMaximumChannel, kMaximumChannel, kMaximumChannel};
    constexpr Color yellow{6, 3, 0};
    constexpr Color rgb[] = {
        {kMaximumChannel, 0, 0}, {0, kMaximumChannel, 0}, {0, 0, kMaximumChannel}};
    switch (effect_) {
        case Effect::StatusRgb:
            return SetLights(rgb[effect_step_], off);
        case Effect::ArrayChase:
            return SetLights(off, white, effect_step_);
        case Effect::ShortPulse:
        case Effect::DoublePulse:
            return motor_off_result_ == ESP_OK ? PulseMotor(80) : motor_off_result_;
        case Effect::YellowPulse: {
            const auto result = SetLights(yellow, yellow);
            if (result != ESP_OK)
                return result;
            return motor_off_result_ == ESP_OK ? PulseMotor(80) : motor_off_result_;
        }
    }
    return ESP_ERR_INVALID_ARG;
}

void HiYaKaFeedback::FinishPreview(Preview state) {
    esp_err_t result = ESP_OK;
    if (effect_ != Effect::StatusRgb && effect_ != Effect::ArrayChase) {
        if (motor_timer_ != nullptr)
            esp_timer_stop(motor_timer_);
        const auto previous_off_result = motor_off_result_;
        const auto stopped = MotorOff();
        result = previous_off_result == ESP_OK ? stopped : previous_off_result;
    }
    if (PreviewChangesLights()) {
        const auto restored = SetLights(system_color_, system_color_);
        if (result == ESP_OK)
            result = restored;
    }
    preview_ = result == ESP_OK ? state : Preview::Failed;
    const char* outcome = preview_ == Preview::Done    ? "completed"
                          : preview_ == Preview::Busy  ? "preempted"
                          : preview_ == Preview::Ready ? "stopped"
                                                       : "failed";
    ESP_LOGI(kTag, "effect preview ended: preset=%u outcome=%s", static_cast<unsigned>(effect_),
             outcome);
}
#endif
