// hv.h -- what the engine asks of a hypervisor. kvm.cpp is the one of Linux, whpx.cpp that of Windows.
#pragma once
#include "../state.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace qv {

// Accesses the guest makes to things that are not plain memory. Called on the virtual CPU's own thread.
struct ExitHandler {
    virtual ~ExitHandler() = default;
    virtual void pio(uint16_t port, int size, bool write, void *data) = 0;
    virtual void mmio(uint64_t addr, int size, bool write, void *data) = 0;
};

enum class RunResult { Again, Interrupted, Shutdown, Error, Debug };

// For a debugger. fpu: control, status, tag, and the five about the last instruction.
struct Registers {
    uint64_t r[16] = {};                               // rax rbx rcx rdx rsi rdi rbp rsp r8 ... r15
    uint64_t rip = 0;
    uint32_t flags = 0, seg[6] = {};                   // cs ss ds es fs gs
    uint8_t st[8][10] = {};
    uint32_t fpu[8] = {};
    uint8_t xmm[16][16] = {};
    uint32_t mxcsr = 0;
    uint64_t fsBase = 0, gsBase = 0, cr0 = 0, cr2 = 0, cr3 = 0, cr4 = 0, efer = 0;
};
struct HardwarePoint { uint64_t address; int size; enum Kind { Run, Write, Any } kind; bool operator==(const HardwarePoint &) const = default; };
struct DebugStop { enum Kind { Step, Software, Hardware } kind = Step; uint64_t pc = 0; int which = -1; };     // which: of the hardware points

class Vcpu {
public:
    virtual ~Vcpu() = default;
    // Start in 32-bit protected mode with flat segments, the state multiboot2 asks for.
    virtual bool enter32(uint32_t eip, uint32_t eax, uint32_t ebx) = 0;
    // Run until the guest needs the host once. Only ever called by the CPU's own thread.
    virtual RunResult run(ExitHandler &h) = 0;
    // Make run() return soon; may be called from any thread.
    virtual void kick() = 0;
    virtual void clearKick() = 0;
    virtual std::string describe() = 0;     // registers, for an error report
    virtual double seconds() = 0;           // how long the PC has worked for it; from any thread while its own one lives
    // Finishes what the guest was in the middle of asking the host for, without running it on. On the CPU's own thread;
    // afterwards its registers can be read.
    virtual RunResult settle(ExitHandler &h) = 0;
    virtual void state(Archive &a) = 0;     // while the CPU stands still

    // For a debugger, also while it stands still. Setting changes the general registers, rip and the flags only.
    virtual bool registers(Registers &r, bool set) = 0;
    virtual uint64_t physical(uint64_t address) = 0;       // where that address is in the guest's memory now; ~0: nowhere
    // on: a breakpoint instruction ends run() with Debug, and so do the points and, with step, one instruction.
    virtual bool debug(bool on, bool step, const std::vector<HardwarePoint> &points) = 0;
    virtual DebugStop stop() = 0;                          // why run() ended with Debug
    virtual void giveBreakpoint() = 0;                     // it was the guest's own: the guest gets it
};

class Hypervisor {
public:
    virtual ~Hypervisor() = default;
    virtual bool addRam(uint64_t gpa, void *host, uint64_t size) = 0;
    virtual std::unique_ptr<Vcpu> createVcpu(int index, int count, std::string &err) = 0;
    virtual void irq(int gsi, bool level) = 0;
    virtual void msi(uint64_t addr, uint32_t data) = 0;
    virtual void state(Archive &a) = 0;     // the interrupt controllers and the timer; before the CPUs' own
    virtual std::string processor() = 0;    // which kind this PC has: a saved machine only goes on with the same
    static std::unique_ptr<Hypervisor> create(std::string &err);
};

} // namespace qv
