// whpx.cpp -- Windows: the processor runs the guest through the Windows Hypervisor Platform. It brings each processor's own
// APIC; the other interrupt controllers and the timer are ours (irqchip.cpp), and so is doing the instructions that touch
// devices (decode.cpp).
// QUINVM_WHP=sipi: we start the other processors ourselves, for a Windows that does not. `quinvm check` finds out.
#include "decode.h"
#include "hv.h"
#include "irqchip.h"
#include "../pc.h"
#include <winsock2.h>
#include <windows.h>
#include <winhvplatform.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cpuid.h>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace qv {
namespace {

// Looked up while running: without the Windows feature the library is not there, and we want to say so in plain words.
struct Whp {
#define QV_WHP(X) X(GetCapability) X(CreatePartition) X(SetupPartition) X(DeletePartition) X(SetPartitionProperty) X(MapGpaRange) X(TranslateGva) \
    X(CreateVirtualProcessor) X(DeleteVirtualProcessor) X(RunVirtualProcessor) X(CancelRunVirtualProcessor) X(GetVirtualProcessorRegisters) X(SetVirtualProcessorRegisters) \
    X(RequestInterrupt) X(GetVirtualProcessorXsaveState) X(SetVirtualProcessorXsaveState) X(GetVirtualProcessorCounters) \
    X(SuspendPartitionTime) X(ResumePartitionTime) X(GetVirtualProcessorInterruptControllerState2) X(SetVirtualProcessorInterruptControllerState2)
#define X(n) decltype(&::WHv##n) n = nullptr;
    QV_WHP(X)
#undef X
    std::string missing;
    bool load()
    {
        HMODULE lib = LoadLibraryExW(L"WinHvPlatform.dll", nullptr, getenv("QUINVM_WHP_DLL_HERE") ? 0u : static_cast<DWORD>(LOAD_LIBRARY_SEARCH_SYSTEM32));
        if (!lib) { missing = "WinHvPlatform.dll"; return false; }
#define X(n) if (n = reinterpret_cast<decltype(n)>(reinterpret_cast<void *>(GetProcAddress(lib, "WHv" #n))); !n && missing.empty()) missing = "WHv" #n;
        QV_WHP(X)
#undef X
        return missing.empty();
    }
} whp;

std::string failed(const char *what, HRESULT r) { char b[160]; snprintf(b, sizeof b, "%s: error 0x%08lX from the Windows Hypervisor Platform", what, static_cast<unsigned long>(r)); return b; }

// The Windows feature can be on while Windows is told to start without its hypervisor (bcdedit), often for games or another
// virtual machine program. Reading that with bcdedit needs an administrator; what Windows was started with does not.
bool offAtStart()
{
    wchar_t b[4096];
    DWORD n = sizeof b;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control", L"SystemStartOptions", RRF_RT_REG_SZ, nullptr, b, &n)) return false;
    CharUpperW(b);
    return wcsstr(b, L"HYPERVISORLAUNCHTYPE=OFF") != nullptr;
}

using Name = WHV_REGISTER_NAME;
using Value = WHV_REGISTER_VALUE;

constexpr uint64_t kTrap = 1 << 8;
// To look at memory as the kernel may. Windows refuses to translate an address without one of the Validate flags.
constexpr auto kPeek = static_cast<WHV_TRANSLATE_GVA_FLAGS>(WHvTranslateGvaFlagValidateRead | WHvTranslateGvaFlagPrivilegeExempt);
constexpr Name kGeneral[18] = {WHvX64RegisterRax, WHvX64RegisterRcx, WHvX64RegisterRdx, WHvX64RegisterRbx, WHvX64RegisterRsp, WHvX64RegisterRbp, WHvX64RegisterRsi, WHvX64RegisterRdi, WHvX64RegisterR8, WHvX64RegisterR9,
                               WHvX64RegisterR10, WHvX64RegisterR11, WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14, WHvX64RegisterR15, WHvX64RegisterRip, WHvX64RegisterRflags};

struct Ram { uint64_t start, size; uint8_t *host; };

class WhpVcpu;

// What all processors share.
struct Partition {
    WHV_PARTITION_HANDLE p = nullptr;
    std::unique_ptr<IrqChip> chip;
    std::vector<Ram> ram;
    std::vector<WhpVcpu *> cpus;
    std::atomic<bool> timeStands{false};
    bool startThem = false;                            // the other processors, by hand
    std::atomic<int> debugged{0};                      // how many of them have a debugger
    uint8_t *at(uint64_t gpa, uint64_t n) const
    {
        for (auto &r : ram) if (gpa >= r.start && gpa - r.start < r.size && n <= r.size - (gpa - r.start)) return r.host + (gpa - r.start);
        return nullptr;
    }
    void timeGoesOn() { if (timeStands.load(std::memory_order_relaxed) && timeStands.exchange(false)) whp.ResumePartitionTime(p); }
};

class WhpVcpu final : public Vcpu, DecodeBus {
public:
    WhpVcpu(Partition &all, int index, int count) : all_(all), index_(static_cast<uint32_t>(index)), count_(static_cast<uint32_t>(count)) {}
    ~WhpVcpu() override { whp.DeleteVirtualProcessor(all_.p, index_); }

