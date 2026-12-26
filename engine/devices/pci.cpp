#include "pci.h"
#include <cstring>

namespace qv {

PciDevice::PciDevice(uint16_t vendor, uint16_t device, uint8_t cls, uint8_t sub, uint8_t prog)
{
    set16(0x00, vendor);
    set16(0x02, device);
    cfg_[0x09] = prog; cfg_[0x0A] = sub; cfg_[0x0B] = cls;
    cfg_[0x04] = 0x07;                                 // I/O, memory and bus mastering on
    mask_[0x04] = 0x07; mask_[0x05] = 0x04;
    mask_[0x3C] = 0xFF;                                // interrupt line: only a note for the guest
}

int PciDevice::addCap(const std::vector<uint8_t> &bytes, std::initializer_list<int> writable)
{
    int at = capEnd_;
    memcpy(&cfg_[static_cast<size_t>(at)], bytes.data(), bytes.size());
    cfg_[static_cast<size_t>(at) + 1] = 0;
    for (int w : writable) mask_[static_cast<size_t>(at + w)] = 0xFF;
    if (lastCap_) cfg_[static_cast<size_t>(lastCap_) + 1] = static_cast<uint8_t>(at);
    else { cfg_[0x34] = static_cast<uint8_t>(at); cfg_[0x06] |= 0x10; }
    lastCap_ = at;
    capEnd_ = (at + static_cast<int>(bytes.size()) + 3) & ~3;
    return at;
}

uint32_t PciDevice::cfgRead(int off, int size) const
{
    uint32_t v = 0;
    for (int i = 0; i < size && off + i < 256; i++) v |= static_cast<uint32_t>(cfg_[static_cast<size_t>(off + i)]) << (8 * i);
    return v;
}

void PciDevice::cfgWrite(int off, int size, uint32_t v)
{
    if (off >= 0x10 && off < 0x28) {                   // a BAR: the guest may only ask for its size
        if (size != 4 || (off & 3)) return;
        auto &b = bars_[static_cast<size_t>((off - 0x10) / 4)];
        uint32_t r = b.size ? (v & ~(b.size - 1)) | (b.io ? 1u : 0u) : 0;
        memcpy(&cfg_[static_cast<size_t>(off)], &r, 4);
        return;
    }
    for (int i = 0; i < size && off + i < 256; i++) {
        auto o = static_cast<size_t>(off + i);
        auto n = static_cast<uint8_t>(v >> (8 * i));
        cfg_[o] = static_cast<uint8_t>((cfg_[o] & ~mask_[o]) | (n & mask_[o]));
    }
}

void PciBus::add(int slot, PciDevice *d)
{
    slot_[static_cast<size_t>(slot)] = d;
    for (int i = 0; i < 6; i++) {
        auto &b = d->bars_[static_cast<size_t>(i)];
        if (!b.size) continue;
        if (b.io) {
            nextIo_ = (nextIo_ + b.size - 1) & ~(b.size - 1);
            b.at = nextIo_;
            nextIo_ += b.size;
            io_.push_back({b.at, b.size, d, i});
        } else {
            nextMem_ = (nextMem_ + b.size - 1) & ~static_cast<uint64_t>(b.size - 1);
            b.at = nextMem_;
            nextMem_ += b.size;
            mem_.push_back({b.at, b.size, d, i});
        }
        d->cfgWrite(0x10 + i * 4, 4, static_cast<uint32_t>(b.at));
    }
}

bool PciBus::pio(uint16_t port, int size, bool write, void *data)
{
    if (port >= 0xCF8 && port < 0xD00) {
        std::lock_guard g(m_);
        uint32_t v = 0;
        if (port == 0xCF8 && size == 4) {
            if (write) memcpy(&address_, data, 4); else memcpy(data, &address_, 4);
            return true;
        }
        if (port < 0xCFC) return false;                // 0xCF9 is the reset register
        int off = static_cast<int>(address_ & 0xFC) + (port - 0xCFC);
        PciDevice *d = (address_ >> 31) && !(address_ & 0x00FF0700) ? slot_[(address_ >> 11) & 31] : nullptr;
        if (write) { memcpy(&v, data, static_cast<size_t>(size)); if (d) d->cfgWrite(off, size, v); }
        else { v = d ? d->cfgRead(off, size) : ~0u; memcpy(data, &v, static_cast<size_t>(size)); }
        return true;
    }
    for (auto &w : io_)
        if (port >= w.at && port < w.at + w.size) {
            uint64_t v = 0;
            if (write) { memcpy(&v, data, static_cast<size_t>(size)); w.dev->barWrite(w.bar, port - w.at, size, v); }
            else { v = w.dev->barRead(w.bar, port - w.at, size); memcpy(data, &v, static_cast<size_t>(size)); }
            return true;
        }
    return false;
}

void PciBus::state(Archive &a)
{
    a.mark("bus");
    a & address_;
    for (size_t i = 0; i < slot_.size(); i++) {
        uint32_t have = slot_[i] ? slot_[i]->cfgRead(0, 4) : 0, was = have;
        a & was;
        a.check(was == have);                          // the same devices in the same places
        if (slot_[i] && !a.bad) slot_[i]->state(a);
    }
}

bool PciBus::mmio(uint64_t addr, int size, bool write, void *data)
{
    for (auto &w : mem_)
        if (addr >= w.at && addr < w.at + w.size) {
            uint64_t v = 0;
            if (write) { memcpy(&v, data, static_cast<size_t>(size)); w.dev->barWrite(w.bar, addr - w.at, size, v); }
            else { v = w.dev->barRead(w.bar, addr - w.at, size); memcpy(data, &v, static_cast<size_t>(size)); }
            return true;
        }
    return false;
}

} // namespace qv
