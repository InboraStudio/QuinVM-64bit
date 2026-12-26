// symbols.h -- which function and source line an address belongs to, and the lines that says this about a crash in the log.
#pragma once
#include "../boot/loader.h"
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace qv {

// One program's symbols. The file is kept in memory, so it stays the right one when the original is built anew.
class Symbols {
public:
    static std::shared_ptr<Symbols> make(const std::string &elf);      // nullptr: no 64-bit ELF file
    ~Symbols();
    bool code(uint64_t a) const;                       // is there code of it at this address
    bool fixed() const { return fixed_; }              // it always runs at the addresses in its file
    // Is it what the guest has in memory?
    bool isIn(const GuestMemory &mem) const;
    // "kpanic at kernel/src/kpanic.c:127"; more than one when functions were built into each other, innermost first.
    // call: the address is where a call returns to, and the call itself is meant.
    std::vector<std::string> where(uint64_t a, bool call = false) const;
    std::string path() const;                          // a name under which other programs of this user can open it, while this one runs
private:
    struct Fn { uint64_t at, size; const char *name; };
    struct Range { uint64_t at, size, offset; };
    bool parse();
#ifndef _WIN32
    int fd_ = -1;
#endif
    const uint8_t *p_ = nullptr;
    size_t n_ = 0;
    bool fixed_ = false;
    std::vector<Fn> fns_;
    std::vector<Range> code_;
};

// The kernel among those that can be started from here which the guest has in memory.
std::shared_ptr<Symbols> findKernel(const BootSource &s, const GuestMemory &mem);
std::shared_ptr<Symbols> findProgram(Disk &system, const std::string &name);       // a program on Quin's disk, by the name of its thread

// Reads Quin's log as it is written and says where in the source a crash happened, right below it.
class CrashLines {
public:
    using Kernel = std::function<std::shared_ptr<Symbols>()>;
    using Program = std::function<std::shared_ptr<Symbols>(const std::string &)>;
    CrashLines(std::function<void(const std::string &)> say, Kernel k, Program p);
    ~CrashLines();
    void line(const char *s, size_t n);                // from any thread; the work is done on one of its own

    struct Found { bool program = false, calls = false; std::string name; std::vector<std::pair<uint64_t, bool>> at; };      // addresses; true: found on the stack. calls: they are known to be the callers
    static bool read(const std::string &line, int &stackLines, Found &f);
private:
    void work();
    std::function<void(const std::string &)> say_;
    Kernel kernel_;
    Program program_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<Found> todo_;
    int stackLines_ = 0;
    bool quit_ = false;
    std::thread thread_;
};

} // namespace qv
