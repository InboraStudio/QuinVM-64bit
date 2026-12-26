// tablet.h -- the mouse, as a virtio tablet: it reports where the pointer is, so it never has to be captured.
#pragma once
#include "virtio.h"

namespace qv {

class Tablet final : public VirtioDevice {
public:
    enum Button { Left = 0x110, Right, Middle, Side, Extra };
    explicit Tablet(GuestMemory &mem) : VirtioDevice(18, 0x09, 0x80, {64, 64}, mem) {}
    void move(double x, double y);                     // 0 to 1 across the screen
    void button(int code, bool down);
    void wheel(int steps);
    void state(Archive &a) override { VirtioDevice::state(a); std::lock_guard g(m_); a & late_ & select_ & subsel_; }

private:
    struct Event { uint16_t type, code; uint32_t value; };
    uint8_t configRead(uint32_t off) override;
    void configWrite(uint32_t off, uint8_t v) override;
    void notify(int queue) override;
    void onReset() override;
    void send(std::initializer_list<Event> e);
    void flushLocked();
    std::mutex m_;
    std::vector<Event> late_;                          // no room in the queue yet
    uint8_t select_ = 0, subsel_ = 0;
};

} // namespace qv
