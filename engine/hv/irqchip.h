// irqchip.h -- the I/O APIC, the two old interrupt controllers and the timer chip, for hypervisors that only bring each
// processor's own APIC: Windows, and KVM when QUINVM_OWN_CHIPS is set, which is how this is tested on Linux.
#pragma once
#include "../state.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>

namespace qv {

class IrqChip {
public:
    static constexpr uint64_t kAddress = 0xFEC00000;
    struct Message { uint8_t vector, mode, target; bool logical, level; };     // mode as in the APIC: 0 fixed, 1 lowest priority, 4 NMI

    // deliver: a message for the processors' APICs. old: the old controllers have something for processor 0, see take().
    // Both are called without any lock held, from any thread.
    IrqChip(std::function<void(const Message &)> deliver, std::function<void()> old);
    ~IrqChip();

    void irq(int gsi, bool level);
    void eoi(uint8_t vector);                          // a processor is done with a level interrupt
    bool mmio(uint64_t addr, int size, bool write, void *data);
    bool pio(uint16_t port, int size, bool write, void *data);
    bool waiting() const { return waiting_; }          // the old controllers want processor 0
    int take();                                        // which vector; it counts as delivered. -1: none any more
    void hold(bool on);                                // the timer stands still while the machine does
    void state(Archive &a);

private:
    using Clock = std::chrono::steady_clock;
    static constexpr int kPins = 24;
    static constexpr uint64_t kMasked = 1 << 16, kLevel = 1 << 15, kRemote = 1 << 14, kLogical = 1 << 11;

    struct Old {                                       // an 8259A
        uint8_t irr = 0, isr = 0, imr = 0xFF, line = 0, base = 0, levels = 0, step = 0, priority = 0;
        bool readIsr = false, autoEoi = false, four = false;
        int next() const;
        void set(int n, bool level);
        void command(uint8_t v);
        void data(uint8_t v);
        int ack();
    };
    struct Counter {                                   // one of the 8254's three
        uint32_t count = 0x10000;
        int64_t start = 0;                             // on the timer's own clock, in ns
        uint8_t mode = 3, access = 3, low = 0;
        bool gate = true, haveLow = false, readHigh = false, latched = false, latchedHigh = false;
        uint16_t latch = 0;
    };

    int64_t now() const { return held_ ? stood_ : std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count() - shift_; }
    uint64_t ticks(const Counter &c) const;
    uint16_t value(const Counter &c) const;
    bool out(const Counter &c) const;
    void counterWrite(int n, uint8_t v);
    uint8_t counterRead(int n);
    void timer();

    // With the lock held: what has to be sent goes into `send`, and flush() sends it without the lock.
    void pin(int n, bool level, std::vector<Message> &send);
    void fire(int n, std::vector<Message> &send);
    void old();
    void set(int gsi, bool level, std::vector<Message> &send);
    uint32_t reg(uint32_t i) const;
    void setReg(uint32_t i, uint32_t v, std::vector<Message> &send);

    std::function<void(const Message &)> deliver_;
    std::function<void()> old_;
    std::mutex m_;
    uint32_t select_ = 0, id_ = 0, lines_ = 0;         // lines_: which pins are high
    uint64_t route_[kPins];
    Old pic_[2];
    Counter pit_[3];
    uint8_t port61_ = 0;
    std::atomic<bool> waiting_{false};

    std::condition_variable cv_;
    bool quit_ = false, held_ = false;
    int64_t shift_ = 0, stood_ = 0;
    uint32_t epoch_ = 0;                               // counter 0 was set anew
    std::thread thread_;
};

} // namespace qv
