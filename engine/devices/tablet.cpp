#include "tablet.h"
#include <algorithm>
#include <cstring>

namespace qv {

uint8_t Tablet::configRead(uint32_t off)
{
    std::vector<uint8_t> d;
    auto bit = [&](int b) { if (d.size() <= static_cast<size_t>(b / 8)) d.resize(static_cast<size_t>(b / 8) + 1); d[static_cast<size_t>(b / 8)] |= static_cast<uint8_t>(1 << (b % 8)); };
    switch (select_) {
    case 1: for (char c : std::string("QuinVM Tablet")) d.push_back(static_cast<uint8_t>(c)); break;
    case 3: d = {6, 0, 0x27, 0x06, 1, 0, 0, 0}; break;
    case 0x11:
        if (subsel_ == 1) for (int b = Left; b <= Extra; b++) bit(b);
        else if (subsel_ == 2) bit(8);
        else if (subsel_ == 3) { bit(0); bit(1); }
        break;
    case 0x12: if (subsel_ < 2) { d.assign(20, 0); d[4] = 0xFF; d[5] = 0x7F; } break;
    }
    if (off == 0) return select_;
    if (off == 1) return subsel_;
    if (off == 2) return static_cast<uint8_t>(d.size());
    return off >= 8 && off - 8 < d.size() ? d[off - 8] : 0;
}

void Tablet::configWrite(uint32_t off, uint8_t v)
{
    if (off == 0) select_ = v;
    else if (off == 1) subsel_ = v;
}

void Tablet::onReset() { std::lock_guard g(m_); late_.clear(); }

void Tablet::notify(int queue)
{
    std::lock_guard g(m_);
    if (queue == 0) { flushLocked(); return; }
    Chain c;
    while (queues_[1].pop(mem_, c)) queues_[1].push(mem_, c.head, 0);
}

void Tablet::flushLocked()
{
    size_t n = 0;
    Chain c;
    while (n < late_.size() && queues_[0].pop(mem_, c)) {
        auto w = static_cast<uint32_t>(copyIn(c.in, &late_[n++], sizeof(Event)));
        queues_[0].push(mem_, c.head, w);
    }
    late_.erase(late_.begin(), late_.begin() + static_cast<long>(n));
}

void Tablet::send(std::initializer_list<Event> e)
{
    std::lock_guard g(m_);
    if (!ready()) return;
    // While the guest is behind, only the newest position matters.
    if (e.begin()->type == 3 && late_.size() >= 3) {
        auto p = late_.end() - 3;
        if (p[0].type == 3 && p[1].type == 3 && p[2].type == 0) late_.erase(p, late_.end());
    }
    if (late_.size() > 4096) return;
    late_.insert(late_.end(), e);
    flushLocked();
}

void Tablet::move(double x, double y)
{
    auto f = [](double v) { return static_cast<uint32_t>(std::clamp(v, 0.0, 1.0) * 32767.0 + 0.5); };
    send({{3, 0, f(x)}, {3, 1, f(y)}, {0, 0, 0}});
}

void Tablet::button(int code, bool down) { send({{1, static_cast<uint16_t>(code), down}, {0, 0, 0}}); }
void Tablet::wheel(int steps) { send({{2, 8, static_cast<uint32_t>(steps)}, {0, 0, 0}}); }

} // namespace qv
