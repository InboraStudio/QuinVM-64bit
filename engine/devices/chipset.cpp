#include "chipset.h"
#include <ctime>

namespace qv {

// ── serial port ─────────────────────────────────────────────────────────────

uint8_t Serial::read(int reg)
{
    std::lock_guard g(m_);
    switch (reg) {
    case 0:
        if (lcr_ & 0x80) return dll_;
        if (in_.empty()) return 0;
        { uint8_t v = in_.front(); in_.pop_front(); return v; }
    case 1: return lcr_ & 0x80 ? dlh_ : ier_;
    case 2: return fifo_ ? 0xC1 : 0x01;
    case 3: return lcr_;
    case 4: return mcr_;
    case 5: return static_cast<uint8_t>(0x60 | !in_.empty());      // always ready to send
    case 6: return 0xB0;
    default: return scratch_;
    }
}

void Serial::write(int reg, uint8_t v)
{
    std::unique_lock g(m_);
    switch (reg) {
    case 0:
        if (lcr_ & 0x80) { dll_ = v; return; }
        line_.push_back(static_cast<char>(v));
        if (v == '\n' || line_.size() > 4096) {
            std::string l;
            l.swap(line_);
            if (onOutput) onOutput(l.data(), l.size());
        }
        return;
    case 1: (lcr_ & 0x80 ? dlh_ : ier_) = v; return;
    case 2: fifo_ = v & 1; if (v & 2) in_.clear(); return;
    case 3: lcr_ = v; return;
    case 4: mcr_ = v; return;
    case 7: scratch_ = v; return;
    }
}

void Serial::input(const std::string &s)
{
    std::lock_guard g(m_);
    in_.insert(in_.end(), s.begin(), s.end());
}

// ── keyboard controller ─────────────────────────────────────────────────────

// Linux key code -> PC scan code. 1 to 88 are the scan codes themselves; the rest need the 0xE0 prefix.
int scancode(int k)
{
    if (k >= 1 && k <= 83) return k;
    switch (k) {
    case 86: case 87: case 88: return k;
    case 89: return 0x73;                              // Japanese \ _
    case 92: return 0x79; case 93: return 0x70; case 94: return 0x7B; case 124: return 0x7D;
    case 96: return 0xE01C; case 97: return 0xE01D; case 98: return 0xE035; case 99: return 0xE037; case 100: return 0xE038;
    case 102: return 0xE047; case 103: return 0xE048; case 104: return 0xE049; case 105: return 0xE04B; case 106: return 0xE04D;
    case 107: return 0xE04F; case 108: return 0xE050; case 109: return 0xE051; case 110: return 0xE052; case 111: return 0xE053;
    case 113: return 0xE020; case 114: return 0xE02E; case 115: return 0xE030; case 116: return 0xE05E;
    case 125: return 0xE05B; case 126: return 0xE05C; case 127: return 0xE05D;
    case 140: return 0xE021; case 142: return 0xE05F;
    case 158: return 0xE06A; case 159: return 0xE069; case 163: return 0xE019; case 164: return 0xE022;
    case 165: return 0xE010; case 166: return 0xE024; case 172: return 0xE032; case 217: return 0xE065;
    }
    return 0;
}

void Keyboard::raise()                                 // m_ held
{
    bool k = !out_.empty() && !out_.front().mouse && (config_ & 1), m = !out_.empty() && out_.front().mouse && (config_ & 2);
    if (!irq) return;
    // Quin routes these as edges: down first, so each byte is a new one.
    irq(1, false);
    irq(12, false);
    if (k) irq(1, true);
    if (m) irq(12, true);
}

void Keyboard::push(uint8_t v, bool mouse)
{
    if (out_.size() > 256) return;
    out_.push_back({v, mouse});
    if (out_.size() == 1) raise();
}

void Keyboard::key(int evdev, bool down)
{
    int sc = scancode(evdev);
    if (evdev == 119) {                                // Pause sends its whole sequence at once
        if (!down) return;
        std::lock_guard g(m_);
        for (uint8_t b : {0xE1, 0x1D, 0x45, 0xE1, 0x9D, 0xC5}) push(b, false);
        return;
    }
    if (!sc) return;
    std::lock_guard g(m_);
    if (sc > 0xFF) push(0xE0, false);
    push(static_cast<uint8_t>((sc & 0x7F) | (down ? 0 : 0x80)), false);
}

uint8_t Keyboard::read(uint16_t port)
{
    std::lock_guard g(m_);
    if (port == 0x64) {
        uint8_t s = 0x14;
        if (!out_.empty()) s |= out_.front().mouse ? 0x21 : 0x01;
        return s;
    }
    if (out_.empty()) return last_;
    last_ = out_.front().v;
    out_.pop_front();
    raise();
    return last_;
}

void Keyboard::write(uint16_t port, uint8_t v)
{
    std::unique_lock g(m_);
    if (port == 0x64) {
        command_ = 0;
        switch (v) {
        case 0x20: push(config_, false); break;
        case 0x60: case 0xD1: case 0xD2: case 0xD3: case 0xD4: command_ = v; break;
        case 0xAA: push(0x55, false); break;
        case 0xA9: case 0xAB: push(0, false); break;
        case 0xA7: config_ |= 0x20; break;
        case 0xA8: config_ &= 0xDF; break;
        case 0xAD: config_ |= 0x10; break;
        case 0xAE: config_ &= 0xEF; break;
        case 0xFE: g.unlock(); if (reset) reset(); break;
        }
        return;
    }
    uint8_t c = command_;
    command_ = 0;
    switch (c) {
    case 0x60: config_ = v; raise(); return;
    case 0xD1: if (!(v & 1)) { g.unlock(); if (reset) reset(); } return;
    case 0xD2: push(v, false); return;
    case 0xD3: push(v, true); return;
    case 0xD4:                                         // to the mouse
        push(0xFA, true);
        if (mouseArg_) { mouseArg_ = 0; return; }
        if (v == 0xF3 || v == 0xE8) mouseArg_ = 1;
        else if (v == 0xF2) push(0, true);
        else if (v == 0xE9) { push(0, true); push(2, true); push(100, true); }
        else if (v == 0xFF) { push(0xAA, true); push(0, true); }
        return;
    }
    push(0xFA, false);                                 // to the keyboard
    if (kbdArg_) { kbdArg_ = 0; return; }
    if (v == 0xED || v == 0xF0 || v == 0xF3) kbdArg_ = 1;
    else if (v == 0xF2) { push(0xAB, false); push(0x41, false); }
    else if (v == 0xFF) push(0xAA, false);
}

// ── clock ───────────────────────────────────────────────────────────────────

uint8_t Rtc::read()
{
    time_t now = time(nullptr);
    tm t{};
#ifdef _WIN32
    gmtime_s(&t, &now);
#else
    gmtime_r(&now, &t);
#endif
    auto bcd = [](int v) { return static_cast<uint8_t>(v / 10 * 16 + v % 10); };
    switch (reg_) {
    case 0x00: return bcd(t.tm_sec);
    case 0x02: return bcd(t.tm_min);
    case 0x04: return bcd(t.tm_hour);
    case 0x06: return bcd(t.tm_wday + 1);
    case 0x07: return bcd(t.tm_mday);
    case 0x08: return bcd(t.tm_mon + 1);
    case 0x09: return bcd(t.tm_year % 100);
    case 0x32: return bcd(19 + t.tm_year / 100);
    case 0x0A: return 0x26;
    case 0x0B: return 0x02;                            // 24 hours, BCD
    case 0x0C: return 0;
    case 0x0D: return 0x80;
    default: return ram_[reg_];
    }
}

// ── fw_cfg ──────────────────────────────────────────────────────────────────

void FwCfg::add(const std::string &name, const std::string &data)
{
    std::lock_guard g(m_);
    files_.emplace_back(name.substr(0, 55), data);
}

void FwCfg::select(uint16_t key)
{
    std::lock_guard g(m_);
    auto be = [&](uint32_t v, int n) { while (n--) cur_.push_back(static_cast<char>(v >> (8 * n))); };
    cur_.clear();
    at_ = 0;
    if (key == 0) cur_ = "QEMU";
    else if (key == 1) cur_ = std::string("\1\0\0\0", 4);
    else if (key == 0x19) {
        be(static_cast<uint32_t>(files_.size()), 4);
        for (size_t i = 0; i < files_.size(); i++) {
            be(static_cast<uint32_t>(files_[i].second.size()), 4);
            be(static_cast<uint32_t>(0x20 + i), 2);
            be(0, 2);
            std::string n = files_[i].first;
            n.resize(56);
            cur_ += n;
        }
    } else if (key >= 0x20 && key - 0x20u < files_.size()) cur_ = files_[key - 0x20u].second;
}

uint8_t FwCfg::read()
{
    std::lock_guard g(m_);
    return at_ < cur_.size() ? static_cast<uint8_t>(cur_[at_++]) : 0;
}

} // namespace qv
