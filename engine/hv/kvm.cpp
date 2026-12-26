// kvm.cpp -- Linux: the processor runs the guest directly, and the interrupt controllers and the PIT live in the kernel.
// With QUINVM_OWN_CHIPS set they are ours, as on Windows: so that they can be tried here.
// (Not the level interrupts, which no device of ours has: KVM would want to know their routes.)
#include "hv.h"
#include "irqchip.h"
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/kvm.h>
#include <mutex>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <vector>
#include <cpuid.h>
#include <x86intrin.h>

namespace qv {
namespace {

constexpr int kKickSignal = SIGUSR1;

std::string sysErr(const char *what) { return std::string(what) + ": " + strerror(errno); }

// What all CPUs share when they are saved: which special registers there are, and how far the PC's clock has moved on.
struct Shared {
    std::vector<uint32_t> msrs;
    size_t xsave = sizeof(kvm_xsave);
    uint64_t tscThen = 0, tscNow = 0;
    std::unique_ptr<IrqChip> chip;                     // only with QUINVM_OWN_CHIPS
    uint32_t stepsQuietly = 0;                         // the flag that keeps interrupts away while one instruction is run, if there is one
};

class KvmVcpu final : public Vcpu {
public:
    KvmVcpu(int fd, kvm_run *run, size_t len, const Shared &all, bool first) : fd_(fd), run_(run), len_(len), all_(all), first_(first) {}
    ~KvmVcpu() override { munmap(run_, len_); close(fd_); }

    bool enter32(uint32_t eip, uint32_t eax, uint32_t ebx) override
    {
        kvm_sregs s{};
        if (ioctl(fd_, KVM_GET_SREGS, &s) < 0) return false;
        kvm_segment code{};
        code.limit = 0xFFFFFFFF; code.selector = 0x08; code.type = 11; code.present = 1; code.db = 1; code.s = 1; code.g = 1;
        kvm_segment data = code;
        data.selector = 0x10; data.type = 3;
        s.cs = code;
        s.ds = s.es = s.fs = s.gs = s.ss = data;
        s.cr0 = 0x11;                                  // protected mode, no paging
        s.cr3 = s.cr4 = 0;
        s.efer = 0;
        if (ioctl(fd_, KVM_SET_SREGS, &s) < 0) return false;
        kvm_regs r{};
        r.rip = eip; r.rax = eax; r.rbx = ebx; r.rflags = 2;
        return ioctl(fd_, KVM_SET_REGS, &r) == 0;
    }

    RunResult run(ExitHandler &h) override
    {
        thread_.store(pthread_self(), std::memory_order_relaxed);
        hasThread_.store(true, std::memory_order_release);
        if (first_ && all_.chip) old();
        if (ioctl(fd_, KVM_RUN, 0) < 0) {
            if (errno == EINTR || errno == EAGAIN) return RunResult::Interrupted;
            error_ = sysErr("KVM_RUN");
            return RunResult::Error;
        }
        switch (run_->exit_reason) {
        case KVM_EXIT_IO: {
            auto *p = reinterpret_cast<uint8_t *>(run_) + run_->io.data_offset;
            for (uint32_t i = 0; i < run_->io.count; i++, p += run_->io.size)
                if (bool w = run_->io.direction == KVM_EXIT_IO_OUT; !all_.chip || !all_.chip->pio(run_->io.port, run_->io.size, w, p)) h.pio(run_->io.port, run_->io.size, w, p);
            return RunResult::Again;
        }
        case KVM_EXIT_MMIO:
            if (all_.chip && all_.chip->mmio(run_->mmio.phys_addr, static_cast<int>(run_->mmio.len), run_->mmio.is_write, run_->mmio.data)) return RunResult::Again;
            h.mmio(run_->mmio.phys_addr, static_cast<int>(run_->mmio.len), run_->mmio.is_write, run_->mmio.data);
            return RunResult::Again;
        case KVM_EXIT_INTR:
        case KVM_EXIT_IRQ_WINDOW_OPEN:
            return RunResult::Interrupted;
        case KVM_EXIT_SHUTDOWN:                        // triple fault: how a PC resets when all else fails
            return RunResult::Shutdown;
        case KVM_EXIT_SYSTEM_EVENT:
            return RunResult::Shutdown;
        case KVM_EXIT_DEBUG:
            return RunResult::Debug;
        case KVM_EXIT_FAIL_ENTRY:
            error_ = "the processor refused to start the guest (code " +
                     std::to_string(run_->fail_entry.hardware_entry_failure_reason) + ")";
            return RunResult::Error;
        case KVM_EXIT_INTERNAL_ERROR:
            error_ = "KVM internal error " + std::to_string(run_->internal.suberror);
            return RunResult::Error;
        default:
            error_ = "unexpected KVM exit " + std::to_string(run_->exit_reason);
            return RunResult::Error;
        }
    }

