#include "irqchip.h"
#include "../wait.h"

namespace qv {

namespace {
constexpr int64_t kHz = 1193182, kSecond = 1000000000;
}

IrqChip::IrqChip(std::function<void(const Message &)> deliver, std::function<void()> old) : deliver_(std::move(deliver)), old_(std::move(old))
{
    for (auto &r : route_) r = kMasked;
    pit_[2].gate = false;
    thread_ = std::thread([this] { timer(); });
}

IrqChip::~IrqChip()
{
    { std::lock_guard g(m_); quit_ = true; }
    cv_.notify_all();
    thread_.join();
}

// ── the old controllers ─────────────────────────────────────────────────────

int IrqChip::Old::next() const
{
    for (int k = 0; k < 8; k++) {
        int n = (priority + k) & 7;
        if (isr >> n & 1) return -1;                   // one that is at least as urgent is being dealt with
        if ((irr & ~imr) >> n & 1) return n;
    }
    return -1;
}

void IrqChip::Old::set(int n, bool level)
{
    auto bit = static_cast<uint8_t>(1 << n);
    bool was = line & bit;
    line = static_cast<uint8_t>(level ? line | bit : line & ~bit);
    if (levels & bit) irr = static_cast<uint8_t>(level ? irr | bit : irr & ~bit);
    else if (level && !was) irr |= bit;
    else if (!level) irr = static_cast<uint8_t>(irr & ~bit);
}

int IrqChip::Old::ack()
{
    int n = next();
    if (n < 0) return -1;
    auto bit = static_cast<uint8_t>(1 << n);
    if (!(levels & bit)) irr = static_cast<uint8_t>(irr & ~bit);
    if (!autoEoi) isr |= bit;
    return n;
}

void IrqChip::Old::command(uint8_t v)
{
    if (v & 0x10) {                                    // set up anew
        irr = isr = 0;
        imr = 0;
        priority = 0;
        readIsr = autoEoi = false;
        four = v & 1;
        step = 1;
    } else if (v & 8) {
        if (v & 2) readIsr = v & 1;
    } else {
        int op = v >> 5;
        int n = v & 7;
        if (op == 1 || op == 5) {                      // done with the most urgent one
            n = -1;
            for (int k = 0; k < 8 && n < 0; k++) if (isr >> ((priority + k) & 7) & 1) n = (priority + k) & 7;
            if (n < 0) return;
        }
        if (op & 1) isr = static_cast<uint8_t>(isr & ~(1 << n));
        if (op >= 5) priority = static_cast<uint8_t>((n + 1) & 7);
    }
}

void IrqChip::Old::data(uint8_t v)
{
    switch (step) {
    case 0: imr = v; break;
    case 1: base = v & 0xF8; step = 2; break;
    case 2: step = four ? 3 : 0; break;
    default: autoEoi = v & 2; step = 0; break;
    }
}

// Has processor 0 something to do?
void IrqChip::old()
{
    pic_[0].set(2, pic_[1].next() >= 0);
    waiting_ = pic_[0].next() >= 0;
}

int IrqChip::take()
{
    std::lock_guard g(m_);
    int n = pic_[0].ack();
    if (n < 0) { waiting_ = false; return -1; }
    int v = pic_[0].base + n;
    if (n == 2) { int s = pic_[1].ack(); v = pic_[1].base + (s < 0 ? 7 : s); }
    old();
    return v;
}

// ── the I/O APIC ────────────────────────────────────────────────────────────

void IrqChip::fire(int n, std::vector<Message> &send)
{
    auto &r = route_[n];
    if (r & kMasked) return;
    if (r & kLevel) { if (r & kRemote) return; r |= kRemote; }
    send.push_back({static_cast<uint8_t>(r), static_cast<uint8_t>(r >> 8 & 7), static_cast<uint8_t>(r >> 56), (r & kLogical) != 0, (r & kLevel) != 0});
}

void IrqChip::pin(int n, bool level, std::vector<Message> &send)
{
    uint32_t bit = 1u << n;
    bool was = lines_ & bit;
    lines_ = level ? lines_ | bit : lines_ & ~bit;
    if (level && (!was || (route_[n] & kLevel))) fire(n, send);
}

// As on a PC: 0 to 15 reach both, and the timer arrives on the I/O APIC's pin 2.
void IrqChip::set(int gsi, bool level, std::vector<Message> &send)
{
    if (gsi < 0 || gsi >= kPins || gsi == 2) return;
    if (gsi < 16) { pic_[gsi >> 3].set(gsi & 7, level); old(); }
    pin(gsi == 0 ? 2 : gsi, level, send);
}

void IrqChip::irq(int gsi, bool level)
{
    std::vector<Message> send;
    { std::lock_guard g(m_); set(gsi, level, send); }
    for (auto &s : send) deliver_(s);
    if (waiting_) old_();
}

void IrqChip::eoi(uint8_t vector)
{
    std::vector<Message> send;
    {
        std::lock_guard g(m_);
        for (int n = 0; n < kPins; n++) {
            if ((route_[n] & (kLevel | kRemote | 0xFF)) != (kLevel | kRemote | vector)) continue;
            route_[n] &= ~kRemote;
            if (lines_ >> n & 1) fire(n, send);        // it still wants something
        }
    }
    for (auto &s : send) deliver_(s);
}

uint32_t IrqChip::reg(uint32_t i) const
{
    if (i == 0 || i == 2) return id_ << 24;
    if (i == 1) return 0x11 | (kPins - 1) << 16;
    if (i >= 16 && i < 16 + 2 * kPins) return static_cast<uint32_t>(route_[(i - 16) / 2] >> (i & 1 ? 32 : 0));
    return 0;
}

void IrqChip::setReg(uint32_t i, uint32_t v, std::vector<Message> &send)
{
    if (i == 0) id_ = v >> 24 & 15;
    if (i < 16 || i >= 16 + 2 * kPins) return;
    int n = static_cast<int>(i - 16) / 2;
    auto &r = route_[n];
    if (i & 1) { r = (r & 0xFFFFFFFF) | static_cast<uint64_t>(v) << 32; return; }
    r = (r & ~0xFFFFFFFFull) | (r & kRemote) | (v & 0x1AFFF);
    if (!(r & kLevel)) r &= ~kRemote;
    else if (lines_ >> n & 1) fire(n, send);
}

bool IrqChip::mmio(uint64_t addr, int size, bool write, void *data)
{
    if (addr < kAddress || addr >= kAddress + 0x1000) return false;
    std::vector<Message> send;
    uint32_t v = 0;
    auto n = static_cast<size_t>(size < 4 ? size : 4);
    {
        std::lock_guard g(m_);
        uint64_t o = addr - kAddress;
        if (write) {
            memcpy(&v, data, n);
            if (o == 0) select_ = v & 0xFF;
            else if (o == 0x10) setReg(select_, v, send);
        } else {
            v = o == 0 ? select_ : o == 0x10 ? reg(select_) : 0;
            memset(data, 0, static_cast<size_t>(size));
            memcpy(data, &v, n);
        }
    }
    for (auto &s : send) deliver_(s);
    return true;
}

// ── the timer ───────────────────────────────────────────────────────────────

uint64_t IrqChip::ticks(const Counter &c) const
{
    int64_t d = now() - c.start;
    return d <= 0 ? 0 : static_cast<uint64_t>(d / kSecond * kHz + d % kSecond * kHz / kSecond);
}

uint16_t IrqChip::value(const Counter &c) const
{
    uint64_t t = ticks(c);
    if (c.mode == 2) return static_cast<uint16_t>(c.count - t % c.count);
    if (c.mode == 3) return static_cast<uint16_t>(c.count - 2 * t % c.count);
    return static_cast<uint16_t>(c.count - t);
}

bool IrqChip::out(const Counter &c) const
{
    uint64_t t = ticks(c);
    if (c.mode == 2) return t % c.count != c.count - 1;
    if (c.mode == 3) return t % c.count < (c.count + 1) / 2;
    if (c.mode == 4 || c.mode == 5) return t != c.count;
    return t >= c.count;
}

void IrqChip::counterWrite(int n, uint8_t v)
{
    auto &c = pit_[n];
    if (c.access == 3 && !c.haveLow) { c.low = v; c.haveLow = true; return; }
    uint32_t x = c.access == 1 ? v : c.access == 2 ? static_cast<uint32_t>(v) << 8 : c.low | static_cast<uint32_t>(v) << 8;
    c.haveLow = false;
    c.count = x ? x : 0x10000;
    if (c.count == 1 && (c.mode == 2 || c.mode == 3)) c.count = 2;
    c.start = now();
    if (n == 0) { epoch_++; cv_.notify_all(); }
}

uint8_t IrqChip::counterRead(int n)
{
    auto &c = pit_[n];
    uint16_t v = c.latched ? c.latch : value(c);
    bool high = c.access == 2 || (c.access == 3 && c.readHigh);
    if (c.access == 3) c.readHigh = !c.readHigh;
    if (c.latched && (c.access != 3 || high)) c.latched = false;
    return static_cast<uint8_t>(high ? v >> 8 : v);
}

bool IrqChip::pio(uint16_t port, int size, bool write, void *data)
{
    auto *b = static_cast<uint8_t *>(data);
    uint8_t v = 0;
    {
        std::lock_guard g(m_);
        switch (port) {
        case 0x20: case 0xA0: { auto &p = pic_[port >> 7]; if (write) p.command(*b); else v = p.readIsr ? p.isr : p.irr; break; }
        case 0x21: case 0xA1: { auto &p = pic_[port >> 7]; if (write) p.data(*b); else v = p.imr; break; }
        case 0x4D0: case 0x4D1: { auto &p = pic_[port & 1]; if (write) p.levels = static_cast<uint8_t>(*b & (port & 1 ? 0xDE : 0xF8)); else v = p.levels; break; }
        case 0x40: case 0x41: case 0x42: if (write) counterWrite(port & 3, *b); else v = counterRead(port & 3); break;
        case 0x43: {
            if (!write) { v = 0xFF; break; }
            int n = *b >> 6;
            if (n == 3) {                              // look at several at once
                for (int i = 0; i < 3; i++) if (*b >> (i + 1) & 1 && !(*b & 0x20) && !pit_[i].latched) { pit_[i].latch = value(pit_[i]); pit_[i].latched = true; }
                break;
            }
            auto &c = pit_[n];
            int access = *b >> 4 & 3;
            if (!access) { if (!c.latched) { c.latch = value(c); c.latched = true; } break; }
            int mode = *b >> 1 & 7;
            c.access = static_cast<uint8_t>(access);
            c.mode = static_cast<uint8_t>(mode > 5 ? mode - 4 : mode);
            c.haveLow = c.readHigh = c.latched = false;
            if (n == 0) { epoch_++; cv_.notify_all(); }
            break;
        }
        case 0x61: {
            auto &c = pit_[2];
            if (write) {
                bool on = *b & 1;
                if (on && !c.gate) c.start = now();
                c.gate = on;
                port61_ = *b & 3;
            } else v = static_cast<uint8_t>(port61_ | (c.gate && out(c) ? 0x20 : 0) | (now() / 15085 & 1) << 4);
            break;
        }
        default: return false;
        }
        old();
    }
    if (!write) { memset(data, 0xFF, static_cast<size_t>(size)); *b = v; }
    if (waiting_) old_();
    return true;
}

void IrqChip::timer()
{
    PreciseWait wait;
    std::unique_lock g(m_);
    int64_t next = 0;
    uint32_t seen = epoch_ - 1;
    while (!quit_) {
        auto &c = pit_[0];
        bool runs = !held_ && (c.mode == 2 || c.mode == 3 || c.mode == 0) && !c.haveLow && c.start;
        int64_t period = static_cast<int64_t>(c.count) * kSecond / kHz;
        if (seen != epoch_) { seen = epoch_; next = c.start + period; }
        if (!runs || !next) { cv_.wait(g); continue; }
        int64_t left = next - now();
        if (left > 0) {                                // rarely set anew, so this sleeps through a change of at most 50 ms
            int64_t part = std::min<int64_t>(left, 50000000);
            g.unlock();
            wait.sleep(part);
            g.lock();
            continue;
        }
        // A tick that is late is dropped: Quin's clock follows the processor's counter.
        if (c.mode == 0) next = 0;
        else { next += period; if (next < now()) next = now() + period; }
        std::vector<Message> send;
        set(0, false, send);
        set(0, true, send);
        g.unlock();
        for (auto &s : send) deliver_(s);
        if (waiting_) old_();
        g.lock();
    }
}

void IrqChip::hold(bool on)
{
    std::lock_guard g(m_);
    if (on == held_) return;
    if (on) stood_ = now();
    held_ = on;
    if (!on) shift_ += now() - stood_;
    cv_.notify_all();
}

void IrqChip::state(Archive &a)
{
    std::lock_guard g(m_);
    a.mark("chips");
    a & select_ & id_ & lines_ & route_ & pic_ & port61_;
    int64_t t = now();
    int64_t was = t;
    a & was;
    for (auto &c : pit_) {
        a & c;
        a.check(c.count >= 1 && c.count <= 0x10000 && c.mode <= 5 && c.access <= 3);
        if (a.loading) { if (a.bad) c = {}; else if (c.start) c.start += t - was; }
    }
    for (auto &p : pic_) { p.priority &= 7; p.step &= 3; }
    if (a.loading) { epoch_++; old(); cv_.notify_all(); }
}

} // namespace qv
