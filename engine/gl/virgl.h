// virgl.h -- Quin's 3D commands on this PC's graphics card, through virglrenderer. All of it happens on one thread,
// which lives as long as the machine does, over restarts.
#pragma once
#include "../screen.h"
#include <condition_variable>
#include <functional>
#include <memory>
#include <thread>

namespace qv {

// The window's OpenGL, so that a finished picture can be shown without leaving the graphics card. Empty: no window.
struct GlShare { void *display = nullptr, *context = nullptr; int format = 0; };      // Linux: display, Windows: format

class Virgl {
public:
    Virgl(Screen &screen, GlShare share);
    ~Virgl();
    bool ready(std::string *why = nullptr);            // waits until it is known; false: Quin has to draw by itself
    const std::string &card() const { return card_; }

    void run(const std::function<void()> &f);          // on the graphics thread; returns when done
    void wake();                                       // there is work: the thread calls `work`
    // Set through run(). work: do what is waiting, false when there was nothing. fenced: everything up to this number is drawn.
    std::function<bool()> work;
    std::function<void(uint32_t)> fenced;

    // On the graphics thread:
    void fence(uint32_t id);
    void show(uint32_t texture, int w, int h, bool upsideDown);
    void hide();
    void reset();

private:
    struct Gl;
    void loop(GlShare share);
    bool begin(GlShare share);
    void end();
    bool grab(std::vector<uint32_t> &px, int &w, int &h);

    Screen &screen_;
    std::unique_ptr<Gl> gl_;
    std::string error_, card_;
    std::mutex m_;
    std::condition_variable cv_;
    enum { Starting, Ready, Failed } state_ = Starting;
    const std::function<void()> *call_ = nullptr;
    std::mutex callers_;
    std::atomic<bool> poke_{false}, quit_{false};
    std::atomic<bool> asleep_{false};
    uint32_t waiting_ = 0, reached_ = 0;               // fences
    std::thread thread_;
};

} // namespace qv