    void kick() override
    {
        __atomic_store_n(&run_->immediate_exit, 1, __ATOMIC_SEQ_CST);
        if (hasThread_.load(std::memory_order_acquire)) pthread_kill(thread_.load(std::memory_order_relaxed), kKickSignal);
    }
    RunResult settle(ExitHandler &h) override
    {
        RunResult r;
        do { __atomic_store_n(&run_->immediate_exit, 1, __ATOMIC_SEQ_CST); r = run(h); } while (r == RunResult::Again);
        clearKick();
        return r;
    }

    void state(Archive &a) override
    {
        // The order in which they can be put back: what a register means depends on those before it.
        auto one = [&](auto &v, unsigned long get, unsigned long set) {
            if (!a.loading && ioctl(fd_, get, &v) < 0) a.bad = true;
            a & v;
            if (a.loading && !a.bad && ioctl(fd_, set, &v) < 0) a.bad = true;
        };
        a.mark("cpu");
        uint64_t offset = 0;
        kvm_device_attr tsc{0, KVM_VCPU_TSC_CTRL, KVM_VCPU_TSC_OFFSET, reinterpret_cast<uintptr_t>(&offset)};
        if (!a.loading && ioctl(fd_, KVM_GET_DEVICE_ATTR, &tsc) < 0) a.bad = true;
        a & offset;
        offset += all_.tscThen - all_.tscNow;          // Quin's clock goes on from where it stood
        if (a.loading && !a.bad && ioctl(fd_, KVM_SET_DEVICE_ATTR, &tsc) < 0) a.bad = true;

        kvm_sregs2 s{};
        one(s, KVM_GET_SREGS2, KVM_SET_SREGS2);
        kvm_regs r{};
        one(r, KVM_GET_REGS, KVM_SET_REGS);
        std::vector<uint8_t> x(all_.xsave);
        if (!a.loading && ioctl(fd_, all_.xsave > sizeof(kvm_xsave) ? KVM_GET_XSAVE2 : KVM_GET_XSAVE, x.data()) < 0) a.bad = true;
        a & x;
        a.check(x.size() == all_.xsave);
        kvm_xcrs xc{};
        one(xc, KVM_GET_XCRS, KVM_SET_XCRS);
        if (a.loading && !a.bad && ioctl(fd_, KVM_SET_XSAVE, x.data()) < 0) a.bad = true;

        std::vector<kvm_msr_entry> m;
        struct { kvm_msrs h; kvm_msr_entry e; } q{};
        q.h.nmsrs = 1;
        constexpr uint32_t kTsc = 0x10, kDeadline = 0x6E0;     // the first is set above; the second starts a timer, so it comes last
        if (!a.loading)
            for (uint32_t i : all_.msrs) {
                q.e = {i, 0, 0};
                if (i != kTsc && i != kDeadline && ioctl(fd_, KVM_GET_MSRS, &q) == 1) m.push_back(q.e);
            }
        a & m;
        if (a.loading && !a.bad) for (auto &e : m) { q.e = e; if (ioctl(fd_, KVM_SET_MSRS, &q) < 0) a.bad = true; }     // one this PC does not let us set stays as it is
        kvm_lapic_state l{};
        one(l, KVM_GET_LAPIC, KVM_SET_LAPIC);
        kvm_mp_state mp{};                             // before the events: reading it settles a start signal under way
        if (!a.loading && ioctl(fd_, KVM_GET_MP_STATE, &mp) < 0) a.bad = true;
        kvm_vcpu_events ev{};
        one(ev, KVM_GET_VCPU_EVENTS, KVM_SET_VCPU_EVENTS);
        a & mp;
        if (a.loading && !a.bad && ioctl(fd_, KVM_SET_MP_STATE, &mp) < 0) a.bad = true;
        kvm_debugregs d{};
        one(d, KVM_GET_DEBUGREGS, KVM_SET_DEBUGREGS);
        q.e = {kDeadline, 0, 0};
        if (!a.loading) ioctl(fd_, KVM_GET_MSRS, &q);
        a & q.e.data;
        if (a.loading && !a.bad && q.e.data) ioctl(fd_, KVM_SET_MSRS, &q);
    }

