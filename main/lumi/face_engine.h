// Lumi face engine: C++ port of companion-server/face/face.js.
//
//   FaceAnimator : emotion mix + intensity -> target dials -> springs -> idle layers -> Frame
//   FaceRenderer : Frame -> signed-distance shapes -> glowing RGB565 pixels
//
// Pure C++ (no ESP-IDF / LVGL), so it also builds on a desktop for testing.
#pragma once

#include <cstdint>
#include "face_spec.h"

namespace lumi {

struct Frame {
    float p[P_COUNT];   // every dial, after springs and idle layers
    float blink = 0;    // 0 open .. 1 closed
    float talk = 0;     // 0..1 mouth movement from speech
    float time = 0;     // seconds
};

struct MixEntry { int emotion; float weight; };

class FaceAnimator {
public:
    FaceAnimator();

    static int FindEmotion(const char* name);   // -1 if unknown
    void SetEmotion(int emotion, float intensity = 1.0f);
    void SetMix(const MixEntry* mix, int count, float intensity = 1.0f);
    void Blink();
    // Loudness of what the speaker is playing right now, 0..1 (negative = not talking).
    void SetSpeechLevel(float level) { speech_level_ = level; }

    const Frame& Update(float dt);
    int primary_emotion() const { return mix_count_ ? mix_[0].emotion : 0; }

private:
    void ComputeTarget();
    float Rand();
    float Range(float a, float b) { return a + (b - a) * Rand(); }

    float value_[P_COUNT], vel_[P_COUNT], target_[P_COUNT];
    MixEntry mix_[3];
    int mix_count_ = 0;
    float intensity_ = 1.0f;
    float t_ = 0;
    float next_blink_ = 1.5f, blink_t_ = -1;
    bool double_blink_ = false;
    float gaze_x_ = 0, gaze_y_ = 0, gaze_tx_ = 0, gaze_ty_ = 0, next_saccade_ = 1;
    float talk_ = 0, speech_level_ = -1;
    uint32_t seed_ = 12345;
    Frame frame_;
};

// A rectangle in screen pixels, inclusive-exclusive: [x0, x1) x [y0, y1)
struct Rect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool empty() const { return x1 <= x0 || y1 <= y0; }
    Rect Union(const Rect& o) const;
};

class FaceRenderer {
public:
    // fb: width*height RGB565 pixels (native byte order), owned by the caller.
    FaceRenderer(uint16_t* fb, int width, int height);
    void SetCharacter(int index);
    void Clear();
    // Draw a frame, redrawing only features (eyes, mouth) that visibly changed.
    // Writes the changed screen areas to `dirty` and returns how many there are (0 = nothing).
    int Render(const Frame& f, Rect* dirty, int max_dirty);
    void ForceFullRedraw();
    uint32_t last_pixels() const { return pixels_; }

private:
    struct Eye { float cx, cy, hw, hh, k, hk; int side; };
    struct Mouth { float cx, cy, w, t0, downD, upD, skew, wave, bend, time; };

    struct Feature { Rect rect; float sig[16]; int n = 0; bool valid = false; };

    void Prepare(const Frame& f);
    float EyeSD(float x, float y, const Eye& e) const;
    float MouthOffset(float fx) const;
    float MouthSD(float x, float y, float off) const;
    Rect Clip(float x0, float y0, float x1, float y1) const;
    void Describe(int feature, Feature& out) const;
    void RenderArea(const Rect& area);

    uint16_t* fb_;
    int w_, h_;
    const Character* ch_;
    // per-frame derived values
    const Frame* f_ = nullptr;
    Eye eyes_[2];
    Mouth mouth_;
    float core_[3], halo_[3], halo_amt_, glow_r_, pad_;
    float halo_lut_[192];  // halo strength by distance, 0.25 px steps
    float lip_eye_ = 1.7f, lip_mouth_ = 2.5f;
    Feature feat_[3];       // left eye, right eye, mouth as last drawn
    static constexpr int kMaxLattice = 132;  // lattice columns (screen width <= 512)
    Rect cur_rect_[3];
    uint16_t glow565_[2][192];  // glow colour by distance (normal row, scanline row)
    float lattice_[2][3][kMaxLattice];  // two rows of distance samples (kept off the small task stack)
    float mouth_off_[520];  // per-column mouth offset (screen width <= 512, +8 lattice overhang)
    uint32_t pixels_ = 0;
};

}  // namespace lumi
