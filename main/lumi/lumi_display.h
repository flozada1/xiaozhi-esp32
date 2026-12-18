// LumiDisplay: replaces the stock XiaoZhi screen with Lumi's animated face.
//
// The stock LVGL UI is still created (other code talks to it) but hidden. On top sits a
// full-screen LVGL canvas whose pixels our FaceRenderer draws, from a background task at
// ~30 fps. Only the parts of the face that changed are redrawn and sent to the panel.
#pragma once

#include <atomic>
#include <mutex>

#include "face_engine.h"
#include "lcd_display.h"

class LumiDisplay : public SpiLcdDisplay {
public:
    LumiDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width, int height,
                int offset_x, int offset_y, bool mirror_x, bool mirror_y, bool swap_xy);

    void SetupUI() override;
    // "happy", "happy@0.6" (intensity) or a stock XiaoZhi emotion name (mapped to ours)
    bool SetEmotion(const char* emotion) override;
    void SetChatMessage(const char* role, const char* content) override;
    void ClearChatMessages() override;

private:
    static void TaskEntry(void* arg);
    void RenderLoop();
    void ShowAlert(const char* text);

    uint16_t* fb_ = nullptr;
    lv_obj_t* canvas_ = nullptr;
    lv_obj_t* alert_label_ = nullptr;
    lumi::FaceRenderer* renderer_ = nullptr;
    lumi::FaceAnimator anim_;
    std::mutex anim_mutex_;
    int current_emotion_ = 0;
    float current_intensity_ = 1.f;
};