    void clearKick() override { __atomic_store_n(&run_->immediate_exit, 0, __ATOMIC_SEQ_CST); }

    bool registers(Registers &o, bool set) override
    {
        kvm_regs r{};
        if (ioctl(fd_, KVM_GET_REGS, &r) < 0) return false;
        __u64 *const g[16] = {&r.rax, &r.rbx, &r.rcx, &r.rdx, &r.rsi, &r.rdi, &r.rbp, &r.rsp, &r.r8, &r.r9, &r.r10, &r.r11, &r.r12, &r.r13, &r.r14, &r.r15};
        if (set) {
            for (int i = 0; i < 16; i++) *g[i] = o.r[i];
            r.rip = o.rip;
            r.rflags = (r.rflags & ~0xFFFFFFFFull) | o.flags | 2;
            return ioctl(fd_, KVM_SET_REGS, &r) == 0;
        }
        kvm_sregs s{};
        kvm_fpu f{};
        if (ioctl(fd_, KVM_GET_SREGS, &s) < 0 || ioctl(fd_, KVM_GET_FPU, &f) < 0) return false;
        for (int i = 0; i < 16; i++) o.r[i] = *g[i];
        o.rip = r.rip;
        o.flags = static_cast<uint32_t>(r.rflags);
        const kvm_segment *seg[6] = {&s.cs, &s.ss, &s.ds, &s.es, &s.fs, &s.gs};
        for (int i = 0; i < 6; i++) o.seg[i] = seg[i]->selector;
        for (int i = 0; i < 8; i++) memcpy(o.st[i], f.fpr[i], 10);
        uint32_t tag = 0;                              // KVM keeps one bit for each register that is in use, the x87 two
        for (int i = 0; i < 8; i++) if (!(f.ftwx >> i & 1)) tag |= 3u << (i * 2);
        o.fpu[0] = f.fcw; o.fpu[1] = f.fsw; o.fpu[2] = tag; o.fpu[4] = static_cast<uint32_t>(f.last_ip); o.fpu[6] = static_cast<uint32_t>(f.last_dp); o.fpu[7] = f.last_opcode;
        memcpy(o.xmm, f.xmm, sizeof o.xmm);
        o.mxcsr = f.mxcsr;
        o.fsBase = s.fs.base; o.gsBase = s.gs.base;
        o.cr0 = s.cr0; o.cr2 = s.cr2; o.cr3 = s.cr3; o.cr4 = s.cr4; o.efer = s.efer;
        return true;
    }

    uint64_t physical(uint64_t address) override
    {
        kvm_translation t{};
        t.linear_address = address;
        return ioctl(fd_, KVM_TRANSLATE, &t) == 0 && t.valid ? t.physical_address : ~0ull;
    }

