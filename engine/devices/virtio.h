// virtio.h -- the virtio 1.0 PCI transport and its queues, shared by every virtio device.
#pragma once
#include "../disk/disk.h"
#include "pci.h"
#include <atomic>
#include <mutex>

namespace qv {

struct Chain {
    uint16_t head = 0;
    IoVec out, in;                                     // what the guest gives, and where it wants the answer
};

class VirtQueue {
public:
    uint16_t size = 0;                                 // what the guest set; 0 = the maximum
    uint64_t desc = 0, avail = 0, used = 0;
    bool enabled = false;

    // Next request. False when there is none -- or when the ring makes no sense, which sets `broken`.
    bool pop(GuestMemory &mem, Chain &c);
    void push(GuestMemory &mem, uint16_t head, uint32_t written);
    bool waiting(GuestMemory &mem) const;              // the guest has added a request
    void quiet(GuestMemory &mem, bool on);             // ask the guest not to ring for new ones
    void reset(uint16_t max) { *this = VirtQueue(); size = max; }
    bool broken = false;
    void state(Archive &a) { a & size & desc & avail & used & enabled & broken & lastAvail_ & usedIdx_; }

private:
    uint16_t lastAvail_ = 0, usedIdx_ = 0;
};

class VirtioDevice : public PciDevice {
public:
    VirtioDevice(uint16_t type, uint8_t cls, uint8_t sub, std::vector<uint16_t> queueMax, GuestMemory &mem);
    uint64_t barRead(int bar, uint64_t off, int size) override;
    void barWrite(int bar, uint64_t off, int size, uint64_t v) override;
    void state(Archive &a) override;

protected:
    virtual uint64_t features() const { return 0; }    // VERSION_1 is added
    virtual uint8_t configRead(uint32_t off) { (void)off; return 0; }
    virtual void configWrite(uint32_t off, uint8_t v) { (void)off; (void)v; }
    virtual void notify(int queue) = 0;                // on the CPU that rang; queues_ is safe to use here
    virtual void onReset() {}

    bool ready() const { return status_.load(std::memory_order_acquire) & 4; }
    uint64_t accepted() const { return driverFeatures_; }
    GuestMemory &mem_;
    std::vector<VirtQueue> queues_;

private:
    uint64_t commonRead(uint32_t off, int size);
    void commonWrite(uint32_t off, int size, uint64_t v);
    std::mutex m_;
    std::vector<uint16_t> max_;
    std::atomic<uint8_t> status_{0};
    uint32_t featSel_ = 0, drvSel_ = 0;
    uint64_t driverFeatures_ = 0;
    uint16_t sel_ = 0;
};

// Copying between a chain and a plain struct.
size_t copyOut(const IoVec &from, void *to, size_t n, size_t skip = 0);
size_t copyIn(const IoVec &to, const void *from, size_t n, size_t skip = 0);

} // namespace qv
