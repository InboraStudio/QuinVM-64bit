#include "nvme.h"
#include <cerrno>
#include <cstring>

namespace qv {
namespace {
constexpr uint16_t kOk = 0, kBadOpcode = 1, kBadField = 2, kInternal = 6, kOutOfRange = 0x80, kBadQueue = 0x101, kBadPrp = 0x13;
}

Nvme::Nvme(Disk &disk, GuestMemory &mem, Hypervisor &hv)
    : PciDevice(0x1B36, 0x0010, 0x01, 0x08, 0x02), disk_(disk), mem_(mem), hv_(hv)
{
    setBar(0, 0x10000, false);
    msixCap_ = addCap({0x11, 0, kVectors - 1, 0, 0x00, 0x20, 0, 0, 0x00, 0x30, 0, 0}, {3});      // table at 0x2000
    for (auto &e : msix_) e[3] = 1;
    for (int i = 0; i < 4; i++) threads_.emplace_back([this] { worker(); });
}

Nvme::~Nvme()
{
    { std::lock_guard g(jm_); stop_ = true; }
    jobs_.notify_all();
    for (auto &t : threads_) t.join();
}

void Nvme::drain()
{
    std::unique_lock g(jm_);
    idle_.wait(g, [this] { return queue_.empty() && !busy_; });
}

uint64_t Nvme::barRead(int, uint64_t off, int size)
{
    if (off >= 0x2000 && off < 0x2000 + sizeof msix_) {
        std::lock_guard g(msixM_);
        uint32_t v = msix_[(off - 0x2000) / 16][(off % 16) / 4];
        return v >> (8 * (off & 3));
    }
    uint64_t cap = 1023ull | 1ull << 16 | 20ull << 24 | 1ull << 37;     // 1024 entries, contiguous, 10 s, NVM commands
    uint64_t v = 0;
    switch (off & ~7ull) {
    case 0x00: v = cap; break;
    case 0x08: v = 0x00010400 | static_cast<uint64_t>(intMask_) << 32; break;
    case 0x10: v = intMask_ | static_cast<uint64_t>(cc_) << 32; break;
    case 0x18: v = static_cast<uint64_t>(csts_) << 32; break;
    case 0x20: v = static_cast<uint64_t>(aqa_) << 32; break;
    case 0x28: v = asq_; break;
    case 0x30: v = acq_; break;
    }
    v >>= 8 * (off & 7);
    return size == 8 ? v : v & ((1ull << (8 * size)) - 1);
}

void Nvme::barWrite(int, uint64_t off, int size, uint64_t v)
{
    if (off >= 0x1000 && off < 0x1000 + kQueues * 8) {
        auto n = static_cast<int>((off - 0x1000) / 4);
        doorbell(n / 2, n & 1, static_cast<uint32_t>(v));
        return;
    }
    if (off >= 0x2000 && off < 0x2000 + sizeof msix_) {
        std::lock_guard g(msixM_);
        auto *e = msix_[(off - 0x2000) / 16];
        e[(off % 16) / 4] = static_cast<uint32_t>(v);
        if (size == 8 && (off % 16) / 4 < 3) e[(off % 16) / 4 + 1] = static_cast<uint32_t>(v >> 32);
        return;
    }
    auto half = [&](uint64_t &r, bool high) {
        if (size == 8) r = v;
        else r = high ? (r & 0xFFFFFFFF) | v << 32 : (r & ~0xFFFFFFFFull) | static_cast<uint32_t>(v);
    };
    switch (off) {
    case 0x0C: intMask_ |= static_cast<uint32_t>(v); break;
    case 0x10: intMask_ &= ~static_cast<uint32_t>(v); break;
    case 0x14: {
        bool was = cc_ & 1;
        cc_ = static_cast<uint32_t>(v);
        if ((cc_ & 1) != static_cast<uint32_t>(was)) enable(cc_ & 1);
        if (cc_ & 0xC000) { drain(); disk_.flush(); csts_ = (csts_ & ~0xCu) | 0x8; }       // shutting down: done
        break;
    }
    case 0x24: aqa_ = static_cast<uint32_t>(v); break;
    case 0x28: half(asq_, false); break;
    case 0x2C: half(asq_, true); break;
    case 0x30: half(acq_, false); break;
    case 0x34: half(acq_, true); break;
    }
}

void Nvme::enable(bool on)
{
    gen_++;
    drain();                                           // a disabled controller must not touch memory any more
    for (auto &q : sq_) { std::lock_guard g(q.m); q.on = false; q.head = q.tail = 0; }
    for (auto &q : cq_) { std::lock_guard g(q.m); q.on = false; q.wait.clear(); }
    if (on) {
        sq_[0].at = asq_ & ~4095ull; sq_[0].size = (aqa_ & 0xFFF) + 1; sq_[0].cq = 0; sq_[0].on = true;
        auto &c = cq_[0];
        c.at = acq_ & ~4095ull; c.size = ((aqa_ >> 16) & 0xFFF) + 1; c.head = c.tail = 0; c.phase = 1; c.irq = true; c.vector = 0; c.on = true;
    }
    csts_ = on ? 1 : 0;
}

void Nvme::doorbell(int q, bool completion, uint32_t v)
{
    if (completion) {
        auto &c = cq_[q];
        std::lock_guard g(c.m);
        if (!c.on || v >= c.size) return;
        c.head = v;
        while (!c.wait.empty() && (c.tail + 1) % c.size != c.head) { Cqe e = c.wait.front(); c.wait.pop_front(); postLocked(c, e); }
        return;
    }
    {
        std::lock_guard g(sq_[q].m);
        if (!sq_[q].on || v >= sq_[q].size) return;
        sq_[q].tail = v;
    }
    process(q);
}

void Nvme::process(int q)
{
    auto &s = sq_[q];
    for (;;) {
        Sqe e;
        {
            std::lock_guard g(s.m);
            if (!s.on || s.head == s.tail) return;
            void *p = mem_.at(s.at + static_cast<uint64_t>(s.head) * 64, 64);
            if (!p) { csts_ |= 2; return; }
            memcpy(&e, p, 64);
            s.head = (s.head + 1) % s.size;
        }
        stats.commands.fetch_add(1, std::memory_order_relaxed);
        auto cid = static_cast<uint16_t>(e.cdw0 >> 16);
        if (q == 0) {
            uint32_t dw0 = 0;
            uint16_t st = admin(e, dw0);
            if (st != 0xFFFF) complete(0, cid, st, dw0);
            continue;
        }
        uint8_t op = e.cdw0 & 0xFF;
        bool again = false;
        // Queue 1 is the one Quin waits on with a spin: the CPU has nothing better to do, so do the work here.
        bool here = q == 1 || op == 2;
        if (here) {
            uint16_t st = io(e, q != 1, again);
            if (!again) { complete(q, cid, st, 0); continue; }
        }
        std::lock_guard g(jm_);
        queue_.push_back({q, e, gen_.load()});
        jobs_.notify_one();
    }
}

void Nvme::worker()
{
    std::unique_lock g(jm_);
    for (;;) {
        jobs_.wait(g, [this] { return stop_ || !queue_.empty(); });
        if (queue_.empty()) return;
        Job j = queue_.front();
        queue_.pop_front();
        busy_++;
        g.unlock();
        if (j.gen == gen_.load()) {
            bool again = false;
            uint16_t st = io(j.e, false, again);
            if (j.gen == gen_.load()) complete(j.sq, static_cast<uint16_t>(j.e.cdw0 >> 16), st, 0);
        }
        g.lock();
        if (!--busy_ && queue_.empty()) idle_.notify_all();
    }
}

bool Nvme::dataPages(const Sqe &e, size_t bytes, IoVec &v)
{
    auto add = [&](uint64_t gpa, size_t n) {
        void *p = mem_.at(gpa, n);
        if (!p) return false;
        if (!v.empty() && static_cast<char *>(v.back().iov_base) + v.back().iov_len == p) v.back().iov_len += n;
        else v.push_back({p, n});
        return true;
    };
    size_t n = std::min<size_t>(bytes, 4096 - (e.prp1 & 4095));
    if (!add(e.prp1, n)) return false;
    bytes -= n;
    if (!bytes) return true;
    if (bytes <= 4096) return add(e.prp2, bytes);
    uint64_t list = e.prp2;
    size_t slots = (4096 - (list & 4095)) / 8;
    while (bytes) {
        auto *p = mem_.ptr<uint64_t>(list);
        if (!p) return false;
        if (slots == 1 && bytes > 4096) {              // the last entry of a full list page names the next one
            list = *p & ~4095ull;
            slots = 512;
            continue;
        }
        n = std::min<size_t>(bytes, 4096);
        if (!add(*p, n)) return false;
        bytes -= n;
        list += 8;
        slots--;
    }
    return true;
}

uint16_t Nvme::io(const Sqe &e, bool nowait, bool &again)
{
    uint8_t op = e.cdw0 & 0xFF;
    if (op == 0) return disk_.flush() ? kInternal : kOk;
    if (op != 1 && op != 2) return kBadOpcode;
    if (e.cdw0 & 0xC000) return kBadField;             // scatter lists: not offered
    uint64_t off = (e.d[0] | static_cast<uint64_t>(e.d[1]) << 32), n = ((e.d[2] & 0xFFFF) + 1ull) * 512;
    if (off > disk_.size() / 512 || n > disk_.size() - off * 512) return kOutOfRange;
    if (n > 512 * 1024) return kBadField;
    IoVec v;
    if (!dataPages(e, n, v)) return kBadPrp;
    int r = op == 2 ? disk_.read(off * 512, v, nowait) : disk_.write(off * 512, v);
    if (r == -EAGAIN && nowait) { again = true; return kOk; }
    if (r) return op == 2 ? 0x281 : 0x280;             // unrecovered read error / write fault
    if (op == 1 && (e.d[2] & 1u << 30) && disk_.flush()) return kInternal;
    (op == 2 ? stats.readBytes : stats.writtenBytes).fetch_add(n, std::memory_order_relaxed);
    return kOk;
}

uint16_t Nvme::admin(const Sqe &e, uint32_t &dw0)
{
    auto qid = static_cast<int>(e.d[0] & 0xFFFF);
    uint32_t qsize = (e.d[0] >> 16) + 1;
    switch (e.cdw0 & 0xFF) {
    case 0x05: {
        if (qid < 1 || qid >= kQueues || cq_[qid].on) return kBadQueue;
        if (!(e.d[1] & 1) || qsize < 2 || !mem_.at(e.prp1, qsize * 16ull)) return kBadField;
        auto &c = cq_[qid];
        std::lock_guard g(c.m);
        c.at = e.prp1; c.size = qsize; c.head = c.tail = 0; c.phase = 1; c.irq = e.d[1] & 2;
        c.vector = static_cast<int>(e.d[1] >> 16) % kVectors; c.on = true;
        return kOk;
    }
    case 0x01: {
        auto cq = static_cast<int>(e.d[1] >> 16);
        if (qid < 1 || qid >= kQueues || sq_[qid].on) return kBadQueue;
        if (cq < 1 || cq >= kQueues || !cq_[cq].on) return 0x100;
        if (!(e.d[1] & 1) || qsize < 2 || !mem_.at(e.prp1, qsize * 64ull)) return kBadField;
        auto &s = sq_[qid];
        std::lock_guard g(s.m);
        s.at = e.prp1; s.size = qsize; s.head = s.tail = 0; s.cq = cq; s.on = true;
        return kOk;
    }
    case 0x00:
        if (qid < 1 || qid >= kQueues) return kBadQueue;
        { std::lock_guard g(sq_[qid].m); sq_[qid].on = false; }
        drain();
        return kOk;
    case 0x04:
        if (qid < 1 || qid >= kQueues) return kBadQueue;
        { std::lock_guard g(cq_[qid].m); cq_[qid].on = false; }
        return kOk;
    case 0x06: {
        uint8_t b[4096] = {};
        auto text = [&](int o, int n, const char *s) { memset(b + o, ' ', static_cast<size_t>(n)); memcpy(b + o, s, strlen(s)); };
        auto put = [&](int o, uint64_t v, size_t n) { memcpy(b + o, &v, n); };
        uint64_t sectors = disk_.size() / 512;
        if ((e.d[0] & 0xFF) == 1) {
            put(0, 0x1B36, 2); put(2, 0x1AF4, 2);
            text(4, 20, "QUINVM1"); text(24, 40, "QuinVM Disk"); text(64, 8, "1.0");
            b[77] = 7;                                 // up to 512 KB in one command
            put(80, 0x00010400, 4);
            b[512] = 0x66; b[513] = 0x44;
            put(516, 1, 4);                            // one namespace
            b[525] = 1;                                // there is a write cache: flush matters
        } else if ((e.d[0] & 0xFF) == 0) {
            if (e.nsid != 1) return 0x0B;
            put(0, sectors, 8); put(8, sectors, 8); put(16, sectors, 8);
            put(128, 9u << 16, 4);                     // 512-byte sectors
        } else if ((e.d[0] & 0xFF) == 2) put(0, e.nsid < 1 ? 1 : 0, 4);
        else return kBadField;
        IoVec v;
        if (!dataPages(e, sizeof b, v)) return kBadPrp;
        const uint8_t *p = b;
        for (auto &i : v) { memcpy(i.iov_base, p, i.iov_len); p += i.iov_len; }
        return kOk;
    }
    case 0x09:
    case 0x0A:
        if ((e.d[0] & 0xFF) == 7) dw0 = (kQueues - 2) | (kQueues - 2) << 16;
        return kOk;
    case 0x08: return kOk;                             // abort: nothing to abort
    case 0x0C: return 0xFFFF;                          // events: answered when there is one, so never
    }
    return kBadOpcode;
}

void Nvme::complete(int sq, uint16_t cid, uint16_t status, uint32_t dw0)
{
    uint16_t head;
    int cq;
    { std::lock_guard g(sq_[sq].m); head = static_cast<uint16_t>(sq_[sq].head); cq = sq_[sq].cq; }
    auto &c = cq_[cq];
    std::lock_guard g(c.m);
    if (!c.on) return;
    Cqe e{dw0, 0, head, static_cast<uint16_t>(sq), cid, static_cast<uint16_t>(status << 1)};
    if ((c.tail + 1) % c.size == c.head) c.wait.push_back(e);
    else postLocked(c, e);
}

void Nvme::postLocked(Cq &c, Cqe e)
{
    auto *p = static_cast<Cqe *>(mem_.at(c.at + static_cast<uint64_t>(c.tail) * 16, 16));
    if (!p) return;
    p->dw0 = e.dw0; p->dw1 = 0; p->sqHead = e.sqHead; p->sqId = e.sqId;
    // Command number and phase together, last: that is what the guest watches.
    uint32_t last = e.cid | static_cast<uint32_t>(e.status | c.phase) << 16;
    __atomic_store_n(reinterpret_cast<uint32_t *>(&p->cid), last, __ATOMIC_RELEASE);
    if (++c.tail == c.size) { c.tail = 0; c.phase ^= 1; }
    if (!c.irq || !(cfg_[static_cast<size_t>(msixCap_) + 3] & 0x80)) return;
    std::lock_guard g(msixM_);
    auto *m = msix_[c.vector];
    if (!(m[3] & 1)) hv_.msi(m[0] | static_cast<uint64_t>(m[1]) << 32, m[2]);
}

void Nvme::state(Archive &a)
{
    PciDevice::state(a);
    a & cc_ & csts_ & aqa_ & intMask_ & asq_ & acq_;
    { std::lock_guard g(msixM_); a & msix_; }
    for (auto &q : sq_) {
        std::lock_guard g(q.m);
        a & q.at & q.size & q.head & q.tail & q.cq & q.on;
        a.check(!q.on || (q.size && q.size <= 65536 && q.head < q.size && q.tail < q.size && q.cq >= 0 && q.cq < kQueues));
        if (a.bad) q.on = false;
    }
    for (auto &q : cq_) {
        std::lock_guard g(q.m);
        a & q.at & q.size & q.tail & q.head & q.phase & q.vector & q.irq & q.on & q.wait;
        a.check(!q.on || (q.size && q.size <= 65536 && q.head < q.size && q.tail < q.size && q.phase <= 1 && q.vector >= 0 && q.vector < kVectors));
        if (a.bad) q.on = false;
    }
}

} // namespace qv
