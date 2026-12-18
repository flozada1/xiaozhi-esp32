#include "lumi_display.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>

#include "speaker_level.h"

#define TAG "LumiDisplay"

using namespace lumi;

namespace {

// Stock XiaoZhi emotion names -> our nearest emotion (keeps old servers working).
struct Alias { const char* from; const char* to; };
constexpr Alias kAliases[] = {
    {"laughing", "joyful"},   {"funny", "amused"},     {"angry", "determined"}, {"crying", "hurt"},
    {"embarrassed", "nervous"}, {"shocked", "astonished"}, {"winking", "playful"}, {"cool", "confident"},
    {"relaxed", "trusting"},  {"delicious", "happy"},  {"kissy", "loving"},     {"silly", "goofy"},
};

int Resolve(const std::string& name) {
    int idx = FaceAnimator::FindEmotion(name.c_str());
    if (idx >= 0) return idx;
    for (const auto& a : kAliases)
        if (name == a.from) return FaceAnimator::FindEmotion(a.to);
    return -1;
}

constexpr int kFrameMs = 33;  // ~30 fps target

}  // namespace

LumiDisplay::LumiDisplay(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_handle_t panel, int width, int height,
                         int offset_x, int offset_y, bool mirror_x, bool mirror_y, bool swap_xy)
    : SpiLcdDisplay(panel_io, panel, width, height, offset_x, offset_y, mirror_x, mirror_y, swap_xy) {}

