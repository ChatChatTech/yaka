#ifndef HI_YAKA_FEEDBACK_H_
#define HI_YAKA_FEEDBACK_H_

#include "hi_yaka_pca9557.h"
#include "led/led.h"
#include "product_ports.h"

#include <esp_timer.h>
#include <led_strip.h>
#include <sdkconfig.h>

#include <array>
#include <atomic>
#include <mutex>

class HiYaKaFeedback final : public Led, public hi_yaka::FeedbackPort {
public:
    explicit HiYaKaFeedback(HiYaKaPca9557& expander);
    ~HiYaKaFeedback() override;

    esp_err_t Initialize();
    void RunBringupSelfTest();
    void SetLabRecordingIndicator(bool active);
    void OnStateChanged() override;
    void Emit(hi_yaka::FeedbackSignal signal) override;

#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
    enum class Effect { StatusRgb, ArrayChase, ShortPulse, DoublePulse, YellowPulse };
    enum class Preview { Ready, Playing, Done, Busy, Failed };

    void StartPreview(Effect effect);
    void StopPreview();
    Preview TickPreview();
#endif

private:
    using Color = std::array<uint8_t, 3>;

    // Call these helpers with the output mutex held.
    void SetColor(uint8_t red, uint8_t green, uint8_t blue);
    esp_err_t SetLights(const Color& status, const Color& array, int array_pixel = -1);
    esp_err_t PulseMotor(uint32_t duration_ms);
    esp_err_t MotorOff();
#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
    esp_err_t ApplyPreviewStep();
    void FinishPreview(Preview state);
    bool PreviewChangesLights() const {
        return effect_ != Effect::ShortPulse && effect_ != Effect::DoublePulse;
    }

    Preview preview_ = Preview::Ready;
    Effect effect_ = Effect::StatusRgb;
    unsigned effect_step_ = 0;
    int64_t effect_next_step_us_ = 0;
    Color system_color_{};
#endif

    std::mutex output_mutex_;
    int64_t motor_off_at_us_ = 0;
    esp_err_t motor_off_result_ = ESP_OK;

    HiYaKaPca9557& expander_;
    led_strip_handle_t status_rgb_ = nullptr;
    led_strip_handle_t led_array_ = nullptr;
    esp_timer_handle_t motor_timer_ = nullptr;
    esp_timer_handle_t indicator_restore_timer_ = nullptr;
    std::atomic_bool lab_recording_indicator_override_{false};
    std::atomic_bool lab_recording_indicator_active_{false};
};

#endif  // HI_YAKA_FEEDBACK_H_
