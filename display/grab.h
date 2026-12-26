// grab.h -- sends every shortcut to Quin while its window is in front: Super, Alt+Tab, Alt+F4 and the rest.
#pragma once
#include <QWindow>
#include <functional>
#include <memory>

class ShortcutGrab {
public:
    virtual ~ShortcutGrab() = default;
    virtual void set(bool on) = 0;                     // only while the window has the keyboard, or at any time to let go
    virtual void windowGone() {}                       // the window's surface is about to be destroyed
    std::function<void(int, bool, bool)> key;          // Linux key code, down, again: of keys that do not come as Qt events while it is on
    std::function<void(bool)> answered;                // whether the PC lets us; Wayland desktops may ask the user first
    static std::unique_ptr<ShortcutGrab> create(QWindow *w);
};