    bool enter32(uint32_t eip, uint32_t eax, uint32_t ebx) override
    {
        Value code{}, data{}, zero{};
        code.Segment.Limit = 0xFFFFFFFF; code.Segment.Selector = 0x08; code.Segment.SegmentType = 11; code.Segment.NonSystemSegment = 1; code.Segment.Present = 1; code.Segment.Default = 1; code.Segment.Granularity = 1;
        data = code;
        data.Segment.Selector = 0x10; data.Segment.SegmentType = 3;
        std::vector<Name> n{WHvX64RegisterCs, WHvX64RegisterDs, WHvX64RegisterEs, WHvX64RegisterFs, WHvX64RegisterGs, WHvX64RegisterSs, WHvX64RegisterCr0, WHvX64RegisterCr3, WHvX64RegisterCr4, WHvX64RegisterEfer};
        std::vector<Value> v{code, data, data, data, data, data, number(0x11), zero, zero, zero};    // protected mode, no paging
        for (int i = 0; i < 18; i++) { n.push_back(kGeneral[i]); v.push_back(number(i == 0 ? eax : i == 3 ? ebx : i == 16 ? eip : i == 17 ? 2 : 0)); }
        return set(n.data(), v.data(), n.size());
    }

    // The others wait for Quin's INIT and SIPI.
    bool waitForStart()
    {
        if (all_.startThem) { waits_ = true; return true; }
        Value v{};
        v.InternalActivity.StartupSuspend = 1;
        Name n = WHvRegisterInternalActivityState;
        return set(&n, &v, 1);
    }

    RunResult run(ExitHandler &h) override
    {
        all_.timeGoesOn();
        if (waits_) {                                  // only with startThem
            std::unique_lock g(m_);
            cv_.wait(g, [this] { return !waits_ || kicked_.load(); });
            if (waits_) return RunResult::Interrupted;
        }
        if (index_ == 0) old();
        if (step_ && !stepping_) stepOn(true);

        epoch_.fetch_add(1);
        running_.store(true);
        if (kicked_.load()) { running_.store(false); return RunResult::Interrupted; }
        HRESULT r = whp.RunVirtualProcessor(all_.p, index_, &x_, sizeof x_);
        running_.store(false);
        if (FAILED(r)) { error_ = failed("WHvRunVirtualProcessor", r); return RunResult::Error; }
        h_ = &h;
        switch (x_.ExitReason) {
        case WHvRunVpExitReasonMemoryAccess: return memory();
        case WHvRunVpExitReasonX64IoPortAccess: return port();
        case WHvRunVpExitReasonX64Cpuid: return cpuid();
        case WHvRunVpExitReasonX64MsrAccess: return msr();
        case WHvRunVpExitReasonX64InterruptWindow: window_ = false; ready_ = true; return RunResult::Interrupted;
        case WHvRunVpExitReasonX64ApicEoi: all_.chip->eoi(static_cast<uint8_t>(x_.ApicEoi.InterruptVector)); return RunResult::Again;
        case WHvRunVpExitReasonX64ApicInitSipiTrap: start(x_.ApicInitSipi.ApicIcr); return RunResult::Again;
        case WHvRunVpExitReasonException: return exception();
        case WHvRunVpExitReasonCanceled: return RunResult::Interrupted;
        case WHvRunVpExitReasonNone: return RunResult::Interrupted;
        case WHvRunVpExitReasonX64Halt: {              // Windows normally keeps a sleeping processor to itself
            std::unique_lock g(m_);
            cv_.wait_for(g, std::chrono::milliseconds(1), [this] { return kicked_.load(); });
            return RunResult::Interrupted;
        }
        case WHvRunVpExitReasonUnrecoverableException: return RunResult::Shutdown;     // triple fault: how a PC resets when all else fails
        case WHvRunVpExitReasonInvalidVpRegisterValue: error_ = "Windows refused the processor's registers"; return RunResult::Error;
        case WHvRunVpExitReasonUnsupportedFeature: error_ = "the guest used something Windows does not offer (" + std::to_string(x_.UnsupportedFeature.FeatureCode) + ")"; return RunResult::Error;
        default: error_ = "unexpected exit " + std::to_string(x_.ExitReason) + " from the Windows Hypervisor Platform"; return RunResult::Error;
        }
    }

    // Windows does not promise that a cancel is remembered when the processor is only just about to run, so it is repeated
    // until that run is over.
    void kick() override
    {
        { std::lock_guard g(m_); kicked_ = true; }
        cv_.notify_all();
        for (uint32_t e = epoch_.load(), i = 0; running_.load() && epoch_.load() == e; i++) {
            whp.CancelRunVirtualProcessor(all_.p, index_, 0);
            if (i < 20) SwitchToThread(); else Sleep(1);
        }
    }
    void clearKick() override { kicked_ = false; }
    RunResult settle(ExitHandler &) override { return RunResult::Interrupted; }        // what the guest asks for is always finished within run()

    double seconds() override
    {
        WHV_PROCESSOR_RUNTIME_COUNTERS c{};
        UINT32 n = 0;
        return FAILED(whp.GetVirtualProcessorCounters(all_.p, index_, WHvProcessorCounterSetRuntime, &c, sizeof c, &n)) ? 0 : static_cast<double>(c.TotalRuntime100ns) / 1e7;
    }

