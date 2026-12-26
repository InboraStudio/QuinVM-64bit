// decode.h -- does one instruction for the guest that reads or writes something which is not plain memory. KVM has this
// inside; Windows only says which address it was and hands over the instruction. It knows what kernels and compilers use
// for devices: mov in all its forms, arithmetic on memory, the string instructions and the SSE moves.
#pragma once
#include <cstddef>
#include <cstdint>

namespace qv {

struct DecodeCpu {
    uint64_t r[16] = {};                               // as instructions number them: rax rcx rdx rbx rsp rbp rsi rdi r8 ... r15
    uint64_t rip = 0, flags = 2;
    int bits = 64;                                     // 64, 32 or 16
};

struct DecodeBus {
    virtual ~DecodeBus() = default;
    virtual void device(uint64_t physical, int size, bool write, void *data) = 0;
    // Any address of the guest, for the string instructions, which have two. False: there is nothing, and it has to hear that.
    virtual bool linear(uint64_t address, int size, bool write, void *data) = 0;
    virtual void xmm(int number, bool write, void *sixteen) = 0;
};

enum class Decoded { Done, Short, Unknown, Fault };    // Short: more bytes of the instruction are needed. Fault: linear() said no

// physical: the address the access was reported for. The registers are changed only when it returns Done or Fault.
Decoded decode(const uint8_t *code, size_t n, DecodeCpu &cpu, uint64_t physical, DecodeBus &bus);

} // namespace qv
