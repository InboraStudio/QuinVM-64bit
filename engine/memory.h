// memory.h -- the guest's memory as the host sees it. Every address the guest hands to a device goes through at().
#pragma once
#include <cstdint>
#include <string>
#include <sys/uio.h>

namespace qv {

class GuestMemory {
public:
    static constexpr uint64_t kLowMax = 0xC0000000;    // memory above 3 GB continues at 4 GB, leaving room for devices
    static constexpr uint64_t kHighBase = 0x100000000;

    ~GuestMemory();
    bool allocate(uint64_t bytes, std::string &err);

    uint64_t lowSize() const { return low_; }
    uint64_t highSize() const { return size_ - low_; }
    uint64_t size() const { return size_; }
    uint8_t *lowPtr() const { return base_; }
    uint8_t *highPtr() const { return base_ + low_; }

    // Host pointer to [gpa, gpa+len), or nullptr when any of it is not memory.
    void *at(uint64_t gpa, uint64_t len) const
    {
        if (gpa < low_) return len <= low_ - gpa ? base_ + gpa : nullptr;
        if (gpa < kHighBase) return nullptr;
        uint64_t o = gpa - kHighBase, high = size_ - low_;
        return o < high && len <= high - o ? base_ + low_ + o : nullptr;
    }
    // The other way: where the guest has this, for a pointer that came from at().
    uint64_t address(const void *p) const
    {
        auto o = static_cast<uint64_t>(static_cast<const uint8_t *>(p) - base_);
        return o < low_ ? o : kHighBase + (o - low_);
    }
    template <class T> T *ptr(uint64_t gpa) const { return static_cast<T *>(at(gpa, sizeof(T))); }

private:
    void *raw_ = nullptr;
    uint8_t *base_ = nullptr;
    size_t room_ = 0;
    uint64_t size_ = 0, low_ = 0;
};

} // namespace qv