    void state(Archive &a) override
    {
        // Put back all at once, because half of them does not make sense without the other half. The ones after them stand alone.
        static constexpr Name kMust[] = {
            WHvX64RegisterApicBase, WHvX64RegisterEfer, WHvX64RegisterCr0, WHvX64RegisterCr2, WHvX64RegisterCr3, WHvX64RegisterCr4, WHvX64RegisterCr8,
            WHvX64RegisterCs, WHvX64RegisterDs, WHvX64RegisterEs, WHvX64RegisterFs, WHvX64RegisterGs, WHvX64RegisterSs, WHvX64RegisterLdtr, WHvX64RegisterTr, WHvX64RegisterIdtr, WHvX64RegisterGdtr,
            WHvX64RegisterKernelGsBase, WHvX64RegisterPat, WHvX64RegisterSysenterCs, WHvX64RegisterSysenterEip, WHvX64RegisterSysenterEsp, WHvX64RegisterStar, WHvX64RegisterLstar, WHvX64RegisterCstar, WHvX64RegisterSfmask};
        static constexpr Name kAlone[] = {WHvX64RegisterXCr0, WHvX64RegisterTsc, WHvX64RegisterDr0, WHvX64RegisterDr1, WHvX64RegisterDr2, WHvX64RegisterDr3, WHvX64RegisterDr6, WHvX64RegisterDr7};
        static constexpr Name kMay[] = {WHvX64RegisterTscAux, WHvX64RegisterSpecCtrl, WHvX64RegisterTsxCtrl, WHvX64RegisterXss, WHvX64RegisterUCet, WHvX64RegisterSCet, WHvX64RegisterTscAdjust, WHvX64RegisterXfd};
        static constexpr Name kEvents[] = {WHvRegisterPendingInterruption, WHvRegisterInterruptState, WHvRegisterPendingEvent, WHvRegisterInternalActivityState};
        constexpr Name kDeadline = WHvX64RegisterTscDeadline;      // starts a timer, so it comes last
        a.mark("whp cpu");
        auto must = [&](const Name *n, size_t count) {
            std::vector<Value> v(count);
            if (!a.loading && !get(n, v.data(), count)) a.bad = true;
            a & v;
            a.check(v.size() == count);
            if (!a.loading || a.bad || set(n, v.data(), count)) return;
            for (size_t i = 0; i < count; i++) if (!set(n + i, &v[i], 1)) {
                fprintf(stderr, "[QuinVM] Windows does not take register %x (%llx) of a saved processor\n", static_cast<unsigned>(n[i]), static_cast<unsigned long long>(v[i].Reg64));
                a.bad = true;
            }
        };
        auto may = [&](Name n) {
            Value v{};
            uint8_t have = !a.loading && get(&n, &v, 1);
            a & have;
            a & v;
            if (a.loading && !a.bad && have) set(&n, &v, 1);       // one this PC does not let us set stays as it is
        };
        must(kGeneral, 18);
        must(kMust, std::size(kMust));
        for (Name n : kAlone) must(&n, 1);
        for (Name n : kMay) may(n);
        std::vector<uint8_t> x(16384), l(8192);
        UINT32 n = 0;
        if (!a.loading) { if (FAILED(whp.GetVirtualProcessorXsaveState(all_.p, index_, x.data(), static_cast<UINT32>(x.size()), &n))) a.bad = true; x.resize(n); }
        a & x;
        if (a.loading && !a.bad && FAILED(whp.SetVirtualProcessorXsaveState(all_.p, index_, x.data(), static_cast<UINT32>(x.size())))) a.bad = true;
        if (!a.loading) { if (FAILED(whp.GetVirtualProcessorInterruptControllerState2(all_.p, index_, l.data(), static_cast<UINT32>(l.size()), &n))) a.bad = true; l.resize(n); }
        a & l;
        if (a.loading && !a.bad && FAILED(whp.SetVirtualProcessorInterruptControllerState2(all_.p, index_, l.data(), static_cast<UINT32>(l.size())))) a.bad = true;
        for (Name e : kEvents) must(&e, 1);
        may(kDeadline);
        uint8_t waits = waits_;
        a & waits;
        if (a.loading) { waits_ = waits; window_ = ready_ = false; }
    }

    bool registers(Registers &o, bool put) override
    {
        static constexpr int kOrder[16] = {0, 3, 1, 2, 6, 7, 5, 4, 8, 9, 10, 11, 12, 13, 14, 15};    // a debugger's order, in the processor's
        Value v[18];
        if (!get(kGeneral, v, 18)) return false;
        if (put) {
            for (int i = 0; i < 16; i++) v[kOrder[i]].Reg64 = o.r[i];
            v[16].Reg64 = o.rip;
            v[17].Reg64 = (v[17].Reg64 & ~0xFFFFFFFFull) | o.flags | 2 | (stepping_ ? kTrap : 0);
            return set(kGeneral, v, 18);
        }
        for (int i = 0; i < 16; i++) o.r[i] = v[kOrder[i]].Reg64;
        o.rip = v[16].Reg64;
        o.flags = static_cast<uint32_t>(stepping_ ? v[17].Reg64 & ~kTrap : v[17].Reg64);
        static constexpr Name kRest[] = {WHvX64RegisterCs, WHvX64RegisterSs, WHvX64RegisterDs, WHvX64RegisterEs, WHvX64RegisterFs, WHvX64RegisterGs, WHvX64RegisterCr0, WHvX64RegisterCr2, WHvX64RegisterCr3, WHvX64RegisterCr4, WHvX64RegisterEfer,
                                         WHvX64RegisterFpControlStatus, WHvX64RegisterXmmControlStatus};
        Value s[std::size(kRest)], f[24];
        Name fn[24];
        for (int i = 0; i < 24; i++) fn[i] = static_cast<Name>(i < 8 ? WHvX64RegisterFpMmx0 + i : WHvX64RegisterXmm0 + i - 8);
        if (!get(kRest, s, std::size(kRest)) || !get(fn, f, 24)) return false;
        for (int i = 0; i < 6; i++) o.seg[i] = s[i].Segment.Selector;
        o.fsBase = s[4].Segment.Base; o.gsBase = s[5].Segment.Base;
        o.cr0 = s[6].Reg64; o.cr2 = s[7].Reg64; o.cr3 = s[8].Reg64; o.cr4 = s[9].Reg64; o.efer = s[10].Reg64;
        for (int i = 0; i < 8; i++) memcpy(o.st[i], &f[i], 10);
        for (int i = 0; i < 16; i++) memcpy(o.xmm[i], &f[i + 8], 16);
        auto &c = s[11].FpControlStatus;
        uint32_t tag = 0;                              // one bit for each register that is in use, the x87 has two
        for (int i = 0; i < 8; i++) if (!(c.FpTag >> i & 1)) tag |= 3u << (i * 2);
        o.fpu[0] = c.FpControl; o.fpu[1] = c.FpStatus; o.fpu[2] = tag; o.fpu[4] = static_cast<uint32_t>(c.LastFpRip); o.fpu[6] = static_cast<uint32_t>(s[12].XmmControlStatus.LastFpRdp); o.fpu[7] = c.LastFpOp;
        o.mxcsr = s[12].XmmControlStatus.XmmStatusControl;
        return true;
    }

