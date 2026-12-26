#include "grab.h"
#include <QGuiApplication>

#ifdef _WIN32
#include "../engine/keys.h"
#include "../engine/pc.h"
#include <atomic>
#include <bitset>
#include <thread>
#include <windows.h>

namespace {

// Windows asks this one about every key before anybody else, itself included. While Quin's window is in front the answer
// is "mine", so nothing of Windows ever sees the key. Only Ctrl+Alt+Del and Win+L are out of reach, by design.
class HookGrab final : public ShortcutGrab {
public:
    explicit HookGrab(QWindow *w) : w_(w)
    {
        self_ = this;
        window_ = reinterpret_cast<HWND>(w->winId());
        std::atomic<int> ready{0};
        thread_ = std::thread([&ready, this] {         // Windows does not wait long for an answer, so nothing else happens on this thread
            qv::nameThread("quin-keys");
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            MSG m;
            PeekMessageW(&m, nullptr, WM_USER, WM_USER, PM_NOREMOVE);          // from here on it can be sent messages
            id_ = GetCurrentThreadId();
            HHOOK h = SetWindowsHookExW(WH_KEYBOARD_LL, [](int code, WPARAM w, LPARAM l) -> LRESULT {
                return code == HC_ACTION && self_->mine(w, *reinterpret_cast<KBDLLHOOKSTRUCT *>(l)) ? 1 : CallNextHookEx(nullptr, code, w, l);
            }, GetModuleHandleW(nullptr), 0);
            works_ = h;
            ready = 1;
            ready.notify_all();
            while (h && GetMessageW(&m, nullptr, 0, 0) > 0) {}
            if (h) UnhookWindowsHookEx(h);
        });
        ready.wait(0);
    }
    ~HookGrab() override
    {
        on_ = false;
        PostThreadMessageW(id_, WM_QUIT, 0, 0);
        thread_.join();
    }
    bool works() const { return works_; }
    void set(bool on) override
    {
        window_ = reinterpret_cast<HWND>(w_->winId());         // full screen may have made another one
        if (on_.exchange(on) != on && on && answered) answered(true);
    }
    void windowGone() override { on_ = false; }

private:
    bool mine(WPARAM what, const KBDLLHOOKSTRUCT &k)
    {
        // With some layouts Windows makes up a left Ctrl for AltGr. Nobody pressed it.
        if (k.scanCode > 0xFF) return on_ && GetForegroundWindow() == window_;
        unsigned code = k.scanCode ? k.scanCode & 0xFF : MapVirtualKeyW(k.vkCode, MAPVK_VK_TO_VSC);    // the keyboard on the screen has no codes
        if (k.flags & LLKHF_EXTENDED) code |= 0x100;
        bool down = what == WM_KEYDOWN || what == WM_SYSKEYDOWN, had = held_[code];
        if (down && !(on_ && GetForegroundWindow() == window_)) return false;
        if (!down && !had) return false;               // Windows saw it going down, so it has to see it coming up
        held_[code] = down;
        if (int key = qv::keyByScancode(code)) QMetaObject::invokeMethod(w_, [this, key, down, again = down && had] { if (this->key) this->key(key, down, again); }, Qt::QueuedConnection);
        return true;
    }
    static inline HookGrab *self_ = nullptr;
    QWindow *w_;
    std::atomic<HWND> window_{nullptr};
    std::atomic<bool> on_{false};
    std::bitset<0x200> held_;
    DWORD id_ = 0;
    bool works_ = false;
    std::thread thread_;
};

} // namespace
#endif

#ifdef QUINVM_WAYLAND
#include "keyboard-shortcuts-inhibit-client.h"
#include <cstring>
#include <qpa/qplatformnativeinterface.h>
#include <wayland-client.h>