void LumiDisplay::SetupUI() {
    SpiLcdDisplay::SetupUI();  // build the stock UI (other code updates it), then hide it

    fb_ = (uint16_t*)heap_caps_malloc(width_ * height_ * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    if (!fb_) {
        ESP_LOGE(TAG, "no PSRAM for the face buffer; keeping the stock UI");
        return;
    }
    renderer_ = new FaceRenderer(fb_, width_, height_);
    renderer_->Clear();
    {   // one-off benchmark before audio starts: pure render speed, no other tasks competing
        FaceAnimator bench;
        bench.SetEmotion(FaceAnimator::FindEmotion("happy"));
        Frame f;
        for (int i = 0; i < 120; i++) f = bench.Update(0.033f);
        Rect r[3];
        renderer_->ForceFullRedraw();
        const int64_t t0 = esp_timer_get_time();
        renderer_->Render(f, r, 3);
        const int64_t t1 = esp_timer_get_time();
        ESP_LOGI(TAG, "bench: full face %.1f ms, %u distance checks (%.2f us each incl. shading), core %d", (t1 - t0) / 1000.f,
                 (unsigned)renderer_->last_pixels(), (t1 - t0) / (float)renderer_->last_pixels(), xPortGetCoreID());
        renderer_->Clear();
    }

    {
        DisplayLockGuard lock(this);
        lv_obj_t* screen = lv_screen_active();
        for (uint32_t i = 0; i < lv_obj_get_child_count(screen); i++)
            lv_obj_add_flag(lv_obj_get_child(screen, i), LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_bg_color(screen, lv_color_black(), 0);

        canvas_ = lv_canvas_create(screen);
        lv_canvas_set_buffer(canvas_, fb_, width_, height_, LV_COLOR_FORMAT_RGB565);
        lv_obj_set_pos(canvas_, 0, 0);

        // small text for setup messages (Wi-Fi hotspot name, errors); hidden when empty
        alert_label_ = lv_label_create(screen);
        lv_obj_set_width(alert_label_, width_ * 3 / 4);
        lv_label_set_long_mode(alert_label_, LV_LABEL_LONG_WRAP);
        lv_obj_set_style_text_align(alert_label_, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(alert_label_, lv_color_hex(kCharacters[0].core), 0);
        lv_obj_align(alert_label_, LV_ALIGN_BOTTOM_MID, 0, -40);
        lv_obj_add_flag(alert_label_, LV_OBJ_FLAG_HIDDEN);
    }

    // Same core as LVGL; priority 1 so audio and network always win if the CPU is busy.
    xTaskCreatePinnedToCore(TaskEntry, "lumi_face", 4096, this, 1, nullptr, 1);
    ESP_LOGI(TAG, "Lumi face started (%dx%d)", width_, height_);
}

void LumiDisplay::TaskEntry(void* arg) {
    static_cast<LumiDisplay*>(arg)->RenderLoop();
    vTaskDelete(nullptr);
}

void LumiDisplay::RenderLoop() {
    vTaskDelay(pdMS_TO_TICKS(200));  // let the board finish display setup (pixel rounder)
    int64_t last = esp_timer_get_time();
    int64_t stats_t = last;
    int frames = 0, drawn = 0;
    int64_t render_us = 0, wait_us = 0, pixels = 0;
    Rect dirty[3];
    while (true) {
        const int64_t now = esp_timer_get_time();
        const float dt = (now - last) / 1e6f;
        last = now;

        Frame frame;
        {
            std::lock_guard<std::mutex> g(anim_mutex_);
            anim_.SetSpeechLevel(SpeakerLevel());
            frame = anim_.Update(dt);
        }

        const int64_t t0 = esp_timer_get_time();
        int n = 0;
        int64_t t_locked = t0, t_drawn = t0;
        if (Lock(200)) {
            t_locked = esp_timer_get_time();
            n = renderer_->Render(frame, dirty, 3);
            t_drawn = esp_timer_get_time();
            for (int i = 0; i < n; i++) {
                lv_area_t a = {(int32_t)dirty[i].x0, (int32_t)dirty[i].y0, (int32_t)dirty[i].x1 - 1,
                               (int32_t)dirty[i].y1 - 1};
                lv_obj_invalidate_area(canvas_, &a);
            }
            Unlock();
        }
        const int64_t spent = esp_timer_get_time() - t0;
        frames++;
        if (n) {
            drawn++;
            render_us += t_drawn - t_locked;
            wait_us += t_locked - t0;
            pixels += renderer_->last_pixels();
        }

        if (now - stats_t > 10 * 1000000LL) {
            ESP_LOGI(TAG, "face: %.1f fps, %d redraws, draw %.1f ms, lock wait %.1f ms, %d px/redraw, emotion=%s",
                     frames * 1e6f / (now - stats_t), drawn, drawn ? render_us / 1000.f / drawn : 0.f,
                     drawn ? wait_us / 1000.f / drawn : 0.f, drawn ? (int)(pixels / drawn) : 0,
                     kEmotions[anim_.primary_emotion()].name);
            stats_t = now; frames = drawn = 0; render_us = wait_us = 0; pixels = 0;
        }
        // always yield a little so LVGL can push pixels to the panel
        const int wait_ms = std::max(5, kFrameMs - (int)(spent / 1000));
        vTaskDelay(pdMS_TO_TICKS(wait_ms));
    }
}

bool LumiDisplay::SetEmotion(const char* emotion) {
    if (!emotion || !renderer_) return true;
    std::string name(emotion);
    float intensity = 1.f;
    const auto at = name.find('@');
    if (at != std::string::npos) {
        intensity = std::strtof(name.c_str() + at + 1, nullptr);
        if (!(intensity > 0)) intensity = 1.f;
        name.resize(at);
    }
    const int idx = Resolve(name);
    if (idx < 0) {
        ESP_LOGW(TAG, "unknown emotion '%s' ignored", emotion);
        return true;
    }
    std::lock_guard<std::mutex> g(anim_mutex_);
    if (name == "neutral" && current_emotion_ != idx) {
        // The app resets to neutral on every state change. Keep a trace of the last feeling
        // instead of snapping to a blank face: emotional continuity.
        MixEntry mix[2] = {{idx, 0.7f}, {current_emotion_, 0.3f}};
        anim_.SetMix(mix, 2, 1.f);
        return true;
    }
    current_emotion_ = idx;
    current_intensity_ = intensity;
    anim_.SetEmotion(idx, intensity);
    ESP_LOGI(TAG, "emotion -> %s x%.2f", kEmotions[idx].name, intensity);
    return true;
}

void LumiDisplay::SetChatMessage(const char* role, const char* content) {
    if (!renderer_) {
        SpiLcdDisplay::SetChatMessage(role, content);
        return;
    }
    if (role && std::strcmp(role, "system") == 0) {
        ShowAlert(content);
    } else if (role && std::strcmp(role, "user") == 0 && content && *content) {
        // The child's words arrived; Lumi "thinks" until the reply's emotion comes in.
        std::lock_guard<std::mutex> g(anim_mutex_);
        anim_.SetEmotion(FaceAnimator::FindEmotion("thinking"), 0.8f);
    }
}

void LumiDisplay::ClearChatMessages() {
    if (renderer_) ShowAlert("");
    else SpiLcdDisplay::ClearChatMessages();
}

void LumiDisplay::ShowAlert(const char* text) {
    DisplayLockGuard lock(this);
    if (!alert_label_) return;
    if (text && *text) {
        lv_label_set_text(alert_label_, text);
        lv_obj_remove_flag(alert_label_, LV_OBJ_FLAG_HIDDEN);
        lv_obj_move_foreground(alert_label_);
    } else {
        lv_obj_add_flag(alert_label_, LV_OBJ_FLAG_HIDDEN);
    }
}