    uint64_t physical(uint64_t address) override
    {
        uint64_t p = 0;
        return translate(address, kPeek, p) ? p : ~0ull;
    }

    bool debug(bool on, bool step, const std::vector<HardwarePoint> &points) override
    {
        if (on != debugged_) {
            debugged_ = on;
            int n = all_.debugged += on ? 1 : -1;
            WHV_PARTITION_PROPERTY p{};
            p.ExceptionExitBitmap = n ? 1u << 1 | 1u << 3 : 0;     // debug and breakpoint
            if (FAILED(whp.SetPartitionProperty(all_.p, WHvPartitionPropertyCodeExceptionExitBitmap, &p, sizeof p.ExceptionExitBitmap))) return false;
        }
        step_ = on && step;
        if (!step_ && stepping_) stepOn(false);
        static constexpr Name kPoints[5] = {WHvX64RegisterDr0, WHvX64RegisterDr1, WHvX64RegisterDr2, WHvX64RegisterDr3, WHvX64RegisterDr7};
        Value v[5] = {};
        uint64_t seven = 0x600;                        // exact, and a bit that is always one
        points_ = on ? points : std::vector<HardwarePoint>();
        for (size_t i = 0; i < points_.size() && i < 4; i++) {
            auto &p = points_[i];
            uint64_t kind = p.kind == HardwarePoint::Run ? 0 : p.kind == HardwarePoint::Write ? 1 : 3, len = p.size == 8 ? 2 : static_cast<uint64_t>(p.size - 1);
            v[i].Reg64 = p.address;
            seven |= 2ull << (i * 2) | (kind | len << 2) << (16 + i * 4);
        }
        v[4].Reg64 = points_.empty() ? 0x400 : seven;
        return set(kPoints, v, 5);
    }

    DebugStop stop() override { return stop_; }

    void giveBreakpoint() override
    {
        Value v{};
        v.PendingInterruption.InterruptionPending = 1;
        v.PendingInterruption.InterruptionType = 6;    // a software exception, which goes on behind its one byte
        v.PendingInterruption.InstructionLength = 1;
        v.PendingInterruption.InterruptionVector = 3;
        Name n = WHvRegisterPendingInterruption;
        set(&n, &v, 1);
    }

    std::string describe() override
    {
        Registers r;
        if (!registers(r, false)) return error_;
        char b[640];
        auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
        snprintf(b, sizeof b,
                 "%s\nrip=%016llx rsp=%016llx rflags=%x\nrax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n"
                 "rsi=%016llx rdi=%016llx rbp=%016llx cr0=%llx cr2=%llx cr3=%llx cr4=%llx efer=%llx",
                 error_.c_str(), u(r.rip), u(r.r[7]), r.flags, u(r.r[0]), u(r.r[1]), u(r.r[2]), u(r.r[3]), u(r.r[4]), u(r.r[5]), u(r.r[6]),
                 u(r.cr0), u(r.cr2), u(r.cr3), u(r.cr4), u(r.efer));
        return b;
    }

private:
    static Value number(uint64_t n) { Value v{}; v.Reg64 = n; return v; }
    bool get(const Name *n, Value *v, size_t count) const { return SUCCEEDED(whp.GetVirtualProcessorRegisters(all_.p, index_, n, static_cast<UINT32>(count), v)); }
    bool set(const Name *n, const Value *v, size_t count) const { return SUCCEEDED(whp.SetVirtualProcessorRegisters(all_.p, index_, n, static_cast<UINT32>(count), v)); }
    bool translate(uint64_t address, WHV_TRANSLATE_GVA_FLAGS how, uint64_t &p, bool *there = nullptr) const
    {
        WHV_TRANSLATE_GVA_RESULT r{};
        WHV_GUEST_PHYSICAL_ADDRESS g = 0;
        if (FAILED(whp.TranslateGva(all_.p, index_, address & ~0xFFFull, how, &r, &g))) return false;
        if (there) *there = r.ResultCode != WHvTranslateGvaResultPageNotPresent;
        p = (g & ~0xFFFull) | (address & 0xFFF);
        return r.ResultCode == WHvTranslateGvaResultSuccess || r.ResultCode == WHvTranslateGvaResultGpaUnmapped || r.ResultCode == WHvTranslateGvaResultGpaNoReadAccess || r.ResultCode == WHvTranslateGvaResultGpaNoWriteAccess;
    }
    int bits() const { return x_.VpContext.ExecutionState.EferLma && x_.VpContext.Cs.Long ? 64 : x_.VpContext.Cs.Default ? 32 : 16; }

