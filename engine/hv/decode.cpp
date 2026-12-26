#include "decode.h"
#include <algorithm>
#include <cstring>

namespace qv {
namespace {

constexpr uint64_t kCarry = 1, kParity = 4, kHalf = 16, kZero = 64, kSign = 128, kDown = 1 << 10, kOverflow = 1 << 11;
constexpr uint64_t kResult = kCarry | kParity | kHalf | kZero | kSign | kOverflow;

uint64_t mask(int size) { return size == 8 ? ~0ull : (1ull << (size * 8)) - 1; }
int64_t extend(uint64_t v, int size) { int s = 64 - size * 8; return static_cast<int64_t>(v << s) >> s; }

void flagsOf(uint64_t v, int size, uint64_t &f)
{
    v &= mask(size);
    f &= ~(kZero | kSign | kParity);
    if (!v) f |= kZero;
    if (v >> (size * 8 - 1)) f |= kSign;
    if (!__builtin_parityll(v & 0xFF)) f |= kParity;
}

// add or adc sbb and sub xor cmp, by the number they have in instructions
uint64_t arithmetic(int op, uint64_t a, uint64_t b, int size, uint64_t &f)
{
    const uint64_t m = mask(size), top = 1ull << (size * 8 - 1);
    a &= m;
    b &= m;
    uint64_t in = (op == 2 || op == 3) && f & kCarry ? 1 : 0, r;
    f &= ~kResult;
    switch (op) {
    case 0: case 2: {
        r = (a + b + in) & m;
        if (in ? r <= a : r < a) f |= kCarry;
        if (~(a ^ b) & (a ^ r) & top) f |= kOverflow;
        if ((a ^ b ^ r) & 16) f |= kHalf;
        break;
    }
    case 1: r = a | b; break;
    case 4: r = a & b; break;
    case 6: r = a ^ b; break;
    default:
        r = (a - b - in) & m;
        if (in ? a <= b : a < b) f |= kCarry;
        if ((a ^ b) & (a ^ r) & top) f |= kOverflow;
        if ((a ^ b ^ r) & 16) f |= kHalf;
    }
    flagsOf(r, size, f);
    return r;
}

class Decoder {
public:
    Decoder(const uint8_t *code, size_t n, DecodeCpu &cpu, uint64_t physical, DecodeBus &bus) : p_(code), n_(n), out_(cpu), c_(cpu), at_(physical), bus_(bus) {}

    Decoded run()
    {
        Decoded d = one();
        if (short_) return Decoded::Short;
        if (d != Decoded::Done && d != Decoded::Fault) return d;
        if (d == Decoded::Done && !again_) c_.rip = c_.bits == 64 ? c_.rip + i_ : (c_.rip + i_) & 0xFFFFFFFF;
        out_ = c_;
        return d;
    }

private:
    uint8_t byte() { if (i_ >= n_) { short_ = true; return 0; } return p_[i_++]; }
    uint64_t number(int size) { uint64_t v = 0; for (int i = 0; i < size; i++) v |= static_cast<uint64_t>(byte()) << (i * 8); return v; }

    // The address itself is known already: only how long it is written matters.
    bool modrm()
    {
        uint8_t m = byte();
        int mod = m >> 6, rm = m & 7;
        reg_ = (m >> 3 & 7) | (rex_ & 4) << 1;
        op_ = m >> 3 & 7;
        if (mod == 3) return false;
        if (address_ == 2) { number(mod == 1 ? 1 : mod == 2 || rm == 6 ? 2 : 0); return true; }
        if (rm == 4 && (byte() & 7) == 5 && !mod) number(4);
        if (rm == 5 && !mod) number(4);
        number(mod == 1 ? 1 : mod == 2 ? 4 : 0);
        return true;
    }

    uint64_t get(int r, int size) const
    {
        if (size == 1 && !rex_ && r >= 4 && r < 8) return c_.r[r - 4] >> 8 & 0xFF;     // ah ch dh bh
        return c_.r[r] & mask(size);
    }
    void put(int r, int size, uint64_t v)
    {
        if (size == 1 && !rex_ && r >= 4 && r < 8) { c_.r[r - 4] = (c_.r[r - 4] & ~0xFF00ull) | (v & 0xFF) << 8; return; }
        if (size >= 4) c_.r[r] = v & mask(size);       // four bytes clear the other four
        else c_.r[r] = (c_.r[r] & ~mask(size)) | (v & mask(size));
    }
    uint64_t load(int size) { uint64_t v = 0; if (!short_) bus_.device(at_, size, false, &v); return v & mask(size); }
    void store(int size, uint64_t v) { if (!short_) bus_.device(at_, size, true, &v); }

