#include "virtio.h"
#include <algorithm>
#include <cstring>

namespace qv {
namespace {
struct Desc { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct UsedElem { uint32_t id, len; };
}

size_t copyOut(const IoVec &from, void *to, size_t n, size_t skip)
{
    if (!n) return 0;
    size_t done = 0;
    for (auto &i : from) {
        if (skip >= i.iov_len) { skip -= i.iov_len; continue; }
        size_t k = std::min(n - done, i.iov_len - skip);
        memcpy(static_cast<char *>(to) + done, static_cast<char *>(i.iov_base) + skip, k);
        done += k;
        skip = 0;
        if (done == n) break;
    }
    return done;
}

size_t copyIn(const IoVec &to, const void *from, size_t n, size_t skip)
{
    size_t done = 0;
    for (auto &i : to) {
        if (skip >= i.iov_len) { skip -= i.iov_len; continue; }
        size_t k = std::min(n - done, i.iov_len - skip);
        memcpy(static_cast<char *>(i.iov_base) + skip, static_cast<const char *>(from) + done, k);
        done += k;
        skip = 0;
        if (done == n) break;
    }
    return done;
}

bool VirtQueue::pop(GuestMemory &mem, Chain &c)
{
    if (!enabled || broken || !size) return false;
    auto *idx = mem.ptr<uint16_t>(avail + 2);
    if (!idx) { broken = true; return false; }
    if (__atomic_load_n(idx, __ATOMIC_ACQUIRE) == lastAvail_) return false;
    auto *slot = mem.ptr<uint16_t>(avail + 4 + 2ull * (lastAvail_ % size));
    if (!slot) { broken = true; return false; }
    c.head = *slot;
    c.out.clear();
    c.in.clear();
    uint16_t i = c.head;
    for (int guard = 0;; guard++) {
        if (i >= size || guard >= size) { broken = true; return false; }
        auto *dp = mem.ptr<Desc>(desc + 16ull * i);
        if (!dp) { broken = true; return false; }
        Desc d = *dp;                                  // once: the guest could change it under us
        if (d.flags & 4) { broken = true; return false; }      // indirect tables are not offered
        if (d.len) {
            void *p = mem.at(d.addr, d.len);
            if (!p) { broken = true; return false; }
            (d.flags & 2 ? c.in : c.out).push_back({p, d.len});
        }
        if (!(d.flags & 1)) break;
        i = d.next;
    }
    lastAvail_++;
    return true;
}

bool VirtQueue::waiting(GuestMemory &mem) const
{
    auto *idx = enabled && !broken ? mem.ptr<uint16_t>(avail + 2) : nullptr;
    return idx && __atomic_load_n(idx, __ATOMIC_SEQ_CST) != lastAvail_;
}

void VirtQueue::quiet(GuestMemory &mem, bool on)
{
    if (auto *f = enabled ? mem.ptr<uint16_t>(used) : nullptr) __atomic_store_n(f, on ? 1 : 0, __ATOMIC_SEQ_CST);
}

void VirtQueue::push(GuestMemory &mem, uint16_t head, uint32_t written)
{
    if (!enabled || !size) return;
    auto *e = mem.ptr<UsedElem>(used + 4 + 8ull * (usedIdx_ % size));
    auto *idx = mem.ptr<uint16_t>(used + 2);
    if (!e || !idx) { broken = true; return; }
    e->id = head;
    e->len = written;
    __atomic_store_n(idx, ++usedIdx_, __ATOMIC_RELEASE);
}

VirtioDevice::VirtioDevice(uint16_t type, uint8_t cls, uint8_t sub, std::vector<uint16_t> queueMax, GuestMemory &mem)
    : PciDevice(0x1AF4, static_cast<uint16_t>(0x1040 + type), cls, sub, 0), mem_(mem), queues_(queueMax.size()), max_(std::move(queueMax))
{
    cfg_[0x08] = 1;
    set16(0x2C, 0x1AF4);
    set16(0x2E, static_cast<uint16_t>(0x40 + type));
    for (size_t i = 0; i < queues_.size(); i++) queues_[i].reset(max_[i]);
    setBar(4, 0x4000, false);
    // Four windows in BAR 4, a page each: common, interrupt status, device, doorbells
    auto cap = [&](uint8_t type_, uint8_t page, bool mult) {
        std::vector<uint8_t> b{0x09, 0, static_cast<uint8_t>(mult ? 20 : 16), type_, 4, 0, 0, 0, 0, static_cast<uint8_t>(page << 4), 0, 0, 0, 0x10, 0, 0};
        if (mult) b.insert(b.end(), {4, 0, 0, 0});
        addCap(b);
    };
    cap(1, 0, false);
    cap(3, 1, false);
    cap(4, 2, false);
    cap(2, 3, true);
}

uint64_t VirtioDevice::commonRead(uint32_t off, int)
{
    uint64_t f = features() | 1ull << 32;
    auto &q = queues_[std::min<size_t>(sel_, queues_.size() - 1)];
    bool have = sel_ < queues_.size();
    switch (off) {
    case 0x00: return featSel_;
    case 0x04: return featSel_ < 2 ? static_cast<uint32_t>(f >> (32 * featSel_)) : 0;
    case 0x08: return drvSel_;
    case 0x0C: return drvSel_ < 2 ? static_cast<uint32_t>(driverFeatures_ >> (32 * drvSel_)) : 0;
    case 0x10: return 0xFFFF;                          // no MSI-X
    case 0x12: return queues_.size();
    case 0x14: return status_.load();
    case 0x15: return 0;
    case 0x16: return sel_;
    case 0x18: return have ? q.size : 0;
    case 0x1A: return 0xFFFF;
    case 0x1C: return have && q.enabled;
    case 0x1E: return sel_;
    case 0x20: return static_cast<uint32_t>(q.desc);
    case 0x24: return q.desc >> 32;
    case 0x28: return static_cast<uint32_t>(q.avail);
    case 0x2C: return q.avail >> 32;
    case 0x30: return static_cast<uint32_t>(q.used);
    case 0x34: return q.used >> 32;
    }
    return 0;
}

void VirtioDevice::commonWrite(uint32_t off, int size, uint64_t v)
{
    bool have = sel_ < queues_.size();
    auto &q = queues_[std::min<size_t>(sel_, queues_.size() - 1)];
    auto addr = [&](uint64_t &r, bool high) {
        if (!have || q.enabled) return;
        if (size == 8) r = v;
        else r = high ? (r & 0xFFFFFFFF) | v << 32 : (r & ~0xFFFFFFFFull) | static_cast<uint32_t>(v);
    };
    switch (off) {
    case 0x00: featSel_ = static_cast<uint32_t>(v); break;
    case 0x08: drvSel_ = static_cast<uint32_t>(v); break;
    case 0x0C:
        if (drvSel_ < 2) {
            uint64_t m = 0xFFFFFFFFull << (32 * drvSel_);
            driverFeatures_ = (driverFeatures_ & ~m) | ((v << (32 * drvSel_)) & m);
        }
        break;
    case 0x14: {
        auto s = static_cast<uint8_t>(v);
        if (!s) {
            status_ = 0;
            driverFeatures_ = 0;
            onReset();
            for (size_t i = 0; i < queues_.size(); i++) queues_[i].reset(max_[i]);
            break;
        }
        if ((s & 8) && (driverFeatures_ & ~(features() | 1ull << 32))) s &= 0xF7;      // asked for something not offered
        status_ = s;
        break;
    }
    case 0x16: sel_ = static_cast<uint16_t>(v); break;
    case 0x18: if (have && !q.enabled && v && v <= max_[sel_] && !(v & (v - 1))) q.size = static_cast<uint16_t>(v); break;
    case 0x1C: if (have && (v & 1)) q.enabled = true; break;
    case 0x20: addr(q.desc, false); break;
    case 0x24: addr(q.desc, true); break;
    case 0x28: addr(q.avail, false); break;
    case 0x2C: addr(q.avail, true); break;
    case 0x30: addr(q.used, false); break;
    case 0x34: addr(q.used, true); break;
    }
}

uint64_t VirtioDevice::barRead(int, uint64_t off, int size)
{
    switch (off >> 12) {
    case 0: { std::lock_guard g(m_); return commonRead(static_cast<uint32_t>(off), size); }
    case 1: return 0;                                  // interrupt status: Quin polls
    case 2: {
        uint64_t v = 0;
        for (int i = 0; i < size; i++) v |= static_cast<uint64_t>(configRead(static_cast<uint32_t>((off & 0xFFF) + static_cast<uint64_t>(i)))) << (8 * i);
        return v;
    }
    }
    return 0;
}

void VirtioDevice::barWrite(int, uint64_t off, int size, uint64_t v)
{
    switch (off >> 12) {
    case 0: { std::lock_guard g(m_); commonWrite(static_cast<uint32_t>(off), size, v); break; }
    case 2: for (int i = 0; i < size; i++) configWrite(static_cast<uint32_t>((off & 0xFFF) + static_cast<uint64_t>(i)), static_cast<uint8_t>(v >> (8 * i))); break;
    case 3: if (auto q = (off & 0xFFF) / 4; q < queues_.size()) notify(static_cast<int>(q)); break;
    }
}

void VirtioDevice::state(Archive &a)
{
    PciDevice::state(a);
    std::lock_guard g(m_);
    uint8_t s = status_;
    a & s & featSel_ & drvSel_ & driverFeatures_ & sel_;
    for (size_t i = 0; i < queues_.size(); i++) {
        queues_[i].state(a);
        a.check(queues_[i].size <= max_[i] && !(queues_[i].size & (queues_[i].size - 1)));
    }
    if (a.bad) { for (size_t i = 0; i < queues_.size(); i++) queues_[i].reset(max_[i]); return; }
    status_ = s;
}

} // namespace qv