    bool debug(bool on, bool step, const std::vector<HardwarePoint> &points) override
    {
        kvm_guest_debug d{};
        if (on) d.control = KVM_GUESTDBG_ENABLE | KVM_GUESTDBG_USE_SW_BP;
        if (on && step) d.control |= KVM_GUESTDBG_SINGLESTEP | all_.stepsQuietly;
        if (on && !points.empty()) {
            d.control |= KVM_GUESTDBG_USE_HW_BP;
            uint64_t seven = 0x600;                    // exact, and a bit that is always one
            for (size_t i = 0; i < points.size() && i < 4; i++) {
                auto &p = points[i];
                uint64_t kind = p.kind == HardwarePoint::Run ? 0 : p.kind == HardwarePoint::Write ? 1 : 3, len = p.size == 8 ? 2 : static_cast<uint64_t>(p.size - 1);
                d.arch.debugreg[i] = p.address;
                seven |= 2ull << (i * 2) | (kind | len << 2) << (16 + i * 4);
            }
            d.arch.debugreg[7] = seven;
        }
        control_ = d;
        return ioctl(fd_, KVM_SET_GUEST_DEBUG, &d) == 0;
    }

    DebugStop stop() override
    {
        auto &a = run_->debug.arch;
        if (a.exception == 3) return {DebugStop::Software, a.pc, -1};
        for (int i = 0; i < 4; i++) if (a.dr6 >> i & 1) return {DebugStop::Hardware, a.pc, i};
        return {DebugStop::Step, a.pc, -1};
    }

    void giveBreakpoint() override
    {
        kvm_guest_debug d = control_;
        d.control |= KVM_GUESTDBG_INJECT_BP;           // once, right now
        ioctl(fd_, KVM_SET_GUEST_DEBUG, &d);
    }

    std::string describe() override
    {
        kvm_regs r{};
        kvm_sregs s{};
        if (ioctl(fd_, KVM_GET_REGS, &r) < 0 || ioctl(fd_, KVM_GET_SREGS, &s) < 0) return error_;
        char b[512];
        snprintf(b, sizeof b,
                 "%s\nrip=%016llx rsp=%016llx rflags=%llx\nrax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n"
                 "rsi=%016llx rdi=%016llx rbp=%016llx cr0=%llx cr2=%llx cr3=%llx cr4=%llx efer=%llx",
                 error_.c_str(), r.rip, r.rsp, r.rflags, r.rax, r.rbx, r.rcx, r.rdx, r.rsi, r.rdi, r.rbp,
                 s.cr0, s.cr2, s.cr3, s.cr4, s.efer);
        return b;
    }

    double seconds() override
    {
        clockid_t c;
        timespec t;
        if (!hasThread_.load(std::memory_order_acquire) || pthread_getcpuclockid(thread_.load(std::memory_order_relaxed), &c) || clock_gettime(c, &t)) return 0;
        return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) / 1e9;
    }

private:
    // What the old controllers have for this processor, as soon as it can take it.
    void old()
    {
        run_->request_interrupt_window = 0;
        if (!all_.chip->waiting()) return;
        if (!run_->ready_for_interrupt_injection) { run_->request_interrupt_window = 1; return; }
        int v = all_.chip->take();
        if (v < 0) return;
        kvm_interrupt i{static_cast<uint32_t>(v)};
        ioctl(fd_, KVM_INTERRUPT, &i);
        run_->ready_for_interrupt_injection = 0;
        run_->request_interrupt_window = all_.chip->waiting();
    }

    int fd_;
    kvm_run *run_;
    size_t len_;
    const Shared &all_;
    bool first_;
    std::atomic<pthread_t> thread_{};
    std::atomic<bool> hasThread_{false};
    std::string error_;
    kvm_guest_debug control_{};
};

class Kvm final : public Hypervisor {
public:
    ~Kvm() override
    {
        all_.chip.reset();
        if (vm_ >= 0) close(vm_);
        if (kvm_ >= 0) close(kvm_);
    }