    // What the old controllers have for this processor. It can only be handed over when the processor takes interrupts, and
    // Windows says when that is.
    void old()
    {
        if (!all_.chip->waiting()) return;
        Name n[2] = {WHvRegisterPendingEvent, WHvRegisterInternalActivityState};
        Value v[2] = {};
        if (ready_) {
            ready_ = false;
            int vector = all_.chip->take();
            if (vector < 0) return;
            v[0].ExtIntEvent.EventPending = 1;
            v[0].ExtIntEvent.EventType = WHvX64PendingEventExtInt;
            v[0].ExtIntEvent.Vector = static_cast<UINT64>(vector);
            set(n, v, 1);
            if (Value act{}; get(n + 1, &act, 1) && act.InternalActivity.HaltSuspend) { act.InternalActivity.HaltSuspend = 0; set(n + 1, &act, 1); }    // it slept until now
            if (!all_.chip->waiting()) return;
        }
        if (window_) return;
        n[0] = WHvX64RegisterDeliverabilityNotifications;
        v[0] = {};
        v[0].DeliverabilityNotifications.InterruptNotification = 1;
        window_ = set(n, v, 1);
    }

    // ── what the guest needs the host for ──

    void device(uint64_t gpa, int size, bool write, void *data) override
    {
        if (!all_.chip->mmio(gpa, size, write, data)) h_->mmio(gpa, size, write, data);
    }

    bool linear(uint64_t address, int size, bool write, void *data) override
    {
        for (int done = 0; done < size;) {             // it may lie across two pages
            int n = std::min<int>(size - done, static_cast<int>(0x1000 - ((address + static_cast<unsigned>(done)) & 0xFFF)));
            uint64_t p;
            bool there = false;
            uint64_t a = address + static_cast<unsigned>(done);
            if (!translate(a, write ? WHvTranslateGvaFlagValidateWrite : WHvTranslateGvaFlagValidateRead, p, &there)) {
                fault_ = a;
                faultCode_ = (there ? 1u : 0u) | (write ? 2u : 0u) | (x_.VpContext.ExecutionState.Cpl == 3 ? 4u : 0u);
                return false;
            }
            auto *d = static_cast<uint8_t *>(data) + done;
            if (auto *r = all_.at(p, static_cast<uint64_t>(n))) { if (write) memcpy(r, d, static_cast<size_t>(n)); else memcpy(d, r, static_cast<size_t>(n)); }
            else device(p, n, write, d);
            done += n;
        }
        return true;
    }

    void xmm(int i, bool write, void *sixteen) override
    {
        Name n = static_cast<Name>(WHvX64RegisterXmm0 + i);
        Value v{};
        if (write) { memcpy(&v, sixteen, 16); set(&n, &v, 1); }
        else if (get(&n, &v, 1)) memcpy(sixteen, &v, 16);
    }

    void giveFault()
    {
        Name n[2] = {WHvRegisterPendingEvent, WHvX64RegisterCr2};
        Value v[2] = {};
        auto &e = v[0].ExceptionEvent;
        e.EventPending = 1;
        e.EventType = WHvX64PendingEventException;
        e.DeliverErrorCode = 1;
        e.Vector = 14;
        e.ErrorCode = faultCode_;
        e.ExceptionParameter = fault_;
        v[1].Reg64 = fault_;
        set(n, v, 2);
    }

    RunResult memory()
    {
        auto &m = x_.MemoryAccess;
        char b[200];
        if (m.AccessInfo.AccessType == WHvMemoryAccessExecute) {
            snprintf(b, sizeof b, "the guest jumped to %llx, where there is no memory", static_cast<unsigned long long>(m.Gpa));
            error_ = b;
            return RunResult::Error;
        }
        Value v[18];
        if (!get(kGeneral, v, 18)) { error_ = "the processor's registers could not be read"; return RunResult::Error; }
        DecodeCpu c;
        for (int i = 0; i < 16; i++) c.r[i] = v[i].Reg64;
        c.rip = v[16].Reg64;
        c.flags = v[17].Reg64;
        c.bits = bits();
        const DecodeCpu was = c;
        uint8_t code[16];
        size_t n = std::min<size_t>(m.InstructionByteCount, 16);
        memcpy(code, m.InstructionBytes, n);
        Decoded d = n ? decode(code, n, c, m.Gpa, *this) : Decoded::Short;
        if (d == Decoded::Short) {                     // Windows does not always hand over all of it
            uint64_t base = c.bits == 64 ? 0 : x_.VpContext.Cs.Base;
            for (n = 0; n < 15; n++) {
                uint64_t p;
                uint8_t *r = translate(base + c.rip + n, kPeek, p) ? all_.at(p, 1) : nullptr;
                if (!r) break;
                code[n] = *r;
            }
            d = decode(code, n, c, m.Gpa, *this);
        }
        if (d != Decoded::Done && d != Decoded::Fault) {
            int at = snprintf(b, sizeof b, "an instruction for a device at %llx that QuinVM does not know:", static_cast<unsigned long long>(m.Gpa));
            for (size_t i = 0; i < n; i++) at += snprintf(b + at, sizeof b - static_cast<size_t>(at), " %02x", code[i]);
            error_ = b;
            return RunResult::Error;
        }
        Name names[18];
        size_t k = 0;
        for (int i = 0; i < 18; i++) {                 // only what is new
            uint64_t now = i < 16 ? c.r[i] : i == 16 ? c.rip : c.flags;
            if (now == (i < 16 ? was.r[i] : i == 16 ? was.rip : was.flags)) continue;
            names[k] = kGeneral[i];
            v[k++] = number(now);
        }
        if (k) set(names, v, k);
        endShadow();
        if (d == Decoded::Fault) giveFault();
        return RunResult::Again;
    }

