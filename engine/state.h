// state.h -- a running machine in a file: its processors and devices, and its memory. Empty pages are left out and the rest
// is packed. Every piece carries a checksum, and a file that is cut off or damaged is refused before anything uses it.
#pragma once
#include "memory.h"
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <type_traits>
#include <vector>

namespace qv {

// The devices' part. One function per device both writes and reads: `a & x` puts x in when saving and takes it out when
// loading. Reading past the end, or a mark in the wrong place, sets `bad`, and from then on nothing is touched.
class Archive {
public:
    Archive() = default;                               // to save
    explicit Archive(std::string from) : b(std::move(from)), loading(true) {}
    std::string b;
    const bool loading = false;
    bool bad = false;

    void raw(void *p, size_t n)
    {
        if (!n) return;
        if (!loading) { b.append(static_cast<const char *>(p), n); return; }
        if (bad || n > b.size() - at_) { bad = true; return; }
        memcpy(p, b.data() + at_, n);
        at_ += n;
    }
    template <class T> Archive &operator&(T &v)
    {
        static_assert(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>);
        raw(&v, sizeof v);
        return *this;
    }
    Archive &operator&(std::string &s) { size_t n = count(s.size(), 1); if (loading) s.resize(n); raw(s.data(), n); return *this; }
    template <class T> Archive &operator&(std::vector<T> &v)
    {
        size_t n = count(v.size(), sizeof(T));
        if (loading) v.resize(n);
        raw(v.data(), n * sizeof(T));
        return *this;
    }
    template <class T> Archive &operator&(std::deque<T> &d)
    {
        std::vector<T> v(d.begin(), d.end());
        *this & v;
        if (loading) d.assign(v.begin(), v.end());
        return *this;
    }
    void packed(std::vector<uint32_t> &px);            // a picture

    // How many follow. When loading, never more than there are bytes for.
    size_t count(size_t have, size_t each)
    {
        uint64_t n = have;
        *this & n;
        if (bad || (loading && n > (b.size() - at_) / (each ? each : 1))) { bad = true; return 0; }
        return n;
    }
    // Keeps the two sides in step.
    void mark(const char *name)
    {
        uint32_t want = 0, got;
        for (const char *c = name; *c; c++) want = want * 31 + static_cast<unsigned char>(*c);
        got = want;
        *this & got;
        if (got != want) bad = true;
    }
    void check(bool ok) { if (!ok) bad = true; }       // a value no device could have had
    bool ended() const { return at_ == b.size(); }

private:
    size_t at_ = 0;
};

struct SavedState {
    std::string head;                                  // what the machine is made of; can be read without the rest
    std::string devices;
};

// Writes FILE.part and gives it its name with keepState(), once it is safely on the disk. `spare`: room to leave free.
bool writeState(const std::string &file, const SavedState &s, const GuestMemory &mem, uint64_t spare, std::string &err);
bool keepState(const std::string &file, std::string &err);
void dropState(const std::string &file);               // and a .part of it
bool readHead(const std::string &file, std::string &head, std::string &err);
bool readState(const std::string &file, SavedState &s, GuestMemory &mem, std::string &err);        // mem: allocated and still empty

} // namespace qv
