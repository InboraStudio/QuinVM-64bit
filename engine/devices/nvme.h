// nvme.h -- the disk. Reads whose data the PC already has in memory finish inside the guest's own doorbell write;
// the rest go to worker threads, so many can be under way at once.
#pragma once
#include "../disk/disk.h"
#include "pci.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <thread>

namespace qv {

struct DiskStats { std::atomic<uint64_t> readBytes{0}, writtenBytes{0}, commands{0}; };

class Nvme final : public PciDevice {
public:
    Nvme(Disk &disk, GuestMemory &mem, Hypervisor &hv);
    ~Nvme() override;
    uint64_t barRead(int bar, uint64_t off, int size) override;
    void barWrite(int bar, uint64_t off, int size, uint64_t v) override;
    void state(Archive &a) override;                   // drained
    void drain();                                      // wait until nothing is under way
    DiskStats stats;

private:
    static constexpr int kQueues = 9, kVectors = 8;    // admin + 8
    struct Sqe { uint32_t cdw0, nsid; uint64_t r, mptr, prp1, prp2; uint32_t d[6]; };
    struct Cqe { uint32_t dw0, dw1; uint16_t sqHead, sqId, cid, status; };
    static_assert(sizeof(Sqe) == 64 && sizeof(Cqe) == 16);
    struct Sq { std::mutex m; uint64_t at = 0; uint32_t size = 0, head = 0, tail = 0; int cq = 0; bool on = false; };
    struct Cq { std::mutex m; uint64_t at = 0; uint32_t size = 0, tail = 0, head = 0; uint16_t phase = 1; int vector = 0;
                bool irq = false, on = false; std::deque<Cqe> wait; };
    struct Job { int sq; Sqe e; uint32_t gen; };

    void doorbell(int q, bool completion, uint32_t v);
    void process(int q);
    uint16_t admin(const Sqe &e, uint32_t &dw0);
    uint16_t io(const Sqe &e, bool nowait, bool &again);
    bool dataPages(const Sqe &e, size_t bytes, IoVec &v);
    void complete(int sq, uint16_t cid, uint16_t status, uint32_t dw0);
    void postLocked(Cq &c, Cqe e);
    void enable(bool on);
    void worker();

    Disk &disk_;
    GuestMemory &mem_;
    Hypervisor &hv_;
    uint32_t cc_ = 0, csts_ = 0, aqa_ = 0, intMask_ = 0;
    uint64_t asq_ = 0, acq_ = 0;
    int msixCap_ = 0;
    uint32_t msix_[kVectors][4] = {};
    std::mutex msixM_;
    Sq sq_[kQueues];
    Cq cq_[kQueues];
    std::atomic<uint32_t> gen_{0};                     // goes up at every reset: late completions are dropped

    std::mutex jm_;
    std::condition_variable jobs_, idle_;
    std::deque<Job> queue_;
    int busy_ = 0;
    bool stop_ = false;
    std::vector<std::thread> threads_;
};

} // namespace qv