    bool open(std::string &err)
    {
        kvm_ = ::open("/dev/kvm", O_RDWR | O_CLOEXEC);
        if (kvm_ < 0) {
            if (errno == ENOENT) err = "This PC has no KVM. Turn on virtualization (SVM or VT-x) in the BIOS settings.";
            else if (errno == EACCES) err = "This user may not use KVM. Run: sudo usermod -aG kvm $USER, then log out and in.";
            else err = sysErr("/dev/kvm");
            return false;
        }
        if (ioctl(kvm_, KVM_GET_API_VERSION, 0) != KVM_API_VERSION) { err = "unknown KVM version"; return false; }
        do vm_ = ioctl(kvm_, KVM_CREATE_VM, 0); while (vm_ < 0 && errno == EINTR);
        if (vm_ < 0) {
            err = errno == EBUSY ? "Another virtual machine program (VirtualBox?) is using the processor's virtualization."
                                 : sysErr("KVM_CREATE_VM");
            return false;
        }
        uint64_t ident = 0xFFFBC000;                   // Intel needs a page and a TSS of its own below the BIOS
        ioctl(vm_, KVM_SET_IDENTITY_MAP_ADDR, &ident);
        ioctl(vm_, KVM_SET_TSS_ADDR, 0xFFFBD000);
        if (getenv("QUINVM_OWN_CHIPS")) {
            kvm_enable_cap cap{};
            cap.cap = KVM_CAP_SPLIT_IRQCHIP;
            cap.args[0] = 24;
            if (ioctl(vm_, KVM_ENABLE_CAP, &cap) < 0) { err = sysErr("KVM_CAP_SPLIT_IRQCHIP"); return false; }
            all_.chip = std::make_unique<IrqChip>([this](const IrqChip::Message &m) {
                msi(0xFEE00000 | static_cast<uint32_t>(m.target) << 12 | (m.logical ? 4u : 0u), m.vector | static_cast<uint32_t>(m.mode) << 8 | (m.level ? 0xC000u : 0u));
            }, [this] { if (auto *v = first_.load()) v->kick(); });
            return common();
        }
        if (ioctl(vm_, KVM_CREATE_IRQCHIP, 0) < 0) { err = sysErr("KVM_CREATE_IRQCHIP"); return false; }
        kvm_pit_config pit{};
        pit.flags = KVM_PIT_SPEAKER_DUMMY;             // port 0x61, which Quin's timer calibration uses
        if (ioctl(vm_, KVM_CREATE_PIT2, &pit) < 0) { err = sysErr("KVM_CREATE_PIT2"); return false; }
        kvm_reinject_control rc{};
        rc.pit_reinject = 0;                           // a late tick is dropped; Quin's clock follows the TSC
        ioctl(vm_, KVM_REINJECT_CONTROL, &rc);
        return routes(err) && common();
    }

    bool common()
    {
        slots_ = ioctl(kvm_, KVM_CHECK_EXTENSION, KVM_CAP_NR_MEMSLOTS);
        if (int n = ioctl(vm_, KVM_CHECK_EXTENSION, KVM_CAP_XSAVE2); n > 0) all_.xsave = std::max(all_.xsave, static_cast<size_t>(n));
        if (int n = ioctl(kvm_, KVM_CHECK_EXTENSION, KVM_CAP_SET_GUEST_DEBUG2); n > 0) all_.stepsQuietly = static_cast<uint32_t>(n) & KVM_GUESTDBG_BLOCKIRQ;
        kvm_msr_list none{};
        ioctl(kvm_, KVM_GET_MSR_INDEX_LIST, &none);
        std::vector<uint32_t> list(none.nmsrs + 1);
        list[0] = none.nmsrs;
        if (none.nmsrs && !ioctl(kvm_, KVM_GET_MSR_INDEX_LIST, list.data())) all_.msrs.assign(list.begin() + 1, list.end());

        struct sigaction sa{};
        sa.sa_handler = [](int) {};                    // only there to interrupt KVM_RUN
        sigaction(kKickSignal, &sa, nullptr);
        return true;
    }

    bool addRam(uint64_t gpa, void *host, uint64_t size) override
    {
        kvm_userspace_memory_region m{};
        m.slot = nextSlot_++;
        m.guest_phys_addr = gpa;
        m.memory_size = size;
        m.userspace_addr = reinterpret_cast<uintptr_t>(host);
        return static_cast<int>(m.slot) < slots_ && ioctl(vm_, KVM_SET_USER_MEMORY_REGION, &m) == 0;
    }

