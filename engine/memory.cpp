#include "memory.h"
#include <algorithm>
#ifndef _WIN32
#include <sys/mman.h>
#endif
#include "pc.h"

namespace qv {

GuestMemory::~GuestMemory()
{
    freePages(raw_, room_);
}

bool GuestMemory::allocate(uint64_t bytes, std::string &err)
{
    constexpr uint64_t huge = 2ull << 20;
    bytes = (bytes + huge - 1) & ~(huge - 1);
    // Aligned to 2 MB so the kernel can back it with huge pages: far fewer page faults and TLB misses in the guest.
    room_ = bytes + huge;
    if (!(raw_ = newPages(room_))) { err = "This PC has no " + std::to_string(bytes >> 20) + " MB of memory left for Quin"; return false; }
    auto *base = reinterpret_cast<uint8_t *>((reinterpret_cast<uintptr_t>(raw_) + huge - 1) & ~(huge - 1));
#ifndef _WIN32
    madvise(base, bytes, MADV_HUGEPAGE);
    madvise(base, bytes, MADV_DONTDUMP);               // a crash report must not carry the guest's files and passwords
    madvise(base, bytes, MADV_DONTFORK);
#endif
    base_ = base;
    size_ = bytes;
    low_ = std::min(bytes, kLowMax);
    return true;
}

} // namespace qv
