#include "console.h"

namespace qv {

Console::Console(GuestMemory &mem, Link &link) : VirtioDevice(3, 0x07, 0x80, {64, 64}, mem), link_(link)
{
    link_.reset();
    link_.attach([this] { flush(); });
}

Console::~Console()
{
    link_.attach({});
    link_.reset();
}

void Console::onReset() { { std::lock_guard g(q_); for (auto &q : queues_) q.enabled = false; late_.clear(); } link_.reset(); }

void Console::notify(int queue)
{
    if (queue == 0) { flush(); return; }
    std::lock_guard one(feed_);                        // what comes in stays in order
    for (int n = 0; n < 256; n++) {
        std::string b;
        {
            std::lock_guard g(q_);
            Chain c;
            if (!ready() || !queues_[1].pop(mem_, c)) return;
            size_t size = 0;
            for (auto &i : c.out) size += i.iov_len;
            b.resize(std::min<size_t>(size, 1 << 20));
            copyOut(c.out, b.data(), b.size());
            queues_[1].push(mem_, c.head, 0);
        }
        link_.feed(b.data(), b.size());
    }
}

// Quin looks at the ring by itself, so there is no interrupt to raise.
void Console::flush()
{
    std::lock_guard g(q_);
    if (!ready() || held_) return;
    char b[16384];
    Chain c;
    for (;;) {
        if (late_.empty()) {
            size_t n = link_.take(b, sizeof b);
            if (!n) return;
            late_.assign(b, n);
        }
        if (!queues_[0].pop(mem_, c)) return;          // Quin rings when it has made room
        size_t k = copyIn(c.in, late_.data(), late_.size());
        queues_[0].push(mem_, c.head, static_cast<uint32_t>(k));
        late_.erase(0, k);
    }
}

void Console::hold(bool on)
{
    { std::lock_guard g(q_); held_ = on; }
    if (!on) flush();
}

void Console::state(Archive &a)
{
    VirtioDevice::state(a);
    { std::lock_guard g(q_); a & late_; }
    link_.state(a);
}

} // namespace qv
