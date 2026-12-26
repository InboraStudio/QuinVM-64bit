// chipset.h -- the small parts of a PC that Quin talks to through I/O ports.
#pragma once
#include "../state.h"
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace qv {

int scancode(int evdev);                               // a Linux key as the PC keyboard sends it; 0xE0xx: with the prefix

// COM1: Quin writes its log here.
class Serial {
public:
    std::function<void(const char *, size_t)> onOutput;    // a line at a time
    uint8_t read(int reg);
    void write(int reg, uint8_t v);
    void input(const std::string &s);
    void state(Archive &a) { std::lock_guard g(m_); a & line_ & in_ & ier_ & lcr_ & mcr_ & scratch_ & dll_ & dlh_ & fifo_; }
private:
    std::mutex m_;
    std::string line_;
    std::deque<uint8_t> in_;
    uint8_t ier_ = 0, lcr_ = 0, mcr_ = 0, scratch_ = 0, dll_ = 1, dlh_ = 0;
    bool fifo_ = false;
};

// The keyboard controller, with a PS/2 keyboard and a PS/2 mouse that only answers its setup (Quin uses the tablet).
class Keyboard {
public:
    std::function<void(int irq, bool level)> irq;
    std::function<void()> reset;
    void key(int evdev, bool down);                    // Linux key codes, also on Windows
    uint8_t read(uint16_t port);
    void write(uint16_t port, uint8_t v);
    void state(Archive &a) { std::lock_guard g(m_); a & out_ & config_ & command_ & last_ & mouseArg_ & kbdArg_; }
private:
    struct Byte { uint8_t v; bool mouse; };
    void push(uint8_t v, bool mouse);
    void raise();
    std::mutex m_;
    std::deque<Byte> out_;
    uint8_t config_ = 0x45, command_ = 0, last_ = 0;
    int mouseArg_ = 0, kbdArg_ = 0;
};

// The battery-backed clock, in UTC.
class Rtc {
public:
    uint8_t read();
    void select(uint8_t r) { reg_ = r & 0x7F; }
    void write(uint8_t v) { if (reg_ > 0x0D) ram_[reg_] = v; }
    void state(Archive &a) { a & reg_ & ram_; reg_ &= 0x7F; }
private:
    uint8_t reg_ = 0, ram_[128] = {};
};

// Files the PC hands to Quin (names of sound cards, for one), in the form QEMU has for it.
class FwCfg {
public:
    void add(const std::string &name, const std::string &data);
    void select(uint16_t key);
    uint8_t read();
    void state(Archive &a)
    {
        std::lock_guard g(m_);
        size_t n = a.count(files_.size(), 1);
        if (a.loading) files_.resize(n);
        for (auto &f : files_) a & f.first & f.second;
        a & cur_ & at_;
    }
private:
    std::mutex m_;
    std::vector<std::pair<std::string, std::string>> files_;
    std::string cur_;
    size_t at_ = 0;
};

} // namespace qv
