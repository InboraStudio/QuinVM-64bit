#include "ac97.h"
#include "../pc.h"
#include <chrono>
#include <cmath>
#include <cstring>

namespace qv {
namespace {
enum : uint16_t { kHalted = 1, kAtLast = 2, kLastDone = 4, kBufferDone = 8, kFifo = 16 };
constexpr size_t kBlock = 240;                         // frames moved at a time: 5 ms
}

Ac97::Ac97(GuestMemory &mem, SoundSystem &sound, std::string output, std::string microphone)
    : PciDevice(0x8086, 0x2415, 0x04, 0x01, 0x00), mem_(mem), sound_(sound), output_(std::move(output)), microphone_(std::move(microphone))
{
    set16(0x2C, 0x8086);
    setBar(0, 256, true);
    setBar(1, 64, true);
    codecReset();
    play_ = std::thread([this] { nameThread("quin-sound"); play(); });
    record_ = std::thread([this] { nameThread("quin-mic"); record(); });
}

Ac97::~Ac97()
{
    { std::lock_guard g(m_); quit_ = true; }
    cv_.notify_all();
    play_.join();
    record_.join();
}

void Ac97::codecReset()
{
    memset(codec_, 0, sizeof codec_);
    codec_[0x02 / 2] = 0x8000;                         // silent until Quin sets a volume
    codec_[0x18 / 2] = 0x8808;
    codec_[0x26 / 2] = 0x000F;                         // all parts ready
    codec_[0x28 / 2] = 0x0001;                         // any sample rate
    codec_[0x2C / 2] = codec_[0x32 / 2] = 48000;
    codec_[0x7C / 2] = 0x5156;
}

// ── the rings ───────────────────────────────────────────────────────────────

void Ac97::fetch(Engine &e)
{
    struct { uint32_t addr; uint16_t len, flags; } d{};
    if (auto *p = mem_.at(uint64_t{e.list} + e.civ * 8u, 8)) memcpy(&d, p, 8);
    e.at = d.addr & ~1u;
    e.left = d.len & 0xFFFE;
    e.flags = d.flags;
}

void Ac97::next(Engine &e)
{
    if (e.flags & 0x8000) e.sr |= kBufferDone;
    if (e.civ == e.lvi) { e.sr |= kHalted | kAtLast | kLastDone; return; }     // out of buffers until Quin adds one
    e.civ = e.piv;
    e.piv = (e.piv + 1) & 31;
    fetch(e);
}

size_t Ac97::move(Engine &e, int16_t *frames, size_t n, bool toGuest)
{
    size_t done = 0;
    for (int guard = 0; done < n && e.runs() && guard < 64; guard++) {
        size_t k = std::min<size_t>(n - done, e.left / 2);
        if (k) {
            if (auto *p = static_cast<uint8_t *>(mem_.at(e.at, k * 4))) toGuest ? memcpy(p, frames + done * 2, k * 4) : memcpy(frames + done * 2, p, k * 4);
            else if (!toGuest) memset(frames + done * 2, 0, k * 4);
            done += k;
            e.at += static_cast<uint32_t>(k * 4);
            e.left = static_cast<uint16_t>(e.left - k * 2);
        }
        if (!e.left) next(e);
    }
    return done;
}

void Ac97::control(Engine &e, uint8_t v)
{
    if (v & 2) { e = Engine{}; e.cr = v & 0x1C; }
    else {
        bool was = e.cr & 1;
        e.cr = v & 0x1F;
        if (!(v & 1)) e.sr |= kHalted;
        else if (!was) {
            e.civ = e.piv;
            e.piv = (e.piv + 1) & 31;
            fetch(e);
            e.sr &= static_cast<uint16_t>(~kHalted);
        }
    }
    cv_.notify_all();
}

// ── registers ───────────────────────────────────────────────────────────────

uint64_t Ac97::barRead(int bar, uint64_t off, int size)
{
    uint8_t b[72] = {};
    std::lock_guard g(m_);
    if (bar == 0) {
        uint64_t v = 0;
        if (off + static_cast<uint64_t>(size) <= sizeof codec_ && size <= 4) memcpy(&v, reinterpret_cast<uint8_t *>(codec_) + off, static_cast<size_t>(size));
        return v;
    }
    for (auto *e : {&in_, &out_}) {
        uint8_t *r = b + (e == &out_ ? 0x10 : 0);
        memcpy(r, &e->list, 4);
        r[4] = e->civ; r[5] = e->lvi;
        memcpy(r + 6, &e->sr, 2);
        memcpy(r + 8, &e->left, 2);
        r[10] = e->piv; r[11] = e->cr;
    }
    memcpy(b + 0x2C, &global_, 4);
    b[0x31] = 1;                                       // the codec is ready
    uint64_t v = 0;
    if (off < 64) memcpy(&v, b + off, static_cast<size_t>(size));
    return v;
}

void Ac97::barWrite(int bar, uint64_t off, int size, uint64_t v)
{
    std::lock_guard g(m_);
    if (bar == 0) {
        if (off == 0) { codecReset(); return; }
        if (size != 2 || off >= sizeof codec_ || (off & 1) || off == 0x26 || off == 0x28 || off >= 0x7C) return;
        if ((off == 0x2C || off == 0x32) && (v < 8000 || v > 48000)) v = 48000;
        codec_[off / 2] = static_cast<uint16_t>(v);
        return;
    }
    if (off == 0x2C) { global_ = static_cast<uint32_t>(v) & ~4u; return; }
    if (off >= 0x20) return;
    Engine &e = off >= 0x10 ? out_ : in_;
    // Some drivers write neighbouring registers at once: take them apart.
    for (uint64_t r = off & 15, end = r + static_cast<uint64_t>(size); r < end;) {
        switch (r) {
        case 0: if (size == 4 && !(e.cr & 1)) e.list = static_cast<uint32_t>(v) & ~7u; return;
        case 5:
            e.lvi = v & 31;
            if ((e.cr & 1) && (e.sr & kHalted)) {      // it had run dry: go on with the new buffer
                e.sr &= static_cast<uint16_t>(~(kHalted | kAtLast));
                e.civ = e.piv;
                e.piv = (e.piv + 1) & 31;
                fetch(e);
                cv_.notify_all();
            }
            break;
        case 6: e.sr &= static_cast<uint16_t>(~(v & (kLastDone | kBufferDone | kFifo))); break;
        case 11: control(e, static_cast<uint8_t>(v)); break;
        }
        r++;
        v >>= 8;
    }
}

// ── the PC's side ───────────────────────────────────────────────────────────

// Quin's volume setting is a share of 63 steps meant as loudness, not as 1.5 dB each: 50% should be half, not silence.
double Ac97::gain(int side) const
{
    int shift = side ? 0 : 8;
    uint16_t master = codec_[1], pcm = codec_[0x18 / 2];
    if ((master | pcm) & 0x8000) return 0;
    return (63 - ((master >> shift) & 63)) / 63.0 * std::pow(10, (8 - ((pcm >> shift) & 31)) * 1.5 / 20);
}

void Ac97::play()
{
    using namespace std::chrono;
    std::unique_ptr<SoundStream> dev;
    uint32_t rate = 0;
    double now[2] = {0, 0};
    int16_t f[kBlock * 2];
    std::unique_lock g(m_);
    while (!quit_) {
        if (!out_.runs()) {
            // Kept open for a moment, because a click sound is often followed by another; then the PC may rest.
            if (!dev) cv_.wait(g, [this] { return quit_ || out_.runs(); });
            else if (!cv_.wait_for(g, seconds(3), [this] { return quit_ || out_.runs(); })) { g.unlock(); dev.reset(); g.lock(); }
            continue;
        }
        if (uint32_t r = codec_[0x2C / 2]; !dev || r != rate) {
            rate = r;
            g.unlock();
            dev.reset();
            if (!(dev = sound_.open(output_, false, rate))) dev = SoundSystem::silent()->open({}, false, rate);
            g.lock();
            now[0] = gain(0); now[1] = gain(1);
            continue;                                  // Quin may have changed its mind meanwhile
        }
        size_t n = move(out_, f, kBlock, false);
        double to[2] = {gain(0), gain(1)};
        g.unlock();
        if (to[0] != 1 || to[1] != 1 || now[0] != 1 || now[1] != 1)
            for (size_t i = 0; i < n * 2; i++) {       // a change of volume is spread over the block: no click
                double k = now[i & 1] + (to[i & 1] - now[i & 1]) * static_cast<double>(i / 2 + 1) / static_cast<double>(n);
                f[i] = static_cast<int16_t>(std::lrint(std::clamp(f[i] * k, -32768.0, 32767.0)));
            }
        now[0] = to[0]; now[1] = to[1];
        if (n && !dev->write(f, n)) dev.reset();       // unplugged: opened again, by then on another device
        g.lock();
    }
}

void Ac97::record()
{
    std::unique_ptr<SoundStream> dev;
    uint32_t rate = 0;
    int16_t f[kBlock * 2];
    std::unique_lock g(m_);
    while (!quit_) {
        if (!(in_.cr & 1)) {                           // the microphone is only ever open while Quin records
            g.unlock();
            dev.reset();
            g.lock();
            cv_.wait(g, [this] { return quit_ || (in_.cr & 1); });
            continue;
        }
        if (uint32_t r = codec_[0x32 / 2]; !dev || r != rate) {
            rate = r;
            g.unlock();
            dev.reset();
            if (!(dev = sound_.open(microphone_, true, rate))) dev = SoundSystem::silent()->open({}, true, rate);
            g.lock();
            continue;
        }
        g.unlock();
        bool ok = dev->read(f, kBlock);
        if (!ok) dev.reset();
        g.lock();
        if (ok) move(in_, f, kBlock, true);            // what does not fit is lost, as with a real card
    }
}

} // namespace qv
