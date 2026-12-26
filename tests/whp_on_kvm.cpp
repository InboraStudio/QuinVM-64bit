// whp_on_kvm.cpp -- a stand-in for WinHvPlatform.dll that runs on this Linux PC's KVM, so that whpx.cpp can be tried in Wine.
// Only for tests: `cmake --build build-win --target whp-on-kvm`, put WinHvPlatform.dll beside quinvm-headless.exe, set
// QUINVM_WHP_DLL_HERE=1. It needs a Wine that lets a program call Linux directly (11.0 does, 11.11 does not).
// It behaves as Windows is documented to, and where that is unclear in the less helpful way: a cancel is forgotten when the
// processor does not run, and only every other memory access comes with its instruction.
// It cannot do: CPUID exits (it gives the answers itself), string instructions on ports, breakpoints.
#include "../engine/hv/decode.h"
#include <winsock2.h>
#include <windows.h>
#include <winhvplatform.h>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>
#undef __cdecl
#include <linux/kvm.h>

#undef OUT
#define OUT extern "C" HRESULT WINAPI
namespace {

long long sys(long long n, long long a = 0, long long b = 0, long long c = 0, long long d = 0, long long e = 0, long long f = 0)
{
    register long long r10 asm("r10") = d;
    register long long r8 asm("r8") = e;
    register long long r9 asm("r9") = f;
    long long r;
    asm volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return r;
}
long long ctl(int fd, unsigned long long op, const void *p) { return sys(16, fd, static_cast<long long>(op), reinterpret_cast<long long>(p)); }
long long ctl(int fd, unsigned long long op, long long v) { return sys(16, fd, static_cast<long long>(op), v); }

HRESULT no(const char *what, long long r = 0) { fprintf(stderr, "[whp-on-kvm] %s: %lld\n", what, r); fflush(stderr); return E_FAIL; }

asm(".globl qv_nothing\nqv_nothing: ret\n.globl qv_back\nqv_back: mov $15, %eax\nsyscall\n");
extern "C" void qv_nothing();
extern "C" void qv_back();
constexpr int kSignal = 62;

struct Cpu {
    int fd = -1;
    kvm_run *run = nullptr;
    std::atomic<bool> running{false}, cancel{false};
    std::atomic<long long> thread{0};
    bool window = false, bytes = false;
};
struct Vm { int kvm = -1, vm = -1; unsigned count = 1; std::vector<Cpu> cpus; std::vector<kvm_userspace_memory_region> ram; } g;

uint8_t *at(uint64_t p) { for (auto &r : g.ram) if (p >= r.guest_phys_addr && p - r.guest_phys_addr < r.memory_size) return reinterpret_cast<uint8_t *>(r.userspace_addr + (p - r.guest_phys_addr)); return nullptr; }
uint64_t physical(Cpu &c, uint64_t a) { kvm_translation t{}; t.linear_address = a; return ctl(c.fd, KVM_TRANSLATE, &t) == 0 && t.valid ? t.physical_address : ~0ull; }

WHV_X64_SEGMENT_REGISTER seg(const kvm_segment &k)
{
    WHV_X64_SEGMENT_REGISTER s{};
    s.Base = k.base; s.Limit = k.limit; s.Selector = k.selector; s.SegmentType = k.type; s.NonSystemSegment = k.s; s.DescriptorPrivilegeLevel = k.dpl; s.Present = k.present; s.Available = k.avl; s.Long = k.l; s.Default = k.db; s.Granularity = k.g;
    return s;
}
kvm_segment seg(const WHV_X64_SEGMENT_REGISTER &s)
{
    kvm_segment k{};
    k.base = s.Base; k.limit = s.Limit; k.selector = s.Selector; k.type = s.SegmentType; k.s = s.NonSystemSegment; k.dpl = s.DescriptorPrivilegeLevel; k.present = s.Present; k.avl = s.Available; k.l = s.Long; k.db = s.Default; k.g = s.Granularity;
    k.unusable = !s.Present;
    return k;
}

struct Msr { WHV_REGISTER_NAME n; uint32_t i; };
constexpr Msr kMsrs[] = {{WHvX64RegisterTsc, 0x10}, {WHvX64RegisterKernelGsBase, 0xC0000102}, {WHvX64RegisterPat, 0x277}, {WHvX64RegisterSysenterCs, 0x174}, {WHvX64RegisterSysenterEsp, 0x175}, {WHvX64RegisterSysenterEip, 0x176},
                         {WHvX64RegisterStar, 0xC0000081}, {WHvX64RegisterLstar, 0xC0000082}, {WHvX64RegisterCstar, 0xC0000083}, {WHvX64RegisterSfmask, 0xC0000084}, {WHvX64RegisterTscAux, 0xC0000103}, {WHvX64RegisterTscDeadline, 0x6E0}};

// One register, either way. What is used most is read once for all of a call.
struct Registers {
    Cpu &c;
    kvm_regs r{};
    kvm_sregs s{};
    kvm_fpu f{};
    bool hr = false, hs = false, hf = false, dr = false, ds = false, df = false;
    kvm_regs &regs() { if (!hr) ctl(c.fd, KVM_GET_REGS, &r), hr = true; return r; }
    kvm_sregs &sregs() { if (!hs) ctl(c.fd, KVM_GET_SREGS, &s), hs = true; return s; }
    kvm_fpu &fpu() { if (!hf) ctl(c.fd, KVM_GET_FPU, &f), hf = true; return f; }
    bool done() { long long e = 0; if (ds) e |= ctl(c.fd, KVM_SET_SREGS, &s); if (dr) e |= ctl(c.fd, KVM_SET_REGS, &r); if (df) e |= ctl(c.fd, KVM_SET_FPU, &f); return e == 0; }
    __u64 *general(int n)
    {
        auto &x = regs();
        __u64 *a[18] = {&x.rax, &x.rcx, &x.rdx, &x.rbx, &x.rsp, &x.rbp, &x.rsi, &x.rdi, &x.r8, &x.r9, &x.r10, &x.r11, &x.r12, &x.r13, &x.r14, &x.r15, &x.rip, &x.rflags};
        return a[n];
    }
    bool one(WHV_REGISTER_NAME n, WHV_REGISTER_VALUE &v, bool set)
    {
        auto word = [&](__u64 &x, bool &dirty) { if (set) { x = v.Reg64; dirty = true; } else { v = {}; v.Reg64 = x; } return true; };
        if (n <= WHvX64RegisterRflags) return word(*general(n), dr);
        if (n >= WHvX64RegisterEs && n <= WHvX64RegisterTr) {
            auto &x = sregs();
            kvm_segment *a[8] = {&x.es, &x.cs, &x.ss, &x.ds, &x.fs, &x.gs, &x.ldt, &x.tr};
            auto &k = *a[n - WHvX64RegisterEs];
            if (set) { k = seg(v.Segment); ds = true; } else { v = {}; v.Segment = seg(k); }
            return true;
        }
        if (n == WHvX64RegisterIdtr || n == WHvX64RegisterGdtr) {
            auto &t = n == WHvX64RegisterIdtr ? sregs().idt : sregs().gdt;
            if (set) { t.base = v.Table.Base; t.limit = v.Table.Limit; ds = true; } else { v = {}; v.Table.Base = t.base; v.Table.Limit = t.limit; }
            return true;
        }
        switch (n) {
        case WHvX64RegisterCr0: return word(sregs().cr0, ds);
        case WHvX64RegisterCr2: return word(sregs().cr2, ds);
        case WHvX64RegisterCr3: return word(sregs().cr3, ds);
        case WHvX64RegisterCr4: return word(sregs().cr4, ds);
        case WHvX64RegisterCr8: return word(sregs().cr8, ds);
        case WHvX64RegisterEfer: return word(sregs().efer, ds);
        case WHvX64RegisterApicBase: return word(sregs().apic_base, ds);
        case WHvX64RegisterXCr0: {
            kvm_xcrs x{};
            ctl(c.fd, KVM_GET_XCRS, &x);
            if (!set) { v = {}; v.Reg64 = x.xcrs[0].value; return true; }
            x.nr_xcrs = 1; x.xcrs[0].value = v.Reg64;
            return ctl(c.fd, KVM_SET_XCRS, &x) == 0;
        }
        case WHvX64RegisterDr0: case WHvX64RegisterDr1: case WHvX64RegisterDr2: case WHvX64RegisterDr3: case WHvX64RegisterDr6: case WHvX64RegisterDr7: {
            kvm_debugregs d{};
            ctl(c.fd, KVM_GET_DEBUGREGS, &d);
            __u64 &x = n == WHvX64RegisterDr6 ? d.dr6 : n == WHvX64RegisterDr7 ? d.dr7 : d.db[n - WHvX64RegisterDr0];
            bool dirty = false;
            word(x, dirty);
            return !dirty || ctl(c.fd, KVM_SET_DEBUGREGS, &d) == 0;
        }
        case WHvRegisterPendingInterruption: case WHvRegisterInterruptState: case WHvRegisterPendingEvent: {
            kvm_vcpu_events e{};
            ctl(c.fd, KVM_GET_VCPU_EVENTS, &e);
            if (n == WHvRegisterInterruptState) {
                if (!set) { v = {}; v.InterruptState.InterruptShadow = e.interrupt.shadow != 0; v.InterruptState.NmiMasked = e.nmi.masked; return true; }
                e.interrupt.shadow = v.InterruptState.InterruptShadow ? 1 : 0;
                e.flags = KVM_VCPUEVENT_VALID_SHADOW;
                return ctl(c.fd, KVM_SET_VCPU_EVENTS, &e) == 0;
            }
            if (!set) {
                v = {};
                if (n == WHvRegisterPendingInterruption && e.interrupt.injected) { v.PendingInterruption.InterruptionPending = 1; v.PendingInterruption.InterruptionVector = e.interrupt.nr; }
                return true;
            }
            if (n == WHvRegisterPendingInterruption) {
                if (!v.PendingInterruption.InterruptionPending) return true;
                kvm_interrupt i{v.PendingInterruption.InterruptionVector};
                return ctl(c.fd, KVM_INTERRUPT, &i) == 0;
            }
            if (!v.ExtIntEvent.EventPending) return true;
            if (v.ExtIntEvent.EventType == WHvX64PendingEventExtInt) {
                if (!c.run->ready_for_interrupt_injection) { no("an interrupt although the processor takes none"); return false; }
                kvm_interrupt i{static_cast<__u32>(v.ExtIntEvent.Vector)};
                return ctl(c.fd, KVM_INTERRUPT, &i) == 0;
            }
            e.exception.injected = 1; e.exception.nr = static_cast<__u8>(v.ExceptionEvent.Vector); e.exception.has_error_code = v.ExceptionEvent.DeliverErrorCode; e.exception.error_code = v.ExceptionEvent.ErrorCode;
            e.flags = 0;
            return ctl(c.fd, KVM_SET_VCPU_EVENTS, &e) == 0;
        }
        case WHvX64RegisterDeliverabilityNotifications: if (set) c.window = v.DeliverabilityNotifications.InterruptNotification; return true;
        case WHvRegisterInternalActivityState: {
            kvm_mp_state m{};
            ctl(c.fd, KVM_GET_MP_STATE, &m);
            if (!set) { v = {}; v.InternalActivity.StartupSuspend = m.mp_state == KVM_MP_STATE_UNINITIALIZED; v.InternalActivity.HaltSuspend = m.mp_state == KVM_MP_STATE_HALTED; return true; }
            m.mp_state = v.InternalActivity.StartupSuspend ? KVM_MP_STATE_UNINITIALIZED : v.InternalActivity.HaltSuspend ? KVM_MP_STATE_HALTED : KVM_MP_STATE_RUNNABLE;
            return ctl(c.fd, KVM_SET_MP_STATE, &m) == 0;
        }
        case WHvX64RegisterFpControlStatus: { auto &x = fpu(); if (!set) { v = {}; v.FpControlStatus.FpControl = x.fcw; v.FpControlStatus.FpStatus = x.fsw; v.FpControlStatus.FpTag = x.ftwx; } return !set; }
        case WHvX64RegisterXmmControlStatus: if (!set) { v = {}; v.XmmControlStatus.XmmStatusControl = fpu().mxcsr; } return !set;
        default: break;
        }
        if (n >= WHvX64RegisterXmm0 && n < WHvX64RegisterXmm0 + 16) { auto *p = fpu().xmm[n - WHvX64RegisterXmm0]; if (set) { memcpy(p, &v, 16); df = true; } else memcpy(&v, p, 16); return true; }
        if (n >= WHvX64RegisterFpMmx0 && n <= WHvX64RegisterFpMmx7) { v = {}; memcpy(&v, fpu().fpr[n - WHvX64RegisterFpMmx0], 10); return !set; }
        for (auto &m : kMsrs) if (m.n == n) {
            struct { kvm_msrs h; kvm_msr_entry e; } q{};
            q.h.nmsrs = 1; q.e.index = m.i; q.e.data = v.Reg64;
            if (set) return ctl(c.fd, KVM_SET_MSRS, &q) == 1;
            v = {};
            if (ctl(c.fd, KVM_GET_MSRS, &q) != 1) return false;
            v.Reg64 = q.e.data;
            return true;
        }
        return false;
    }
};

void look(Cpu &c, WHV_VP_EXIT_CONTEXT &v)
{
    kvm_regs r{};
    kvm_sregs s{};
    kvm_vcpu_events e{};
    ctl(c.fd, KVM_GET_REGS, &r);
    ctl(c.fd, KVM_GET_SREGS, &s);
    ctl(c.fd, KVM_GET_VCPU_EVENTS, &e);
    v.ExecutionState.Cpl = s.ss.dpl; v.ExecutionState.Cr0Pe = s.cr0 & 1; v.ExecutionState.EferLma = s.efer >> 10 & 1; v.ExecutionState.InterruptShadow = e.interrupt.shadow != 0;
    v.Cs = seg(s.cs); v.Rip = r.rip; v.Rflags = r.rflags; v.Cr8 = s.cr8 & 15;
}

// KVM has already done half of the instruction: it is finished, and then the processor is put back in front of it.
long long finish(Cpu &c) { long long r; do { c.run->immediate_exit = 1; r = sys(16, c.fd, KVM_RUN, 0); } while (r == 0); c.run->immediate_exit = 0; return r; }

HRESULT memory(Cpu &c, WHV_RUN_VP_EXIT_CONTEXT &x)
{
    auto m = c.run->mmio;
    kvm_regs r{};
    kvm_fpu f{};
    ctl(c.fd, KVM_GET_REGS, &r);
    ctl(c.fd, KVM_GET_FPU, &f);
    look(c, x.VpContext);
    finish(c);
    bool wide = x.VpContext.ExecutionState.EferLma && x.VpContext.Cs.Long;
    if (m.is_write) {                                  // it stands behind it: which one was it?
        ctl(c.fd, KVM_GET_REGS, &r);
        struct Bus final : qv::DecodeBus {
            uint8_t *x = nullptr, want[8] = {};
            int size = 0, writes = 0;
            bool same = true;
            void device(uint64_t, int n, bool w, void *d) override { if (!w) { memset(d, 0, static_cast<size_t>(n)); return; } if (!writes++) same = n == size && !memcmp(d, want, static_cast<size_t>(n)); }
            bool linear(uint64_t, int, bool, void *) override { return false; }
            void xmm(int i, bool, void *d) override { memcpy(d, x + i * 16, 16); }
        };
        uint8_t code[15];
        int found = 0;
        for (int i = 0; i < 15; i++) { uint8_t *p = at(physical(c, r.rip - 15 + static_cast<unsigned>(i))); code[i] = p ? *p : 0xCC; }
        for (int n = 1; n <= 15 && !found; n++) {
            qv::DecodeCpu d;
            const __u64 a[16] = {r.rax, r.rcx, r.rdx, r.rbx, r.rsp, r.rbp, r.rsi, r.rdi, r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15};
            for (int i = 0; i < 16; i++) d.r[i] = a[i];
            d.bits = wide ? 64 : 32;
            Bus b;
            b.x = f.xmm[0]; b.size = static_cast<int>(m.len); memcpy(b.want, m.data, 8);
            if (qv::decode(code + 15 - n, static_cast<size_t>(n), d, m.phys_addr, b) == qv::Decoded::Done && d.rip == static_cast<unsigned>(n) && b.writes && b.same) found = n;
        }
        if (!found) { char t[200]; int k = snprintf(t, sizeof t, "a write of %u to %llx by", m.len, m.phys_addr); for (auto b : code) k += snprintf(t + k, sizeof t - static_cast<size_t>(k), " %02x", b); return no(t); }
        r.rip -= static_cast<unsigned>(found);
    }
    ctl(c.fd, KVM_SET_REGS, &r);
    ctl(c.fd, KVM_SET_FPU, &f);
    x.VpContext.Rip = r.rip;
    x.ExitReason = WHvRunVpExitReasonMemoryAccess;
    x.MemoryAccess.Gpa = m.phys_addr;
    x.MemoryAccess.AccessInfo.AccessType = m.is_write;
    if ((c.bytes = !c.bytes)) for (int i = 0; i < 16; i++) { uint8_t *p = at(physical(c, r.rip + static_cast<unsigned>(i))); if (!p) break; x.MemoryAccess.InstructionBytes[i] = *p; x.MemoryAccess.InstructionByteCount++; }
    return S_OK;
}

HRESULT port(Cpu &c, WHV_RUN_VP_EXIT_CONTEXT &x)
{
    auto o = c.run->io;
    if (o.count != 1) return no("a string instruction on a port", o.port);
    kvm_regs r{}, after{};
    ctl(c.fd, KVM_GET_REGS, &r);
    look(c, x.VpContext);
    finish(c);
    ctl(c.fd, KVM_GET_REGS, &after);
    if (after.rip == r.rip || after.rip - r.rip > 15) return no("a port instruction that did not end", static_cast<long long>(after.rip - r.rip));
    ctl(c.fd, KVM_SET_REGS, &r);
    x.ExitReason = WHvRunVpExitReasonX64IoPortAccess;
    x.VpContext.InstructionLength = after.rip - r.rip;
    auto &p = x.IoPortAccess;
    p.AccessInfo.IsWrite = o.direction == KVM_EXIT_IO_OUT; p.AccessInfo.AccessSize = o.size; p.PortNumber = o.port;
    p.Rax = r.rax; p.Rcx = r.rcx; p.Rsi = r.rsi; p.Rdi = r.rdi;
    return S_OK;
}

} // namespace