    // An instruction right behind `sti` keeps interrupts away; once we have done it for the processor that is over.
    void endShadow()
    {
        if (!x_.VpContext.ExecutionState.InterruptShadow) return;
        Name n = WHvRegisterInterruptState;
        Value v{};
        if (get(&n, &v, 1)) { v.InterruptState.InterruptShadow = 0; set(&n, &v, 1); }
    }

    // Behind the instruction, with new values for some registers.
    void done(std::initializer_list<std::pair<Name, uint64_t>> l = {})
    {
        Name n[8];
        Value v[8];
        size_t k = 0;
        for (auto &[name, value] : l) { n[k] = name; v[k++] = number(value); }
        uint64_t rip = x_.VpContext.Rip + x_.VpContext.InstructionLength;
        n[k] = WHvX64RegisterRip;
        v[k++] = number(bits() == 64 ? rip : rip & 0xFFFFFFFF);
        set(n, v, k);
        endShadow();
    }

    void out(uint16_t p, int size, bool write, void *data) { if (!all_.chip->pio(p, size, write, data)) h_->pio(p, size, write, data); }

    RunResult port()
    {
        auto &p = x_.IoPortAccess;
        int size = static_cast<int>(p.AccessInfo.AccessSize);
        bool write = p.AccessInfo.IsWrite;
        if (!p.AccessInfo.StringOp) {
            uint32_t v = write ? static_cast<uint32_t>(p.Rax) : 0;
            out(p.PortNumber, size, write, &v);
            if (write) done();
            else done({{WHvX64RegisterRax, size == 4 ? v : (p.Rax & ~((1ull << (size * 8)) - 1)) | (v & ((1ull << (size * 8)) - 1))}});
            return RunResult::Again;
        }
        const uint64_t mask = bits() == 64 ? ~0ull : bits() == 32 ? 0xFFFFFFFF : 0xFFFF;
        uint64_t left = p.AccessInfo.RepPrefix ? p.Rcx & mask : 1, at = (write ? p.Rsi : p.Rdi) & mask, base = bits() == 64 ? 0 : write ? p.Ds.Base : p.Es.Base;
        uint64_t step = static_cast<uint64_t>(x_.VpContext.Rflags & 1 << 10 ? -size : size);
        bool ok = true;
        for (int i = 0; left && i < 4096; i++, left--, at = (at + step) & mask) {
            uint32_t v = 0;
            if (write && !(ok = linear(base + at, size, false, &v))) break;
            if (!write) { uint64_t q; if (!(ok = translate(base + at, WHvTranslateGvaFlagValidateWrite, q))) { linear(base + at, size, true, &v); break; } }    // before the device gives a byte away
            out(p.PortNumber, size, write, &v);
            if (!write && !(ok = linear(base + at, size, true, &v))) break;
        }
        if (left) x_.VpContext.InstructionLength = 0;  // it is not over yet
        if (p.AccessInfo.RepPrefix) done({{write ? WHvX64RegisterRsi : WHvX64RegisterRdi, at}, {WHvX64RegisterRcx, left}});
        else done({{write ? WHvX64RegisterRsi : WHvX64RegisterRdi, at}});
        if (!ok) giveFault();
        return RunResult::Again;
    }

    // The guest sees this PC's processor, with its own CPU numbers.
    RunResult cpuid()
    {
        auto &c = x_.CpuidAccess;
        auto a = static_cast<uint32_t>(c.DefaultResultRax), b = static_cast<uint32_t>(c.DefaultResultRbx), cx = static_cast<uint32_t>(c.DefaultResultRcx), d = static_cast<uint32_t>(c.DefaultResultRdx);
        auto leaf = static_cast<uint32_t>(c.Rax), sub = static_cast<uint32_t>(c.Rcx);
        uint32_t shift = 0;
        while ((1u << shift) < count_) shift++;
        switch (leaf) {
        case 1: {
            Name n = WHvX64RegisterCr4;
            Value v{};
            get(&n, &v, 1);
            b = (b & 0xFFFF) | count_ << 16 | index_ << 24;
            cx = (cx & ~(1u << 21 | 1u << 27)) | 1u << 31 | (v.Reg64 >> 18 & 1) << 27;     // no x2APIC, "there is a hypervisor", and whether xsave is on
            if (count_ > 1) d |= 1u << 28;
            break;
        }
        case 0xB:
        case 0x1F:                                     // one thread per core, all cores in one package
            d = index_;
            cx = sub & 0xFF;
            if (sub == 0) { a = 0; b = 1; cx |= 1u << 8; }
            else if (sub == 1) { a = shift; b = count_; cx |= 2u << 8; }
            else a = b = 0;
            break;
        case 0x80000008: cx = shift << 12 | (count_ - 1); break;
        case 0x8000001E: a = b = index_; cx = 0; break;
        }
        done({{WHvX64RegisterRax, a}, {WHvX64RegisterRbx, b}, {WHvX64RegisterRcx, cx}, {WHvX64RegisterRdx, d}});
        return RunResult::Again;
    }

    // One that Windows does not know: it reads as zero, and what is written goes nowhere.
    RunResult msr()
    {
        if (x_.MsrAccess.AccessInfo.IsWrite) done(); else done({{WHvX64RegisterRax, 0}, {WHvX64RegisterRdx, 0}});
        return RunResult::Again;
    }

