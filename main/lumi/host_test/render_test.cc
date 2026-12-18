// Desktop test for the Lumi face engine (not part of the firmware build).
//   c++ -std=c++17 -O2 -I.. ../face_engine.cc render_test.cc -o render_test && ./render_test out/
// Writes one PPM per emotion (springs settled) and times typical situations.
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <vector>

#include "face_engine.h"

using namespace lumi;
using Clock = std::chrono::steady_clock;

static void WritePPM(const std::string& path, const uint16_t* fb, int w, int h) {
    FILE* fp = std::fopen(path.c_str(), "wb");
    std::fprintf(fp, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) {
        const uint16_t c = fb[i];
        const unsigned char rgb[3] = {(unsigned char)(((c >> 11) & 31) * 255 / 31),
                                      (unsigned char)(((c >> 5) & 63) * 255 / 63),
                                      (unsigned char)((c & 31) * 255 / 31)};
        std::fwrite(rgb, 1, 3, fp);
    }
    std::fclose(fp);
}

struct Stats { double ms = 0; long frames = 0, drawn = 0, px = 0; };

int main(int argc, char** argv) {
    const std::string out = argc > 1 ? argv[1] : "./";
    const int W = 412, H = 412;
    std::vector<uint16_t> fb(W * H);
    Rect dirty[3];
    Stats change, talk, idle;
    int mismatches = 0;
    auto run = [&](FaceAnimator& a, FaceRenderer& r, Stats& st, int n, float level) {
        for (int i = 0; i < n; i++) {
            a.SetSpeechLevel(level < 0 ? -1.f : level * (0.5f + 0.5f * std::sin(i * 0.9f)));
            const Frame& f = a.Update(1.f / 30);
            auto t0 = Clock::now();
            int d = r.Render(f, dirty, 3);
            st.ms += std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
            st.frames++; st.drawn += d > 0; st.px += r.last_pixels();
        }
    };
    for (int e = 0; e < kEmotionCount; e++) {
        FaceAnimator anim;
        FaceRenderer ren(fb.data(), W, H);
        ren.Clear();
        anim.SetEmotion(e, 1.f);
        run(anim, ren, change, 30, -1);   // 1 s: the transition into the emotion
        run(anim, ren, idle, 90, -1);     // 3 s idle: blinks and glances only
        run(anim, ren, talk, 90, 0.8f);   // 3 s talking
        // Partial redraws must leave exactly what a full redraw would: compare them.
        const Frame last = anim.Update(1.f / 30);
        ren.Render(last, dirty, 3);
        std::vector<uint16_t> partial = fb;
        ren.ForceFullRedraw();
        ren.Clear();
        ren.Render(last, dirty, 3);
        long diff = 0; int bx0 = W, by0 = H, bx1 = 0, by1 = 0, maxd = 0;
        for (int i = 0; i < W * H; i++) {
            if (partial[i] == fb[i]) continue;
            int dg = std::abs(((partial[i] >> 5) & 63) - ((fb[i] >> 5) & 63));
            maxd = std::max(maxd, dg);
            if (dg <= 2) continue;  // within 2 green levels: invisible rounding of sub-pixel motion
            diff++; int x = i % W, y = i / W;
            bx0 = std::min(bx0, x); by0 = std::min(by0, y); bx1 = std::max(bx1, x); by1 = std::max(by1, y);
        }
        if (diff) std::printf("  %s: box x %d-%d y %d-%d, max green diff %d\n", kEmotions[e].name, bx0, bx1, by0, by1, maxd);
        if (diff) { std::printf("MISMATCH %s: %ld px differ\n", kEmotions[e].name, diff); mismatches++; }
        ren.ForceFullRedraw();
        FaceAnimator calm; calm.SetEmotion(e, 1.f);
        const Frame* f = nullptr;
        for (int i = 0; i < 120; i++) f = &calm.Update(1.f / 60);
        Frame clean = *f; clean.blink = 0;
        ren.Render(clean, dirty, 3);
        WritePPM(out + kEmotions[e].name + ".ppm", fb.data(), W, H);
    }
    auto show = [](const char* name, const Stats& s) {
        std::printf("%-22s avg %.2f ms/frame, drew %3.0f%% of frames, %6ld px evaluated/frame\n", name,
                    s.ms / s.frames, 100.0 * s.drawn / s.frames, s.px / s.frames);
    };
    show("changing emotion:", change);
    show("idle (blink/glance):", idle);
    show("talking:", talk);
    std::printf("partial-vs-full redraw mismatches: %d of %d emotions\n", mismatches, kEmotionCount);
    return mismatches ? 1 : 0;
}