    std::unique_ptr<Vcpu> createVcpu(int index, int count, std::string &err) override
    {
        int fd = ioctl(vm_, KVM_CREATE_VCPU, index);
        if (fd < 0) { err = sysErr("KVM_CREATE_VCPU"); return nullptr; }
        int len = ioctl(kvm_, KVM_GET_VCPU_MMAP_SIZE, 0);
        void *run = len > 0 ? mmap(nullptr, static_cast<size_t>(len), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
        if (run == MAP_FAILED) { err = sysErr("vcpu mmap"); close(fd); return nullptr; }
        auto cpu = std::make_unique<KvmVcpu>(fd, static_cast<kvm_run *>(run), static_cast<size_t>(len), all_, index == 0);
        if (!cpuid(fd, index, count, err)) return nullptr;
        kvm_mp_state mp{};                             // CPU 0 runs; the others wait for Quin's INIT and SIPI
        mp.mp_state = index == 0 ? KVM_MP_STATE_RUNNABLE : KVM_MP_STATE_UNINITIALIZED;
        if (ioctl(fd, KVM_SET_MP_STATE, &mp) < 0) { err = sysErr("KVM_SET_MP_STATE"); return nullptr; }
        if (index == 0) first_ = cpu.get();
        return cpu;
    }

    void irq(int gsi, bool level) override
    {
        if (all_.chip) { all_.chip->irq(gsi, level); return; }
        kvm_irq_level l{};
        l.irq = static_cast<uint32_t>(gsi);
        l.level = level;
        ioctl(vm_, KVM_IRQ_LINE, &l);
    }

    void msi(uint64_t addr, uint32_t data) override
    {
        kvm_msi m{};
        m.address_lo = static_cast<uint32_t>(addr);
        m.address_hi = static_cast<uint32_t>(addr >> 32);
        m.data = data;
        ioctl(vm_, KVM_SIGNAL_MSI, &m);
    }

    void state(Archive &a) override
    {
        a.mark("controllers");
        all_.tscThen = all_.tscNow = __rdtsc();
        a & all_.tscThen;
        if (all_.chip) all_.chip->state(a);
        for (uint32_t i = 0; i < 3 && !all_.chip; i++) {             // the two old controllers and the I/O APIC
            kvm_irqchip c{};
            c.chip_id = i;
            if (!a.loading && ioctl(vm_, KVM_GET_IRQCHIP, &c) < 0) a.bad = true;
            a & c;
            a.check(c.chip_id == i);
            if (a.loading && !a.bad && ioctl(vm_, KVM_SET_IRQCHIP, &c) < 0) a.bad = true;
        }
        if (!all_.chip) {
            kvm_pit_state2 p{};
            if (!a.loading && ioctl(vm_, KVM_GET_PIT2, &p) < 0) a.bad = true;
            a & p;
            if (a.loading && !a.bad && ioctl(vm_, KVM_SET_PIT2, &p) < 0) a.bad = true;
        }
        kvm_clock_data k{};                            // for a guest that uses KVM's own clock
        if (!a.loading) ioctl(vm_, KVM_GET_CLOCK, &k);
        a & k.clock;
        k.flags = 0;
        if (a.loading && !a.bad) ioctl(vm_, KVM_SET_CLOCK, &k);
    }

    std::string processor() override
    {
        unsigned r[12] = {}, a, b, c, d;
        for (unsigned i = 0; i < 3; i++) __get_cpuid(0x80000002 + i, &r[i * 4], &r[i * 4 + 1], &r[i * 4 + 2], &r[i * 4 + 3]);
        std::string s(reinterpret_cast<char *>(r), sizeof r);
        s = s.c_str();
        while (!s.empty() && s.back() == ' ') s.pop_back();
        // A setting in the BIOS, or an update, can take abilities away that Quin has already seen.
        char f[64] = {};
        if (__get_cpuid(1, &a, &b, &c, &d)) snprintf(f, sizeof f, " %x %x", a, c & ~(1u << 27));
        return s + f + " " + std::to_string(all_.xsave);
    }

private:
    // As on a PC: 0-15 reach both the old controllers and the I/O APIC, and the timer arrives on the I/O APIC's pin 2.
    bool routes(std::string &err)
    {
        std::vector<kvm_irq_routing_entry> e;
        auto add = [&](uint32_t gsi, uint32_t chip, uint32_t pin) {
            kvm_irq_routing_entry r{};
            r.gsi = gsi; r.type = KVM_IRQ_ROUTING_IRQCHIP; r.u.irqchip.irqchip = chip; r.u.irqchip.pin = pin;
            e.push_back(r);
        };
        for (uint32_t i = 0; i < 16; i++)
            if (i != 2) add(i, i < 8 ? KVM_IRQCHIP_PIC_MASTER : KVM_IRQCHIP_PIC_SLAVE, i & 7);
        for (uint32_t i = 0; i < 24; i++)
            if (i != 2) add(i, KVM_IRQCHIP_IOAPIC, i == 0 ? 2 : i);
        std::vector<uint8_t> buf(sizeof(kvm_irq_routing) + e.size() * sizeof(e[0]));
        auto *r = reinterpret_cast<kvm_irq_routing *>(buf.data());
        r->nr = static_cast<uint32_t>(e.size());
        memcpy(r->entries, e.data(), e.size() * sizeof(e[0]));
        if (ioctl(vm_, KVM_SET_GSI_ROUTING, r) < 0) { err = sysErr("KVM_SET_GSI_ROUTING"); return false; }
        return true;
    }

    // The guest sees this PC's processor, with its own CPU numbers.
    bool cpuid(int fd, int index, int count, std::string &err)
    {
        constexpr uint32_t kMax = 256;
        std::vector<uint8_t> buf(sizeof(kvm_cpuid2) + kMax * sizeof(kvm_cpuid_entry2));
        auto *c = reinterpret_cast<kvm_cpuid2 *>(buf.data());
        c->nent = kMax;
        if (ioctl(kvm_, KVM_GET_SUPPORTED_CPUID, c) < 0) { err = sysErr("KVM_GET_SUPPORTED_CPUID"); return false; }
        auto id = static_cast<uint32_t>(index);
        uint32_t shift = 0;
        while ((1 << shift) < count) shift++;
        for (uint32_t i = 0; i < c->nent; i++) {
            auto &e = c->entries[i];
            switch (e.function) {
            case 1:
                e.ebx = (e.ebx & 0xFFFF) | (static_cast<uint32_t>(count) << 16) | (id << 24);
                e.ecx |= 1u << 31;                     // "there is a hypervisor"
                if (count > 1) e.edx |= 1u << 28;
                break;
            case 0xB:
            case 0x1F:                                 // one thread per core, all cores in one package
                e.edx = id;
                e.ecx = e.index & 0xFF;
                if (e.index == 0) { e.eax = 0; e.ebx = 1; e.ecx |= 1u << 8; }
                else if (e.index == 1) { e.eax = shift; e.ebx = static_cast<uint32_t>(count); e.ecx |= 2u << 8; }
                else { e.eax = 0; e.ebx = 0; }
                break;
            case 0x80000008:
                e.ecx = (shift << 12) | static_cast<uint32_t>(count - 1);
                break;
            case 0x8000001E:
                e.eax = id;
                e.ebx = id;
                e.ecx = 0;
                break;
            }
        }
        if (ioctl(fd, KVM_SET_CPUID2, c) < 0) { err = sysErr("KVM_SET_CPUID2"); return false; }
        return true;
    }

    Shared all_;
    std::atomic<Vcpu *> first_{nullptr};
    int kvm_ = -1, vm_ = -1, slots_ = 0;
    uint32_t nextSlot_ = 0;
};

} // namespace

std::unique_ptr<Hypervisor> Hypervisor::create(std::string &err)
{
    auto k = std::make_unique<Kvm>();
    if (!k->open(err)) return nullptr;
    return k;
}

} // namespace qv