namespace {

// Wayland has an official way: the desktop is asked not to use its shortcuts while this window has the keyboard.
class WaylandGrab final : public ShortcutGrab {
public:
    explicit WaylandGrab(QWindow *w) : w_(w)
    {
        auto *n = QGuiApplication::platformNativeInterface();
        auto *display = static_cast<wl_display *>(n->nativeResourceForIntegration("wl_display"));
        seat_ = static_cast<wl_seat *>(n->nativeResourceForIntegration("wl_seat"));
        if (!display || !seat_) return;
        // A queue of our own for the search, so that none of Qt's events are handled in here.
        wl_event_queue *q = wl_display_create_queue(display);
        auto *wrapped = static_cast<wl_display *>(wl_proxy_create_wrapper(display));
        wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(wrapped), q);
        wl_registry *r = wl_display_get_registry(wrapped);
        static const wl_registry_listener found = {
            [](void *self, wl_registry *reg, uint32_t name, const char *what, uint32_t) {
                if (!strcmp(what, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name))
                    static_cast<WaylandGrab *>(self)->manager_ = static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1 *>(
                        wl_registry_bind(reg, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1));
            },
            [](void *, wl_registry *, uint32_t) {}};
        wl_registry_add_listener(r, &found, this);
        wl_display_roundtrip_queue(display, q);
        if (manager_) wl_proxy_set_queue(reinterpret_cast<wl_proxy *>(manager_), nullptr);     // from here on Qt delivers its events
        wl_registry_destroy(r);
        wl_proxy_wrapper_destroy(wrapped);
        wl_event_queue_destroy(q);
    }
    ~WaylandGrab() override
    {
        WaylandGrab::windowGone();
        if (manager_) zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(manager_);
    }
    bool works() const { return manager_; }

    void set(bool on) override
    {
        if (!on) { windowGone(); return; }
        if (inhibitor_) return;
        auto *surface = static_cast<wl_surface *>(QGuiApplication::platformNativeInterface()->nativeResourceForWindow("surface", w_));
        if (!surface) return;
        inhibitor_ = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(manager_, surface, seat_);
        static const zwp_keyboard_shortcuts_inhibitor_v1_listener answer = {
            [](void *self, zwp_keyboard_shortcuts_inhibitor_v1 *) { static_cast<WaylandGrab *>(self)->tell(true); },
            [](void *self, zwp_keyboard_shortcuts_inhibitor_v1 *) { static_cast<WaylandGrab *>(self)->tell(false); }};
        zwp_keyboard_shortcuts_inhibitor_v1_add_listener(inhibitor_, &answer, this);
    }
    void windowGone() override
    {
        if (inhibitor_) zwp_keyboard_shortcuts_inhibitor_v1_destroy(inhibitor_);
        inhibitor_ = nullptr;
    }

private:
    void tell(bool on) { if (answered) answered(on); }
    QWindow *w_;
    wl_seat *seat_ = nullptr;
    zwp_keyboard_shortcuts_inhibit_manager_v1 *manager_ = nullptr;
    zwp_keyboard_shortcuts_inhibitor_v1 *inhibitor_ = nullptr;
};

} // namespace
#endif

namespace {

// X11 hands the whole keyboard to whoever takes it.
class PlainGrab final : public ShortcutGrab {
public:
    explicit PlainGrab(QWindow *w) : w_(w) {}
    void set(bool on) override
    {
        if (on == on_) return;
        bool ok = w_->setKeyboardGrabEnabled(on);
        on_ = on && ok;
        if (on && answered) answered(ok);
    }
private:
    QWindow *w_;
    bool on_ = false;
};

} // namespace

std::unique_ptr<ShortcutGrab> ShortcutGrab::create(QWindow *w)
{
#ifdef _WIN32
    if (QGuiApplication::platformName() == "windows") {
        auto g = std::make_unique<HookGrab>(w);
        if (g->works()) return g;
        return nullptr;
    }
#endif
#ifdef QUINVM_WAYLAND
    if (QGuiApplication::platformName().startsWith("wayland")) {
        auto g = std::make_unique<WaylandGrab>(w);
        if (g->works()) return g;
        return nullptr;
    }
#endif
    if (QGuiApplication::platformName() == "xcb") return std::make_unique<PlainGrab>(w);
    return nullptr;
}