    Decoded one()
    {
        bool small = false, otherAddress = false;
        uint8_t o;
        for (;; ) {
            o = byte();
            if (short_) return Decoded::Short;
            if (o == 0x66) small = true;
            else if (o == 0x67) otherAddress = true;
            else if (o == 0xF2 || o == 0xF3) repeat_ = o;
            else if (o != 0xF0 && o != 0x2E && o != 0x36 && o != 0x3E && o != 0x26 && o != 0x64 && o != 0x65) break;
        }
        if (c_.bits == 64 && (o & 0xF0) == 0x40) { rex_ = o; o = byte(); }
        small_ = small;
        address_ = c_.bits == 64 ? (otherAddress ? 4 : 8) : (c_.bits == 16) != otherAddress ? 2 : 4;
        int word = rex_ & 8 ? 8 : (c_.bits == 16) != small ? 2 : 4;
        int size = o & 1 ? word : 1;
        if (o == 0x0F) return two(word);

        if (o < 0x40 && (o & 7) < 4) {                 // arithmetic between a register and memory
            if (!modrm()) return Decoded::Unknown;
            int op = o >> 3;
            uint64_t m = load(size), r = get(reg_, size);
            if (short_) return Decoded::Short;
            uint64_t v = o & 2 ? arithmetic(op, r, m, size, c_.flags) : arithmetic(op, m, r, size, c_.flags);
            if (op == 7) return Decoded::Done;
            if (o & 2) put(reg_, size, v); else store(size, v);
            return Decoded::Done;
        }
        switch (o) {
        case 0x63:
            if (c_.bits != 64 || !modrm()) return Decoded::Unknown;
            { uint64_t v = load(4); put(reg_, word, static_cast<uint64_t>(extend(v, 4))); }
            return Decoded::Done;
        case 0x80: case 0x81: case 0x83: {
            if (!modrm()) return Decoded::Unknown;
            uint64_t b = o == 0x81 ? static_cast<uint64_t>(extend(number(std::min(size, 4)), std::min(size, 4))) : static_cast<uint64_t>(extend(byte(), 1));
            uint64_t a = load(size);
            if (short_) return Decoded::Short;
            uint64_t v = arithmetic(op_, a, b, size, c_.flags);
            if (op_ != 7) store(size, v);
            return Decoded::Done;
        }
        case 0x84: case 0x85: {
            if (!modrm()) return Decoded::Unknown;
            uint64_t a = load(size);
            if (!short_) arithmetic(4, a, get(reg_, size), size, c_.flags);
            return Decoded::Done;
        }
        case 0x86: case 0x87: {
            if (!modrm()) return Decoded::Unknown;
            uint64_t a = load(size);
            store(size, get(reg_, size));
            put(reg_, size, a);
            return Decoded::Done;
        }
        case 0x88: case 0x89: if (!modrm()) return Decoded::Unknown; store(size, get(reg_, size)); return Decoded::Done;
        case 0x8A: case 0x8B: if (!modrm()) return Decoded::Unknown; put(reg_, size, load(size)); return Decoded::Done;
        case 0xA0: case 0xA1: number(address_); put(0, size, load(size)); return Decoded::Done;
        case 0xA2: case 0xA3: number(address_); store(size, get(0, size)); return Decoded::Done;
        case 0xC6: case 0xC7: {
            if (!modrm() || op_) return Decoded::Unknown;
            uint64_t v = static_cast<uint64_t>(extend(number(std::min(size, 4)), std::min(size, 4)));
            store(size, v);
            return Decoded::Done;
        }
        case 0xF6: case 0xF7: {
            if (!modrm() || op_ > 3) return Decoded::Unknown;
            uint64_t b = op_ < 2 ? static_cast<uint64_t>(extend(number(std::min(size, 4)), std::min(size, 4))) : 0, a = load(size);
            if (short_) return Decoded::Short;
            if (op_ < 2) arithmetic(4, a, b, size, c_.flags);
            else if (op_ == 2) store(size, ~a);
            else store(size, arithmetic(5, 0, a, size, c_.flags));
            return Decoded::Done;
        }
        case 0xFE: case 0xFF: {
            if (!modrm() || op_ > 1) return Decoded::Unknown;
            uint64_t a = load(size), carry = c_.flags & kCarry;
            if (short_) return Decoded::Short;
            uint64_t v = arithmetic(op_ ? 5 : 0, a, 1, size, c_.flags);
            c_.flags = (c_.flags & ~kCarry) | carry;   // these two leave it alone
            store(size, v);
            return Decoded::Done;
        }
        case 0xA4: case 0xA5: case 0xAA: case 0xAB: case 0xAC: case 0xAD: return string(o & 0xFE, size);
        }
        return Decoded::Unknown;
    }

