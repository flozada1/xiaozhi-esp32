// Lumi face engine: C++ port of companion-server/face/face.js. Keep the two in step.
#include "face_engine.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// On the ESP32, keep the per-pixel code in internal RAM: running it from flash through the
// shared cache stalls on misses (the other core is busy with Wi-Fi, audio and LVGL).
#ifdef ESP_PLATFORM
#include <esp_attr.h>
#define LUMI_HOT IRAM_ATTR
#else
#define LUMI_HOT
#endif

namespace lumi {

namespace {

constexpr float kPi = 3.14159265358979f;

inline float clampf(float x, float a, float b) { return x < a ? a : (x > b ? b : x); }
inline float mixf(float a, float b, float t) { return a + (b - a) * t; }
inline float cov(float d) { return d >= 0.5f ? 0.f : (d <= -0.5f ? 1.f : 0.5f - d); }
// The ESP32-S3 has no hardware divide or square root: the compiler calls slow software
// routines (~100+ cycles each). These use only multiply/add (fast on its FPU): a bit-trick
// first guess refined by Newton steps. Relative error ~1e-5, far below a pixel.
// (a union, not memcpy: on the ESP32 memcpy here became a real call into flash)
union FloatBits { float f; uint32_t i; };
inline float bitsf(uint32_t i) { FloatBits u; u.i = i; return u.f; }
inline uint32_t fbits(float f) { FloatBits u; u.f = f; return u.i; }
inline float frsqrt(float x) {  // 1/sqrt(x), x > 0
    float y = bitsf(0x5f375a86u - (fbits(x) >> 1));
    y *= 1.5f - 0.5f * x * y * y;
    y *= 1.5f - 0.5f * x * y * y;
    return y;
}
inline float fsqrt(float x) { return x > 1e-12f ? x * frsqrt(x) : 0.f; }
inline float frcp(float x) {  // 1/x, x != 0
    const float a = std::fabs(x);
    float y = bitsf(0x7EF311C7u - fbits(a));
    y *= 2.f - a * y;
    y *= 2.f - a * y;
    y *= 2.f - a * y;
    return x < 0 ? -y : y;
}
inline float hyp(float x, float y) { return fsqrt(x * x + y * y); }
inline float signf(float x) { return x > 0 ? 1.f : (x < 0 ? -1.f : 0.f); }
// Lid cuts: steepen the distance on the cut-away side so the glow doesn't trace a ghost.
inline float cut(float d) { return d > 0 ? d * 1.6f : d; }

LUMI_HOT float sdEllipse(float x, float y, float rx, float ry) {
    const float irx = frcp(rx), iry = frcp(ry);
    float k0 = hyp(x * irx, y * iry);
    if (k0 == 0) return -std::min(rx, ry);
    float k1 = hyp(x * irx * irx, y * iry * iry);
    // floor: |x|-rx and |y|-ry never exceed the true distance (fixes flat-ellipse streaks)
    return std::max({k0 * (k0 - 1) * frcp(k1), std::fabs(x) - rx, std::fabs(y) - ry});
}

LUMI_HOT float sdRoundBox(float x, float y, float hw, float hh, float r) {
    float qx = std::fabs(x) - hw + r, qy = std::fabs(y) - hh + r;
    return hyp(std::max(qx, 0.f), std::max(qy, 0.f)) + std::min(std::max(qx, qy), 0.f) - r;
}

LUMI_HOT float sdSegment(float px, float py, float ax, float ay, float bx, float by) {
    float pax = px - ax, pay = py - ay, bax = bx - ax, bay = by - ay;
    float h = clampf((pax * bax + pay * bay) * frcp(bax * bax + bay * bay), 0, 1);
    return hyp(pax - bax * h, pay - bay * h);
}

LUMI_HOT float sdHeart(float x, float y) {  // Inigo Quilez; tip at origin, y up
    x = std::fabs(x);
    if (y + x > 1) return hyp(x - 0.25f, y - 0.75f) - 0.35355339f;
    float a = hyp(x, y - 1);
    float m = 0.5f * std::max(x + y, 0.f);
    float b = hyp(x - m, y - m);
    return std::min(a, b) * signf(x - y);
}

LUMI_HOT float sdStar5(float x, float y, float r, float rf) {  // Inigo Quilez; point up, y up
    const float k1x = 0.809016994375f, k1y = -0.587785252292f, k2x = -k1x, k2y = k1y;
    x = std::fabs(x);
    float d = 2 * std::max(k1x * x + k1y * y, 0.f); x -= d * k1x; y -= d * k1y;
    d = 2 * std::max(k2x * x + k2y * y, 0.f); x -= d * k2x; y -= d * k2y;
    x = std::fabs(x); y -= r;
    float bax = rf * -k1y, bay = rf * k1x - 1;
    float h = clampf((x * bax + y * bay) * frcp(bax * bax + bay * bay), 0, r);
    return hyp(x - bax * h, y - bay * h) * signf(y * bax - x * bay);
}

inline uint16_t pack565(float r, float g, float b) {
    int R = (int)clampf(r, 0, 255), G = (int)clampf(g, 0, 255), B = (int)clampf(b, 0, 255);
    return (uint16_t)(((R >> 3) << 11) | ((G >> 2) << 5) | (B >> 3));
}

inline void rgbOf(uint32_t c, float out[3]) {
    out[0] = (float)((c >> 16) & 0xFF); out[1] = (float)((c >> 8) & 0xFF); out[2] = (float)(c & 0xFF);
}

}  // namespace

// ============================================================================ animator

FaceAnimator::FaceAnimator() {
    for (int i = 0; i < P_COUNT; i++) {
        value_[i] = target_[i] = kParams[i].def;
        vel_[i] = 0;
    }
    mix_[0] = {FindEmotion("neutral"), 1.f};
    mix_count_ = 1;
}

int FaceAnimator::FindEmotion(const char* name) {
    if (!name) return -1;
    for (int i = 0; i < kEmotionCount; i++)
        if (std::strcmp(kEmotions[i].name, name) == 0) return i;
    return -1;
}

float FaceAnimator::Rand() {  // same LCG as face.js
    seed_ = seed_ * 1664525u + 1013904223u;
    return seed_ / 4294967296.0f;
}

void FaceAnimator::SetEmotion(int emotion, float intensity) {
    MixEntry m{emotion, 1.f};
    SetMix(&m, 1, intensity);
}

void FaceAnimator::SetMix(const MixEntry* mix, int count, float intensity) {
    bool changed = count != mix_count_;
    int n = 0;
    for (int i = 0; i < count && n < 3; i++) {
        if (mix[i].emotion < 0 || mix[i].emotion >= kEmotionCount || mix[i].weight <= 0) continue;
        if (n >= mix_count_ || mix_[n].emotion != mix[i].emotion || mix_[n].weight != mix[i].weight) changed = true;
        mix_[n++] = mix[i];
    }
    if (n == 0) { mix_[0] = {FindEmotion("neutral"), 1.f}; n = 1; }
    mix_count_ = n;
    intensity_ = intensity;
    ComputeTarget();
    if (changed && Rand() < 0.5f) Blink();  // blinking on a change of expression looks natural
}

void FaceAnimator::ComputeTarget() {
    float wsum = 0;
    for (int m = 0; m < mix_count_; m++) wsum += mix_[m].weight;
    if (wsum <= 0) wsum = 1;
    for (int i = 0; i < P_COUNT; i++) {
        const float base = kParams[i].def;
        float delta = 0;
        for (int m = 0; m < mix_count_; m++) {
            const Emotion& e = kEmotions[mix_[m].emotion];
            float v = base;
            for (int k = 0; k < e.count; k++)
                if (e.values[k].param == i) { v = e.values[k].value; break; }
            delta += (mix_[m].weight / wsum) * (v - base);
        }
        target_[i] = clampf(base + delta * intensity_, kParams[i].min, kParams[i].max);
    }
}

void FaceAnimator::Blink() {
    if (blink_t_ < 0) { blink_t_ = 0; double_blink_ = Rand() < 0.15f; }
}

const Frame& FaceAnimator::Update(float dt) {
    dt = std::min(dt, 0.05f);
    t_ += dt;

    // 1. springs: each dial chases its target like a critically damped spring
    int steps = (int)std::ceil(dt / 0.01f);
    if (steps < 1) steps = 1;
    const float h = dt / steps;
    for (int i = 0; i < P_COUNT; i++) {
        const float w = kParams[i].omega;
        float x = value_[i], v = vel_[i];
        const float tgt = target_[i];
        for (int s = 0; s < steps; s++) {
            v += (w * w * (tgt - x) - 2 * w * v) * h;
            x += v * h;
        }
        value_[i] = x; vel_[i] = v;
    }
    Frame& f = frame_;
    std::memcpy(f.p, value_, sizeof(value_));

    // 2. blinking
    const float rate = std::max(0.05f, f.p[P_blinkRate]);
    next_blink_ -= dt * rate;
    if (next_blink_ <= 0) { Blink(); next_blink_ = Range(2.2f, 6.f); }
    float blink = 0;
    if (blink_t_ >= 0) {
        const float b = blink_t_;
        blink = b < 0.06f ? b / 0.06f : (b < 0.09f ? 1.f : std::max(0.f, 1 - (b - 0.09f) / 0.09f));
        blink_t_ += dt;
        if (blink_t_ > 0.18f) {
            if (double_blink_) { blink_t_ = 0; double_blink_ = false; } else blink_t_ = -1;
        }
    }
    f.blink = blink;

    // 3. glances
    next_saccade_ -= dt;
    if (next_saccade_ <= 0) {
        const float amt = 0.35f * f.p[P_gazeWander];
        gaze_tx_ = Range(-amt, amt);
        gaze_ty_ = Range(-amt * 0.6f, amt * 0.6f);
        if (Rand() < 0.3f) gaze_tx_ = gaze_ty_ = 0;
        next_saccade_ = Range(0.6f, 2.8f) / std::max(0.3f, f.p[P_gazeWander]);
    }
    const float k = 1 - std::exp(-dt * 30);
    gaze_x_ += (gaze_tx_ - gaze_x_) * k;
    gaze_y_ += (gaze_ty_ - gaze_y_) * k;
    f.p[P_gazeX] = clampf(f.p[P_gazeX] + gaze_x_, -1, 1);
    f.p[P_gazeY] = clampf(f.p[P_gazeY] + gaze_y_, -1, 1);

    // 4. talking: the mouth follows the loudness of the speaker
    const float talk_target = speech_level_ > 0 ? speech_level_ : 0.f;
    talk_ += (talk_target - talk_) * (1 - std::exp(-dt * 28));
    f.talk = talk_;
    f.p[P_mouthOpen] = clampf(f.p[P_mouthOpen] + talk_ * 0.55f * (1 - 0.5f * f.p[P_mouthOpen]), 0, 1);
    f.p[P_mouthWidth] *= 1 - talk_ * 0.1f;

    f.time = t_;
    return f;
}

// ============================================================================ renderer

Rect Rect::Union(const Rect& o) const {
    if (empty()) return o;
    if (o.empty()) return *this;
    return {std::min(x0, o.x0), std::min(y0, o.y0), std::max(x1, o.x1), std::max(y1, o.y1)};
}

FaceRenderer::FaceRenderer(uint16_t* fb, int width, int height) : fb_(fb), w_(width), h_(height) {
    SetCharacter(0);
}

void FaceRenderer::SetCharacter(int index) {
    if (index < 0 || index >= kCharacterCount) index = 0;
    ch_ = &kCharacters[index];
    glow_r_ = ch_->glowRadius;
    pad_ = glow_r_ * 3.5f;  // beyond this the halo is too faint to see
    for (int i = 0; i < 192; i++) halo_lut_[i] = std::exp(-(i * 0.25f) / glow_r_);
    ForceFullRedraw();
}

void FaceRenderer::Clear() {
    float bg[3];
    rgbOf(ch_->background, bg);
    const uint16_t c = pack565(bg[0], bg[1], bg[2]);
    for (int i = 0; i < w_ * h_; i++) fb_[i] = c;
}

void FaceRenderer::Prepare(const Frame& f) {
    f_ = &f;
    const float* p = f.p;
    // brightness: dim when sad/sleepy, hotter (whiter) when excited
    float core[3], hi[3];
    rgbOf(ch_->core, core);
    rgbOf(ch_->highlight, hi);
    rgbOf(ch_->halo, halo_);
    const float glow = p[P_glow];
    for (int c = 0; c < 3; c++)
        core_[c] = glow >= 1 ? mixf(core[c], hi[c], (glow - 1) * 0.45f) : core[c] * (0.35f + 0.65f * glow);
    halo_amt_ = 0.34f * glow;

    for (int s = 0; s < 2; s++) {
        const float side = s == 0 ? -1.f : 1.f;
        Eye& e = eyes_[s];
        const float asym = 1 + side * p[P_eyeAsym] * 0.25f;
        e.side = (int)side;
        e.hw = ch_->eyeHW * p[P_eyeScale] * p[P_eyeWidth] * asym;
        e.hh = ch_->eyeHH * p[P_eyeScale] * asym * std::max(1.f, p[P_eyeOpen]);
        const float wink = side > 0 ? p[P_wink] : 0.f;
        e.k = clampf(std::min(1.f, p[P_eyeOpen]) * (1 - f.blink) * (1 - wink), 0, 1);
        e.hk = std::max(e.hh * e.k, 3.5f);
        e.cx = side * (ch_->eyeX - p[P_cross] * 24) + p[P_gazeX] * 20;
        e.cy = ch_->eyeY + p[P_gazeY] * 16;
    }

    Mouth& m = mouth_;
    m.w = ch_->mouthW * p[P_mouthWidth];
    m.cx = p[P_gazeX] * 6;
    m.cy = ch_->mouthY + p[P_gazeY] * 5;
    m.t0 = ch_->mouthLine / 2;
    const float smile = std::max(p[P_mouthCurve], 0.f), frown = std::max(-p[P_mouthCurve], 0.f);
    m.downD = smile * m.w * 0.9f + p[P_mouthOpen] * m.w * 0.75f;
    m.upD = frown * m.w * 0.75f + p[P_mouthOpen] * m.w * 0.45f;
    m.skew = p[P_mouthSkew];
    m.wave = p[P_mouthWave];
    m.bend = p[P_mouthCurve] * 5;
    m.time = f.time;

    // how fast distances can change per pixel (for safe tile skipping)
    const float spec = std::min(1.f, p[P_heart] + p[P_star] + p[P_squeeze]);
    const float kk = std::max(std::min(eyes_[0].k, eyes_[1].k), 0.08f);
    lip_eye_ = 1.7f * (spec > 0.001f ? std::max(1.f, 0.4f / kk) : 1.f);
    lip_mouth_ = 1.2f + std::fabs(m.skew) * 10 / m.w + m.wave * 5 * kPi * 2.5f / m.w + 0.3f;
}

LUMI_HOT float FaceRenderer::EyeSD(float x, float y, const Eye& e) const {
    const float* p = f_->p;
    const float side = (float)e.side, hw = e.hw, hh = e.hh, k = e.k, hk = e.hk;
    const float rr = std::min(hw, hk) * 0.38f;
    float dBase = mixf(sdRoundBox(x, y, hw, hk, rr), sdEllipse(x, y, hw, hk), p[P_eyeRound]);
    // top lid cut (flat + slanted)
    const float lidTop = p[P_lidTop], lidTilt = p[P_lidTilt];
    if (lidTop > 0.001f || std::fabs(lidTilt) > 0.001f) {
        const float top = -hk + lidTop * 1.1f * hk;
        const float yIn = top + std::max(lidTilt, 0.f) * hh * 0.95f;
        const float yOut = top + std::max(-lidTilt, 0.f) * hh * 0.95f;
        const float xIn = -side * hw, xOut = side * hw;
        const float slope = (yOut - yIn) * frcp(xOut - xIn);
        const float yLine = yIn + (x - xIn) * slope;
        dBase = std::max(dBase, cut((yLine - y) * frsqrt(1 + slope * slope)));
    }
    // bottom curved cut -> happy arcs
    const float squint = p[P_squint];
    if (squint > 0.001f) {
        const float R = hw * 1.8f, ccy = hk + R - squint * 1.45f * hk;
        const float dc = R - hyp(x, y - ccy);
        const float outside = dBase;
        dBase = std::max(dBase, cut(dc));
        if (dc <= 0 && outside > 0) {  // below the arc ends: nearest point is the end corner
            const float yc = ccy - fsqrt(std::max(0.f, R * R - hw * hw));
            if (y > yc) dBase = std::max(dBase, hyp(std::fabs(x) - hw, y - yc));
        }
    }
    // special shapes, squashed vertically by blinks
    const float heart = p[P_heart], star = p[P_star], squeeze = p[P_squeeze];
    const float tot = heart + star + squeeze;
    const float w = std::min(1.f, tot);
    if (w < 0.001f) return dBase;
    const float kk = std::max(k, 0.08f), ys = y * frcp(kk), dsc = std::max(kk, 0.4f);
    const float itot = frcp(tot);
    float dSpec = 0;
    if (heart > 0) {
        const float s = hh * 1.75f;
        const float is = frcp(s);
        dSpec += heart * itot * sdHeart(x * is, -ys * is + 0.5f) * s * dsc;
    }
    if (star > 0) dSpec += star * itot * (sdStar5(x, -ys, hh, 0.45f) - 5) * dsc;
    if (squeeze > 0) {
        const float tipX = -side * hw * 0.45f, armX = side * hw * 0.6f, armY = hh * 0.55f;
        const float dc = std::min(sdSegment(x, ys, armX, -armY, tipX, 0), sdSegment(x, ys, armX, armY, tipX, 0)) -
                         8 * p[P_eyeScale];
        dSpec += squeeze * itot * dc * dsc;
    }
    return mixf(dBase, dSpec, w);
}

LUMI_HOT float FaceRenderer::MouthOffset(float fx) const {
    const Mouth& m = mouth_;
    const float u = clampf((fx - m.cx) / m.w, -1, 1);
    return -m.skew * 10 * u + m.bend * (0.5f - u * u) + m.wave * 5 * std::sin(u * kPi * 2.5f + m.time * 5 * m.wave);
}

LUMI_HOT float FaceRenderer::MouthSD(float fx, float fy, float off) const {
    const Mouth& m = mouth_;
    const float x = fx - m.cx;
    const float y = fy - m.cy - off;
    float d = sdRoundBox(x, y, m.w, m.t0, m.t0);
    if (m.downD > 0.5f) d = std::min(d, std::max(sdEllipse(x, y - m.t0, m.w, m.downD), -y));
    if (m.upD > 0.5f) d = std::min(d, std::max(sdEllipse(x, y + m.t0, m.w, m.upD), y));
    return d;
}

Rect FaceRenderer::Clip(float x0, float y0, float x1, float y1) const {
    const float cx = w_ * 0.5f, cy = h_ * 0.5f;
    Rect r{(int)(cx + x0), (int)(cy + y0), (int)(cx + x1) + 1, (int)(cy + y1) + 1};
    r.x0 = std::max(0, r.x0); r.y0 = std::max(0, r.y0);
    r.x1 = std::min(w_, r.x1); r.y1 = std::min(h_, r.y1);
    return r;
}

// Bounding box (with glow) and a "fingerprint" of everything that affects a feature's pixels.
void FaceRenderer::Describe(int i, Feature& out) const {
    const float* p = f_->p;
    int n = 0;
    if (i < 2) {
        const Eye& e = eyes_[i];
        const float spec = p[P_heart] > 0.01f || p[P_star] > 0.01f ? 1.25f : 1.f;
        const float ext = std::max(e.hw, e.hh * 1.1f) * spec + pad_;
        out.rect = Clip(e.cx - ext, e.cy - ext, e.cx + ext, e.cy + ext);
        const float v[] = {e.cx, e.cy, e.hw, e.hh, e.hk, e.k * 40, p[P_eyeRound] * 40, p[P_lidTop] * 40,
                           p[P_lidTilt] * 40, p[P_squint] * 40, p[P_heart] * 40, p[P_star] * 40, p[P_squeeze] * 40,
                           p[P_glow] * 100};
        for (float x : v) out.sig[n++] = x;
    } else {
        const Mouth& m = mouth_;
        const float pad = pad_ + 12 + std::fabs(m.skew) * 10 + m.wave * 5;
        out.rect = Clip(m.cx - m.w - pad, m.cy - m.t0 - m.upD - pad, m.cx + m.w + pad, m.cy + m.t0 + m.downD + pad);
        const float v[] = {m.cx, m.cy, m.w, m.downD, m.upD, m.skew * 10, m.bend, m.wave * 40,
                           m.wave > 0.01f ? m.time * 30 : 0.f, p[P_glow] * 100};
        for (float x : v) out.sig[n++] = x;
    }
    out.n = n;
    out.valid = true;
}

int FaceRenderer::Render(const Frame& f, Rect* dirty, int max_dirty) {
    Prepare(f);
    // which features changed visibly since the last frame?  (units: ~pixels; 0.06 px is invisible even on thin lines)
    Rect areas[3];
    int count = 0;
    for (int i = 0; i < 3; i++) {
        Feature cur;
        Describe(i, cur);
        cur_rect_[i] = cur.rect;
        Feature& old = feat_[i];
        bool changed = !old.valid || old.n != cur.n || old.rect.x0 != cur.rect.x0 || old.rect.y0 != cur.rect.y0 ||
                       old.rect.x1 != cur.rect.x1 || old.rect.y1 != cur.rect.y1;
        for (int k = 0; !changed && k < cur.n; k++) changed = std::fabs(old.sig[k] - cur.sig[k]) > 0.06f;
        if (changed) {
            areas[count++] = old.valid ? cur.rect.Union(old.rect) : cur.rect;
            old = cur;
        }
    }
    // merge overlapping areas so no pixel is drawn twice
    for (int a = 0; a < count; a++)
        for (int b = a + 1; b < count; b++)
            if (!(areas[a].x1 <= areas[b].x0 || areas[b].x1 <= areas[a].x0 || areas[a].y1 <= areas[b].y0 ||
                  areas[b].y1 <= areas[a].y0)) {
                areas[a] = areas[a].Union(areas[b]);
                areas[b--] = areas[--count];
            }
    pixels_ = 0;
    int out = 0;
    for (int a = 0; a < count; a++) {
        Rect r = areas[a];
        r.x0 &= ~7; r.y0 &= ~7;
        r.x1 = std::min(w_, (r.x1 + 7) & ~7); r.y1 = std::min(h_, (r.y1 + 7) & ~7);
        RenderArea(r);
        if (out < max_dirty) dirty[out++] = r;
    }
    return out;
}

void FaceRenderer::ForceFullRedraw() {
    for (auto& ft : feat_) ft.valid = false;
}

// Shading one pixel: additive glow, then the anti-aliased solid core on top.
inline void Shade(float d, float pad, const float* halo, float halo_amt, const float* lut, const float* core,
                  float& r, float& g, float& b) {
    if (d > pad) return;
    if (d > -1) {
        const int li = (int)(std::max(d, 0.f) * 4);
        if (li < 192) {
            const float a = halo_amt * lut[li];
            r = std::min(255.f, r + halo[0] * a);
            g = std::min(255.f, g + halo[1] * a);
            b = std::min(255.f, b + halo[2] * a);
        }
    }
    if (d < 0.5f) {
        const float a = cov(d);
        r += (core[0] - r) * a; g += (core[1] - g) * a; b += (core[2] - b) * a;
    }
}

// Distance fields are expensive on the ESP32 (~1000 cycles each), so they are sampled on a
// 4-px lattice and each 4x4 block is drawn the cheapest way that is still exact enough:
//   far from every shape        -> flat background
//   deep inside a shape         -> flat core colour
//   only glow (no edge possible) -> distance blended from the block's 4 corners
//   an edge runs through it      -> blended too if the field is flat there (checked at the
//                                  block centre), else the exact distance per pixel
// "Possible" uses the Lipschitz bound: the distance changes at most lip px per px.
LUMI_HOT void FaceRenderer::RenderArea(const Rect& area) {
    float bg[3];
    rgbOf(ch_->background, bg);
    const float scan = 1 - ch_->scanlines;
    const uint16_t bg565[2] = {pack565(bg[0], bg[1], bg[2]), pack565(bg[0] * scan, bg[1] * scan, bg[2] * scan)};
    const uint16_t core565[2] = {pack565(core_[0], core_[1], core_[2]),
                                 pack565(core_[0] * scan, core_[1] * scan, core_[2] * scan)};
    const float cxs = w_ * 0.5f, cys = h_ * 0.5f;
    const float kFar = pad_ + 1000.f;
    // glow-only colour by distance (0.25 px steps), with and without the scanline dimming
    for (int li = 0; li < 192; li++) {
        float r = bg[0], g = bg[1], b = bg[2];
        Shade(li * 0.25f, kFar, halo_, halo_amt_, halo_lut_, core_, r, g, b);
        glow565_[0][li] = pack565(r, g, b);
        glow565_[1][li] = pack565(r * scan, g * scan, b * scan);
    }
    // the mouth's bend/skew/wobble depends only on x: once per column (+8 for lattice overhang)
    for (int x = area.x0; x < area.x1 + 8; x++) mouth_off_[x] = MouthOffset(x + 0.5f - cxs);

    auto sd = [&](int i, float px, float py, int col) {
        return i < 2 ? EyeSD(px - eyes_[i].cx, py - eyes_[i].cy, eyes_[i]) : MouthSD(px, py, mouth_off_[col]);
    };
    const int gw = (area.x1 - area.x0 + 3) / 4 + 1;  // lattice columns
    float (*rows)[3][kMaxLattice] = lattice_;
    // one lattice row: real distances near each feature's rect, "far" elsewhere
    auto fill = [&](float (*row)[kMaxLattice], int ly) {
        const float py = ly + 0.5f - cys;
        for (int i = 0; i < 3; i++) {
            const Rect& R = cur_rect_[i];
            const bool rowNear = ly >= R.y0 - 4 && ly < R.y1 + 4;
            for (int g = 0; g < gw; g++) {
                const int lx = area.x0 + 4 * g;
                if (rowNear && lx >= R.x0 - 4 && lx < R.x1 + 4) {
                    row[i][g] = sd(i, lx + 0.5f - cxs, py, lx);
                    pixels_++;
                } else {
                    row[i][g] = kFar;
                }
            }
        }
    };
    int cur = 0;
    fill(rows[cur], area.y0);
    for (int by = area.y0; by < area.y1; by += 4) {
        fill(rows[cur ^ 1], by + 4);
        float (*top)[kMaxLattice] = rows[cur];
        float (*bot)[kMaxLattice] = rows[cur ^ 1];
        const int y1 = std::min(by + 4, area.y1);
        for (int g = 0; g * 4 + area.x0 < area.x1; g++) {
            const int bx = area.x0 + 4 * g, x1 = std::min(bx + 4, area.x1);
            int mode[3];  // 0 = no effect, 1 = blended, 2 = exact
            float c00[3], dx[3], dy[3], dxy[3];
            bool any = false, inside = false;
            int active = 0, last = 0;
            bool glow_only = true;
            for (int i = 0; i < 3; i++) {
                const float a = top[i][g], b = top[i][g + 1], c = bot[i][g], d = bot[i][g + 1];
                const float m = (i < 2 ? lip_eye_ : lip_mouth_) * 2.83f;  // half-diagonal of a block
                const float lo = std::min(std::min(a, b), std::min(c, d)) - m;
                const float hi = std::max(std::max(a, b), std::max(c, d)) + m;
                mode[i] = 0;
                if (lo > pad_) continue;
                if (hi < -1.f) { inside = true; break; }
                c00[i] = a; dx[i] = (b - a) * 0.25f; dy[i] = (c - a) * 0.25f; dxy[i] = (d - b - c + a) * 0.0625f;
                mode[i] = 1;
                active++; last = i;
                if (lo <= 0.5f) glow_only = false;
                if (lo <= 0.5f && hi >= -0.5f) {  // an edge may cross: is the field flat enough to blend?
                    const float centre = sd(i, bx + 2.5f - cxs, by + 2.5f - cys, bx + 2);
                    pixels_++;
                    if (std::fabs(centre - (a + b + c + d) * 0.25f) > 0.08f) mode[i] = 2;
                }
                any = true;
            }
            if (inside || !any) {
                const uint16_t* col = inside ? core565 : bg565;
                for (int y = by; y < y1; y++) {
                    const uint16_t v = col[(y % 3) == 2];
                    uint16_t* row = fb_ + y * w_;
                    for (int x = bx; x < x1; x++) row[x] = v;
                }
                continue;
            }
            if (active == 1 && glow_only) {  // the common case: one shape's glow over background
                const int i = last;
                for (int y = by; y < y1; y++) {
                    const uint16_t* lut = glow565_[(y % 3) == 2];
                    const uint16_t bgv = bg565[(y % 3) == 2];
                    const float v = (float)(y - by);
                    const float d0 = c00[i] + dy[i] * v, ddx = dx[i] + dxy[i] * v;
                    uint16_t* row = fb_ + y * w_;
                    for (int x = bx; x < x1; x++) {
                        const float d = d0 + ddx * (float)(x - bx);
                        // d > 0.5 here (no edge in this block)
                        row[x] = d > pad_ ? bgv : lut[std::min(191, (int)(d * 4))];
                    }
                }
                continue;
            }
            for (int y = by; y < y1; y++) {
                const float py = y + 0.5f - cys;
                const float s = (y % 3) == 2 ? scan : 1.f;
                const float v = (float)(y - by);
                uint16_t* row = fb_ + y * w_;
                for (int x = bx; x < x1; x++) {
                    const float u = (float)(x - bx);
                    float r = bg[0], gg = bg[1], b = bg[2];
                    for (int i = 0; i < 3; i++) {
                        if (!mode[i]) continue;
                        float d;
                        if (mode[i] == 1) {
                            d = c00[i] + dx[i] * u + dy[i] * v + dxy[i] * u * v;
                        } else {
                            d = sd(i, x + 0.5f - cxs, py, x);
                            pixels_++;
                        }
                        Shade(d, pad_, halo_, halo_amt_, halo_lut_, core_, r, gg, b);
                    }
                    row[x] = pack565(r * s, gg * s, b * s);
                }
            }
        }
        cur ^= 1;
    }
}

}  // namespace lumi