    // Quin starts another processor, and Windows left that to us: `startThem` only.
    void start(uint64_t icr)
    {
        auto vector = static_cast<uint32_t>(icr & 0xFF), mode = static_cast<uint32_t>(icr >> 8 & 7), whom = static_cast<uint32_t>(icr >> 18 & 3), target = static_cast<uint32_t>(icr >> 56);
        if (mode != 6) return;                         // an INIT: it waits already
        for (auto *c : all_.cpus) if (c && c != this && (whom ? whom >= 2 : c->index_ == target)) c->startAt(vector);
    }
    void startAt(uint32_t vector)
    {
        std::lock_guard g(m_);
        if (!waits_) return;
        Name n[2] = {WHvX64RegisterCs, WHvX64RegisterRip};
        Value v[2] = {};
        v[0].Segment.Base = vector << 12;
        v[0].Segment.Limit = 0xFFFF;
        v[0].Segment.Selector = static_cast<UINT16>(vector << 8);
        v[0].Segment.SegmentType = 11; v[0].Segment.NonSystemSegment = 1; v[0].Segment.Present = 1;
        set(n, v, 2);
        waits_ = false;
        cv_.notify_all();
    }

    // ── for a debugger ──

    void stepOn(bool on)
    {
        Name n[2] = {WHvX64RegisterRflags, WHvRegisterInterruptState};
        Value v[2] = {};
        if (!get(n, v, 2)) return;
        v[0].Reg64 = on ? v[0].Reg64 | kTrap : v[0].Reg64 & ~kTrap;
        if (on) v[1].InterruptState.InterruptShadow = 1;           // the instruction, not an interrupt that happens to be waiting
        set(n, v, on ? 2 : 1);
        stepping_ = on;
    }

    RunResult exception()
    {
        auto &e = x_.VpException;
        uint64_t rip = x_.VpContext.Rip;
        if (e.ExceptionType == 3) { if (stepping_) stepOn(false); stop_ = {DebugStop::Software, rip, -1}; return RunResult::Debug; }
        Name n = WHvX64RegisterDr6;
        Value v{};
        get(&n, &v, 1);
        uint64_t why = v.Reg64 | e.ExceptionParameter;
        if (stepping_) stepOn(false);
        stop_ = {DebugStop::Step, rip, -1};
        for (int i = 0; i < static_cast<int>(points_.size()) && i < 4; i++)
            if (why >> i & 1 || (points_[static_cast<size_t>(i)].kind == HardwarePoint::Run && points_[static_cast<size_t>(i)].address == rip)) { stop_ = {DebugStop::Hardware, rip, i}; break; }
        v.Reg64 = 0xFFFF0FF0;
        set(&n, &v, 1);
        return RunResult::Debug;
    }

    Partition &all_;
    const uint32_t index_, count_;
    WHV_RUN_VP_EXIT_CONTEXT x_{};
    ExitHandler *h_ = nullptr;
    bool window_ = false, ready_ = false;              // asked to be told when the processor takes interrupts, and it does now
    uint64_t fault_ = 0;
    uint32_t faultCode_ = 0;

    std::mutex m_;
    std::condition_variable cv_;
    std::atomic<bool> waits_{false}, kicked_{false}, running_{false};
    std::atomic<uint32_t> epoch_{0};

    bool step_ = false, stepping_ = false, debugged_ = false;
    std::vector<HardwarePoint> points_;
    DebugStop stop_;
    std::string error_;
};

class WhpHypervisor final : public Hypervisor {
public:
    ~WhpHypervisor() override
    {
        all_.chip.reset();
        if (all_.p) whp.DeletePartition(all_.p);
    }

    bool open(std::string &err)
    {
        const char *kOff = "Windows' virtual machine support is off. Open \"Turn Windows features on or off\", tick \"Windows Hypervisor Platform\", and restart the PC.";
        const char *kOffAtStart = "Windows is set to start without its hypervisor. Open Terminal as administrator, run \"bcdedit /set hypervisorlaunchtype auto\", and restart the PC.";
        static const bool there = whp.load();
        if (!there) { err = whp.missing == "WinHvPlatform.dll" ? kOff : "This Windows is too old for QuinVM's own engine (" + whp.missing + " is missing). It needs Windows 10 version 2004 or newer."; return false; }
        WHV_CAPABILITY c{};
        UINT32 n = 0;
        if (FAILED(whp.GetCapability(WHvCapabilityCodeHypervisorPresent, &c, sizeof c, &n)) || !c.HypervisorPresent) {
            err = IsProcessorFeaturePresent(PF_VIRT_FIRMWARE_ENABLED) ? offAtStart() ? kOffAtStart : kOff : "This PC's virtualization is off. Turn on virtualization (SVM or VT-x) in the BIOS settings, then tick \"Windows Hypervisor Platform\" in \"Turn Windows features on or off\".";
            return false;
        }
        const char *how = getenv("QUINVM_WHP");
        all_.startThem = how ? !strcmp(how, "sipi") : !access(startsByHand().c_str(), F_OK);
        if (HRESULT r = whp.CreatePartition(&all_.p); FAILED(r)) { err = failed("WHvCreatePartition", r); return false; }
        all_.chip = std::make_unique<IrqChip>([this](const IrqChip::Message &m) { request(m.mode, m.logical, m.level, m.target, m.vector); }, [this] { if (auto *v = first_.load()) v->kick(); });
        return true;
    }

    bool addRam(uint64_t gpa, void *host, uint64_t size) override
    {
        Ram r{gpa, size, static_cast<uint8_t *>(host)};
        all_.ram.push_back(r);
        return !ready_ || map(r);                      // the number of processors has to be known before Windows takes memory
    }

