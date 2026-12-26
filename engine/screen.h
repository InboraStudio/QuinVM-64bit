// screen.h -- the picture Quin shows, shared between the engine and the window.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace qv {

struct Rect {
    int x = 0, y = 0, w = 0, h = 0;
    bool empty() const { return w <= 0 || h <= 0; }
    void add(const Rect &r)
    {
        if (r.empty()) return;
        if (empty()) { *this = r; return; }
        int x2 = std::max(x + w, r.x + r.w), y2 = std::max(y + h, r.y + r.h);
        x = std::min(x, r.x); y = std::min(y, r.y);
        w = x2 - x; h = y2 - y;
    }
};

struct Cursor {
    std::vector<uint32_t> argb;                        // 64x64, colour not multiplied by alpha; empty: hidden
    int hotX = 0, hotY = 0, x = 0, y = 0;
    uint64_t serial = 0;                               // changes with the image, not with the position
};

// A finished picture on the graphics card. The marks are OpenGL's (GLsync): when it is drawn, and when the window is done with it.
struct GlPicture { uint32_t texture = 0; int w = 0, h = 0; void *drawn = nullptr, *released = nullptr; };

class Screen {
public:
    // Everything below is guarded by m.
    std::mutex m;
    const uint32_t *pixels = nullptr;                  // 0xXXRRGGBB, `width` per row
    int width = 0, height = 0;
    Rect dirty;                                        // changed since the window last took it
    bool raw = false;                                  // guest memory nobody reports changes of (the boot screen)
    Cursor cursor;
    uint64_t frames = 0;
    // How long each picture stood until the next, in milliseconds: how often it was 0, 1, 2 ... A longer one is no slow
    // picture, but a screen on which nothing moved, and is not counted.
    static constexpr int kSlowest = 250;
    uint32_t between[kSlowest] = {};
    void countFrame()
    {
        auto now = std::chrono::steady_clock::now();
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_).count();
        if (frames++ && ms < kSlowest) between[ms]++;
        last_ = now;
    }
    // The picture when the graphics card draws it, instead of `pixels`. The window may use gl[glFront], and swaps it with
    // gl[glReady] when that is fresh; gl[glBack] belongs to the graphics thread.
    GlPicture gl[3];
    int glBack = 0, glReady = 1, glFront = 2;
    bool glShown = false, glFresh = false;
    std::function<bool(std::vector<uint32_t> &, int &, int &)> grab;       // copies that picture; call it without the lock

    std::function<void()> changed;                     // set before the machine starts; called without the lock
    void notify() { if (changed) changed(); }

    // atMost: no wider than this, made smaller by averaging; 0 keeps the size. The file appears whole or not at all.
    bool savePng(const std::string &path, std::string &err, uint32_t atMost = 0);
private:
    std::chrono::steady_clock::time_point last_;
};

} // namespace qv
