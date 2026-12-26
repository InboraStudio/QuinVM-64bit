// pci.h -- the PCI bus. The engine places every device itself, as a PC's BIOS would, so addresses never move.
#pragma once
#include "../hv/hv.h"
#include "../memory.h"
#include <array>
#include <mutex>
#include <vector>

namespace qv {

class PciDevice {
public:
    PciDevice(uint16_t vendor, uint16_t device, uint8_t cls, uint8_t sub, uint8_t prog);
    virtual ~PciDevice() = default;
    // bar: which window; off: where in it. Values are little endian, 1 to 8 bytes.
    virtual uint64_t barRead(int bar, uint64_t off, int size) { (void)bar; (void)off; (void)size; return ~0ull; }
    virtual void barWrite(int bar, uint64_t off, int size, uint64_t v) { (void)bar; (void)off; (void)size; (void)v; }

    // Puts what the guest can see and what is under way in the archive, or takes it out. While the guest stands still.
    virtual void state(Archive &a) { a & cfg_; }

    uint32_t cfgRead(int off, int size) const;
    void cfgWrite(int off, int size, uint32_t v);

protected:
    struct Bar { uint64_t at = 0; uint32_t size = 0; bool io = false; };
    void setBar(int i, uint32_t size, bool io) { bars_[static_cast<size_t>(i)] = {0, size, io}; }
    // Adds a capability; returns its offset. `writable` lists bytes (from its start) the guest may change.
    int addCap(const std::vector<uint8_t> &bytes, std::initializer_list<int> writable = {});
    void set16(int off, uint16_t v) { cfg_[static_cast<size_t>(off)] = static_cast<uint8_t>(v); cfg_[static_cast<size_t>(off) + 1] = static_cast<uint8_t>(v >> 8); }
    std::array<uint8_t, 256> cfg_{}, mask_{};          // mask_: bits the guest may change

private:
    friend class PciBus;
    std::array<Bar, 6> bars_{};
    int capEnd_ = 0x40, lastCap_ = 0;
};

class PciBus {
public:
    static constexpr uint32_t kMmioBase = 0xE0000000, kIoBase = 0xC000;
    void add(int slot, PciDevice *d);
    bool pio(uint16_t port, int size, bool write, void *data);
    bool mmio(uint64_t addr, int size, bool write, void *data);
    void state(Archive &a);                            // of every device on it, too

private:
    struct Window { uint64_t at, size; PciDevice *dev; int bar; };
    std::array<PciDevice *, 32> slot_{};
    std::vector<Window> mem_, io_;
    uint64_t nextMem_ = kMmioBase;
    uint32_t nextIo_ = kIoBase, address_ = 0;
    std::mutex m_;                                     // configuration space only
};

} // namespace qv