    std::unique_ptr<Vcpu> createVcpu(int index, int count, std::string &err) override
    {
        if (!ready_ && !setUp(count, err)) return nullptr;
        if (HRESULT r = whp.CreateVirtualProcessor(all_.p, static_cast<UINT32>(index), 0); FAILED(r)) { err = failed("WHvCreateVirtualProcessor", r); return nullptr; }
        auto cpu = std::make_unique<WhpVcpu>(all_, index, count);
        if (index && !cpu->waitForStart()) { err = "Windows does not let a processor wait for its start"; return nullptr; }
        all_.cpus[static_cast<size_t>(index)] = cpu.get();
        if (index == 0) first_ = cpu.get();
        return cpu;
    }

    void irq(int gsi, bool level) override { all_.chip->irq(gsi, level); }

    void msi(uint64_t addr, uint32_t data) override
    {
        request(data >> 8 & 7, addr >> 2 & 1, data >> 15 & 1, static_cast<uint32_t>(addr >> 12 & 0xFF), data & 0xFF);
    }

    void state(Archive &a) override
    {
        a.mark("whp controllers");
        if (!all_.timeStands.exchange(true)) whp.SuspendPartitionTime(all_.p);     // so that all processors keep the same time; run() lets it go on
        all_.chip->state(a);
    }

    std::string processor() override
    {
        unsigned r[12] = {}, a, b, c, d;
        for (unsigned i = 0; i < 3; i++) __get_cpuid(0x80000002 + i, &r[i * 4], &r[i * 4 + 1], &r[i * 4 + 2], &r[i * 4 + 3]);
        std::string s(reinterpret_cast<char *>(r), sizeof r);
        s = s.c_str();
        while (!s.empty() && s.back() == ' ') s.pop_back();
        char f[96] = {};
        if (__get_cpuid(1, &a, &b, &c, &d)) snprintf(f, sizeof f, " %x %x", a, c & ~(1u << 27));
        return s + f + " Windows";
    }

private:
    void request(uint32_t mode, bool logical, bool level, uint32_t target, uint32_t vector)
    {
        if (!ready_ || (mode <= 1 && vector < 16)) return;         // no APIC takes those
        WHV_INTERRUPT_CONTROL c{};
        c.Type = mode;
        c.DestinationMode = logical;
        c.TriggerMode = level;
        c.Destination = target;
        c.Vector = vector;
        whp.RequestInterrupt(all_.p, &c, sizeof c);
    }

    bool map(const Ram &r) { return SUCCEEDED(whp.MapGpaRange(all_.p, r.host, r.start, r.size, WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite | WHvMapGpaRangeFlagExecute)); }

    bool setUp(int count, std::string &err)
    {
        auto put = [&](WHV_PARTITION_PROPERTY_CODE code, const void *v, size_t n, const char *what) {
            HRESULT r = whp.SetPartitionProperty(all_.p, code, v, static_cast<UINT32>(n));
            if (FAILED(r)) err = failed(what, r);
            return SUCCEEDED(r);
        };
        WHV_PARTITION_PROPERTY p{};
        p.ProcessorCount = static_cast<UINT32>(count);
        if (!put(WHvPartitionPropertyCodeProcessorCount, &p, sizeof p.ProcessorCount, "the number of processors")) return false;
        p = {};
        p.LocalApicEmulationMode = WHvX64LocalApicEmulationModeXApic;
        if (!put(WHvPartitionPropertyCodeLocalApicEmulationMode, &p, sizeof p.LocalApicEmulationMode, "the interrupt controllers")) return false;
        p = {};
        p.ExtendedVmExits.X64CpuidExit = 1;
        p.ExtendedVmExits.X64MsrExit = 1;
        p.ExtendedVmExits.ExceptionExit = 1;
        p.ExtendedVmExits.X64ApicInitSipiExitTrap = all_.startThem;
        if (!put(WHvPartitionPropertyCodeExtendedVmExits, &p, sizeof p.ExtendedVmExits, "what Windows leaves to us")) return false;
        p = {};
        p.X64MsrExitBitmap.UnhandledMsrs = 1;
        std::string ignore = err;
        put(WHvPartitionPropertyCodeX64MsrExitBitmap, &p, sizeof p.X64MsrExitBitmap, "");              // an older Windows does it anyway
        p = {};
        put(WHvPartitionPropertyCodeExceptionExitBitmap, &p, sizeof p.ExceptionExitBitmap, "");        // none, until a debugger comes
        err = ignore;
        static constexpr UINT32 kLeaves[] = {1, 0xB, 0x1F, 0x80000008, 0x8000001E};
        if (!put(WHvPartitionPropertyCodeCpuidExitList, kLeaves, sizeof kLeaves, "the processor's description")) return false;
        if (HRESULT r = whp.SetupPartition(all_.p); FAILED(r)) { err = failed("WHvSetupPartition", r); return false; }
        for (auto &r : all_.ram) if (!map(r)) { err = "Windows did not take the memory for the machine"; return false; }
        all_.cpus.assign(static_cast<size_t>(count), nullptr);
        ready_ = true;
        return true;
    }

    Partition all_;
    std::atomic<Vcpu *> first_{nullptr};
    std::atomic<bool> ready_{false};
};

} // namespace

std::unique_ptr<Hypervisor> Hypervisor::create(std::string &err)
{
    auto k = std::make_unique<WhpHypervisor>();
    if (!k->open(err)) return nullptr;
    return k;
}

} // namespace qv