    Decoded string(int kind, int size)
    {
        const uint64_t m = mask(address_), step = static_cast<uint64_t>(c_.flags & kDown ? -size : size);
        auto move = [&](int r) { if (address_ >= 4) c_.r[r] = (c_.r[r] + step) & m; else put(r, 2, c_.r[r] + step); };
        uint64_t left = repeat_ ? c_.r[1] & m : 1;
        // Not for ever: the processor may have an interrupt to take in between.
        for (int i = 0; left && i < 4096 / size; i++, left--) {
            uint64_t v = c_.r[0];
            if (kind != 0xAA && !bus_.linear(c_.r[6] & m, size, false, &v)) return Decoded::Fault;
            if (kind != 0xAC && !bus_.linear(c_.r[7] & m, size, true, &v)) return Decoded::Fault;
            if (kind == 0xAC) { if (size < 4) put(0, 8, (c_.r[0] & ~mask(size)) | (v & mask(size))); else put(0, size, v); }
            if (kind != 0xAA) move(6);
            if (kind != 0xAC) move(7);
            if (repeat_) { if (address_ >= 4) c_.r[1] = (c_.r[1] - 1) & m; else c_.r[1] = (c_.r[1] & ~m) | ((c_.r[1] - 1) & m); }
        }
        again_ = left;
        return Decoded::Done;
    }

    Decoded two(int word)
    {
        uint8_t o = byte();
        int size = o & 1 ? word : 1;
        switch (o) {
        case 0xB6: case 0xB7: case 0xBE: case 0xBF: {
            if (!modrm()) return Decoded::Unknown;
            int from = o & 1 ? 2 : 1;
            uint64_t v = load(from);
            put(reg_, word, o & 8 ? static_cast<uint64_t>(extend(v, from)) : v);
            return Decoded::Done;
        }
        case 0xC3: if (!modrm()) return Decoded::Unknown; store(word, get(reg_, word)); return Decoded::Done;          // movnti
        case 0xB0: case 0xB1: {
            if (!modrm()) return Decoded::Unknown;
            uint64_t a = load(size), was = c_.r[0];
            if (short_) return Decoded::Short;
            arithmetic(7, was, a, size, c_.flags);
            if (c_.flags & kZero) store(size, get(reg_, size)); else put(0, size, a);
            return Decoded::Done;
        }
        case 0xC0: case 0xC1: {
            if (!modrm()) return Decoded::Unknown;
            uint64_t a = load(size), b = get(reg_, size);
            if (short_) return Decoded::Short;
            store(size, arithmetic(0, a, b, size, c_.flags));
            put(reg_, size, a);
            return Decoded::Done;
        }
        case 0xBA: {
            if (!modrm() || op_ < 4) return Decoded::Unknown;
            int bit = byte() & (word * 8 - 1);
            uint64_t a = load(word), b = 1ull << bit;
            if (short_) return Decoded::Short;
            c_.flags = (c_.flags & ~kCarry) | (a & b ? kCarry : 0);
            if (op_ > 4) store(word, op_ == 5 ? a | b : op_ == 6 ? a & ~b : a ^ b);
            return Decoded::Done;
        }
        // Whole SSE registers, then the parts of one.
        case 0x10: case 0x11: return sse(o & 1, repeat_ == 0xF3 ? 4 : repeat_ ? 8 : 16);
        case 0x28: return sse(false, 16);
        case 0x29: case 0x2B: return sse(true, 16);
        case 0x6F: return small_ || repeat_ == 0xF3 ? sse(false, 16) : Decoded::Unknown;
        case 0x7F: return small_ || repeat_ == 0xF3 ? sse(true, 16) : Decoded::Unknown;
        case 0xE7: return small_ ? sse(true, 16) : Decoded::Unknown;
        case 0xF0: return repeat_ == 0xF2 ? sse(false, 16) : Decoded::Unknown;
        case 0x6E: return small_ ? sse(false, rex_ & 8 ? 8 : 4) : Decoded::Unknown;
        case 0x7E: return repeat_ == 0xF3 ? sse(false, 8) : small_ ? sse(true, rex_ & 8 ? 8 : 4) : Decoded::Unknown;
        case 0xD6: return small_ ? sse(true, 8) : Decoded::Unknown;
        }
        return short_ ? Decoded::Short : Decoded::Unknown;
    }

    Decoded sse(bool write, int size)
    {
        if (!modrm()) return Decoded::Unknown;
        if (short_) return Decoded::Short;
        uint8_t v[16] = {};
        if (write) bus_.xmm(reg_, false, v);
        for (int i = 0; i < size; i += 8) bus_.device(at_ + static_cast<unsigned>(i), std::min(size, 8), write, v + i);        // devices know up to eight bytes
        if (!write) bus_.xmm(reg_, true, v);
        return Decoded::Done;
    }

    const uint8_t *p_;
    size_t n_, i_ = 0;
    DecodeCpu &out_, c_;
    uint64_t at_;
    DecodeBus &bus_;
    bool short_ = false, small_ = false, again_ = false;
    uint8_t rex_ = 0, repeat_ = 0;
    int address_ = 8, reg_ = 0, op_ = 0;
};

} // namespace

Decoded decode(const uint8_t *code, size_t n, DecodeCpu &cpu, uint64_t physical, DecodeBus &bus) { return Decoder(code, n, cpu, physical, bus).run(); }

} // namespace qv
