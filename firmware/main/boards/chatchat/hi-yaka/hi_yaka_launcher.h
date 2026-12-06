#pragma once

#include "sdkconfig.h"

#if CONFIG_HI_YAKA_FIRST_ARTICLE_LAUNCHER
#include <array>
#include <cstdint>
#include <memory>
#include <string>

#include "business_flows.h"
#include "display.h"

class HiYaKaLauncher {
public:
    enum class Page : uint8_t {
        Home,
        Voice,
        Music,
        Storage,
        Motion,
        Nfc,
        Device,
        Recorder,
        Effects
    };

    void Initialize(Display& display);
    void Show(Page page);
    void MoveFocus(hi_yaka::PhysicalKey key);
    bool ShowFirstHomePage();
    Page SelectedPage() const;
    Page page() const { return page_; }
    void ShowStatus(bool online, bool card_ready, int battery);
    void ShowList(const std::array<std::string, 3>& rows, unsigned selected, const char* footer);
    void ShowDetail(const std::string& heading, const std::string& detail, const char* footer,
                    int progress = -1, bool wrap = false);
    void ShowMotion(const float* acceleration_g, const float* angular_rate_dps, bool gyro);
    void SetHidden(bool hidden);

private:
    void Render();
    void CreateMotionPreview();
    void DrawMotionPreview();
    void AnimateMotion();

    Display* display_ = nullptr;
    std::shared_ptr<LvglFont> text_font_owner_;
    lv_obj_t* root_ = nullptr;
    lv_obj_t* connectivity_ = nullptr;
    lv_obj_t* storage_ = nullptr;
    lv_obj_t* battery_ = nullptr;
    lv_obj_t* title_ = nullptr;
    lv_obj_t* detail_ = nullptr;
    lv_obj_t* illustration_ = nullptr;
    lv_obj_t* footer_ = nullptr;
    lv_obj_t* progress_ = nullptr;
    std::array<lv_obj_t*, 6> tiles_{};
    std::array<lv_obj_t*, 3> rows_{};
    std::array<lv_obj_t*, 3> row_labels_{};
    std::array<lv_obj_t*, 3> axis_cards_{};
    std::array<lv_obj_t*, 3> axis_values_{};
    std::array<lv_obj_t*, 12> motion_edges_{};
    std::array<std::array<lv_point_precise_t, 2>, 12> motion_points_{};
    std::array<float, 3> motion_gravity_{0.f, 0.f, 1.f};
    std::array<float, 4> motion_rotation_{1.f, 0.f, 0.f, 0.f};
    lv_timer_t* motion_timer_ = nullptr;
    bool motion_gravity_valid_ = false;
    Page page_ = Page::Home;
    unsigned focus_ = 0;
    bool second_home_page_ = false;
    unsigned second_page_focus_ = 0;
    bool online_ = false;
    bool card_ready_ = false;
    int battery_percent_ = -1;
};
#endif