OUT WHvGetCapability(WHV_CAPABILITY_CODE, VOID *b, UINT32 n, UINT32 *) { memset(b, 0, n); static_cast<WHV_CAPABILITY *>(b)->HypervisorPresent = TRUE; return S_OK; }
OUT WHvCreatePartition(WHV_PARTITION_HANDLE *p)
{
    g.kvm = static_cast<int>(sys(2, reinterpret_cast<long long>("/dev/kvm"), 02000002, 0));
    if (g.kvm < 0) return no("/dev/kvm", g.kvm);
    g.vm = static_cast<int>(ctl(g.kvm, KVM_CREATE_VM, 0ll));
    if (g.vm < 0) return no("KVM_CREATE_VM", g.vm);
    uint64_t ident = 0xFFFBC000;
    ctl(g.vm, KVM_SET_IDENTITY_MAP_ADDR, &ident);
    ctl(g.vm, KVM_SET_TSS_ADDR, 0xFFFBD000ll);
    kvm_enable_cap cap{};
    cap.cap = KVM_CAP_SPLIT_IRQCHIP;
    cap.args[0] = 24;
    if (ctl(g.vm, KVM_ENABLE_CAP, &cap) < 0) return no("KVM_CAP_SPLIT_IRQCHIP");
    struct { void (*h)(); uint64_t flags; void (*back)(); uint64_t mask; } sa{qv_nothing, 0x04000000, qv_back, 0};
    if (long long e = sys(13, kSignal, reinterpret_cast<long long>(&sa), 0, 8)) return no("sigaction", e);
    *p = &g;
    return S_OK;
}
OUT WHvSetPartitionProperty(WHV_PARTITION_HANDLE, WHV_PARTITION_PROPERTY_CODE c, const VOID *b, UINT32) { if (c == WHvPartitionPropertyCodeProcessorCount) g.count = *static_cast<const UINT32 *>(b); return S_OK; }
OUT WHvSetupPartition(WHV_PARTITION_HANDLE) { g.cpus = std::vector<Cpu>(g.count); return S_OK; }
OUT WHvDeletePartition(WHV_PARTITION_HANDLE) { sys(3, g.vm); sys(3, g.kvm); g.ram.clear(); return S_OK; }
OUT WHvMapGpaRange(WHV_PARTITION_HANDLE, VOID *s, WHV_GUEST_PHYSICAL_ADDRESS a, UINT64 n, WHV_MAP_GPA_RANGE_FLAGS)
{
    if (g.cpus.empty()) return no("memory before the partition is set up");
    kvm_userspace_memory_region m{};
    m.slot = static_cast<__u32>(g.ram.size()); m.guest_phys_addr = a; m.memory_size = n; m.userspace_addr = reinterpret_cast<uintptr_t>(s);
    if (long long e = ctl(g.vm, KVM_SET_USER_MEMORY_REGION, &m)) return no("memory", e);
    g.ram.push_back(m);
    return S_OK;
}
OUT WHvTranslateGva(WHV_PARTITION_HANDLE, UINT32 i, WHV_GUEST_VIRTUAL_ADDRESS a, WHV_TRANSLATE_GVA_FLAGS, WHV_TRANSLATE_GVA_RESULT *r, WHV_GUEST_PHYSICAL_ADDRESS *p)
{
    uint64_t q = physical(g.cpus[i], a);
    r->ResultCode = q == ~0ull ? WHvTranslateGvaResultPageNotPresent : WHvTranslateGvaResultSuccess;
    *p = q;
    return S_OK;
}
OUT WHvCreateVirtualProcessor(WHV_PARTITION_HANDLE, UINT32 i, UINT32)
{
    Cpu &c = g.cpus[i];
    c.fd = static_cast<int>(ctl(g.vm, KVM_CREATE_VCPU, static_cast<long long>(i)));
    if (c.fd < 0) return no("KVM_CREATE_VCPU", c.fd);
    long long n = ctl(g.kvm, KVM_GET_VCPU_MMAP_SIZE, 0ll), p = sys(9, 0, n, 3, 1, c.fd, 0);
    if (p < 0) return no("mmap", p);
    c.run = reinterpret_cast<kvm_run *>(p);
    std::vector<uint8_t> b(sizeof(kvm_cpuid2) + 256 * sizeof(kvm_cpuid_entry2));
    auto *q = reinterpret_cast<kvm_cpuid2 *>(b.data());
    q->nent = 256;
    if (ctl(g.kvm, KVM_GET_SUPPORTED_CPUID, q) < 0) return no("KVM_GET_SUPPORTED_CPUID");
    uint32_t shift = 0;
    while ((1u << shift) < g.count) shift++;
    for (uint32_t k = 0; k < q->nent; k++) {
        auto &e = q->entries[k];
        if (e.function == 1) { e.ebx = (e.ebx & 0xFFFF) | g.count << 16 | i << 24; e.ecx = (e.ecx | 1u << 31) & ~(1u << 21); if (g.count > 1) e.edx |= 1u << 28; }
        if (e.function == 0xB || e.function == 0x1F) { e.edx = i; e.ecx = e.index & 0xFF; if (!e.index) { e.eax = 0; e.ebx = 1; e.ecx |= 1u << 8; } else if (e.index == 1) { e.eax = shift; e.ebx = g.count; e.ecx |= 2u << 8; } else e.eax = e.ebx = 0; }
        if (e.function == 0x80000008) e.ecx = shift << 12 | (g.count - 1);
        if (e.function == 0x8000001E) { e.eax = e.ebx = i; e.ecx = 0; }
    }
    if (long long e = ctl(c.fd, KVM_SET_CPUID2, q)) return no("KVM_SET_CPUID2", e);
    kvm_mp_state m{KVM_MP_STATE_RUNNABLE};
    ctl(c.fd, KVM_SET_MP_STATE, &m);
    return S_OK;
}
OUT WHvDeleteVirtualProcessor(WHV_PARTITION_HANDLE, UINT32 i) { sys(3, g.cpus[i].fd); return S_OK; }
OUT WHvRunVirtualProcessor(WHV_PARTITION_HANDLE, UINT32 i, VOID *to, UINT32 size)
{
    Cpu &c = g.cpus[i];
    WHV_RUN_VP_EXIT_CONTEXT x{};
    if (size < sizeof x) return E_INVALIDARG;
    c.thread = sys(186);
    c.run->immediate_exit = 0;
    c.cancel = false;
    c.running = true;
    HRESULT h = S_OK;
    for (;;) {
        if (c.cancel) { x.ExitReason = WHvRunVpExitReasonCanceled; look(c, x.VpContext); break; }
        c.run->request_interrupt_window = c.window;
        long long r = sys(16, c.fd, KVM_RUN, 0);
        if (r == -4 || r == -11) continue;             // EINTR: whether it was a cancel is looked at above
        if (r < 0) { h = no("KVM_RUN", r); break; }
        switch (c.run->exit_reason) {
        case KVM_EXIT_IO: h = port(c, x); break;
        case KVM_EXIT_MMIO: h = memory(c, x); break;
        case KVM_EXIT_IRQ_WINDOW_OPEN: c.window = false; x.ExitReason = WHvRunVpExitReasonX64InterruptWindow; look(c, x.VpContext); break;
        case KVM_EXIT_SHUTDOWN: x.ExitReason = WHvRunVpExitReasonUnrecoverableException; look(c, x.VpContext); break;
        case KVM_EXIT_INTR: continue;
        default: h = no("KVM exit", c.run->exit_reason);
        }
        break;
    }
    c.running = false;
    memcpy(to, &x, sizeof x);
    return h;
}
OUT WHvCancelRunVirtualProcessor(WHV_PARTITION_HANDLE, UINT32 i, UINT32)
{
    Cpu &c = g.cpus[i];
    if (!c.running) return S_OK;
    c.cancel = true;
    sys(234, sys(39), c.thread, kSignal);
    return S_OK;
}
OUT WHvGetVirtualProcessorRegisters(WHV_PARTITION_HANDLE, UINT32 i, const WHV_REGISTER_NAME *n, UINT32 k, WHV_REGISTER_VALUE *v)
{
    Registers r{.c = g.cpus[i]};
    for (UINT32 j = 0; j < k; j++) if (!r.one(n[j], v[j], false)) return E_INVALIDARG;
    return S_OK;
}
OUT WHvSetVirtualProcessorRegisters(WHV_PARTITION_HANDLE, UINT32 i, const WHV_REGISTER_NAME *n, UINT32 k, const WHV_REGISTER_VALUE *v)
{
    Registers r{.c = g.cpus[i]};
    for (UINT32 j = 0; j < k; j++) { auto x = v[j]; if (!r.one(n[j], x, true)) return E_INVALIDARG; }
    return r.done() ? S_OK : E_INVALIDARG;
}
OUT WHvRequestInterrupt(WHV_PARTITION_HANDLE, const WHV_INTERRUPT_CONTROL *c, UINT32)
{
    kvm_msi m{};
    m.address_lo = 0xFEE00000 | c->Destination << 12 | (c->DestinationMode ? 4u : 0u);
    m.data = c->Vector | static_cast<__u32>(c->Type) << 8 | (c->TriggerMode ? 0xC000u : 0u);
    ctl(g.vm, KVM_SIGNAL_MSI, &m);
    return S_OK;
}
OUT WHvGetVirtualProcessorXsaveState(WHV_PARTITION_HANDLE, UINT32 i, VOID *b, UINT32 n, UINT32 *w) { *w = 8192; return n >= 8192 && ctl(g.cpus[i].fd, KVM_GET_XSAVE2, b) == 0 ? S_OK : E_FAIL; }
OUT WHvSetVirtualProcessorXsaveState(WHV_PARTITION_HANDLE, UINT32 i, const VOID *b, UINT32) { return ctl(g.cpus[i].fd, KVM_SET_XSAVE, b) == 0 ? S_OK : E_FAIL; }
OUT WHvGetVirtualProcessorInterruptControllerState2(WHV_PARTITION_HANDLE, UINT32 i, VOID *b, UINT32, UINT32 *w) { *w = sizeof(kvm_lapic_state); return ctl(g.cpus[i].fd, KVM_GET_LAPIC, b) == 0 ? S_OK : E_FAIL; }
OUT WHvSetVirtualProcessorInterruptControllerState2(WHV_PARTITION_HANDLE, UINT32 i, const VOID *b, UINT32) { return ctl(g.cpus[i].fd, KVM_SET_LAPIC, b) == 0 ? S_OK : E_FAIL; }
OUT WHvGetVirtualProcessorCounters(WHV_PARTITION_HANDLE, UINT32, WHV_PROCESSOR_COUNTER_SET, VOID *b, UINT32 n, UINT32 *w) { memset(b, 0, n); if (w) *w = n; return S_OK; }
OUT WHvSuspendPartitionTime(WHV_PARTITION_HANDLE) { return S_OK; }
OUT WHvResumePartitionTime(WHV_PARTITION_HANDLE) { return S_OK; }
