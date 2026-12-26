// place.h -- a file or folder of the PC that Quin holds on to, in linux/place.cpp and windows/place.cpp. No way of
// reaching one ever goes through a link, so nothing outside of what is shared can be got at.
#pragma once
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#include "../os.h"
#else
#include <sys/stat.h>
#include <sys/uio.h>
#endif

namespace qv {

// Whatever returns int returns 0, or an error as Linux numbers them, which is what Quin understands.
class Place {
public:
    enum : uint32_t { Write = 1, ReadWrite = 2, Access = 3, Alone = 0x80, Empty = 0x200 };     // how to open, in Quin's (and Linux's) numbers
    Place() = default;
    Place(const Place &) = delete;
    ~Place();
    bool there() const;
    int top(const std::string &path);                  // a shared folder itself
    int enter(const Place &from, const std::string &name);
    int again(const Place &p);
    std::string path() const;                          // where it is now; the top one without links, too
    int look(struct stat &s) const;
    int room(uint32_t &block, uint64_t n[5]) const;    // blocks: all, free, free for us; files: all, free
    int link(std::string &to) const;
    int resize(uint64_t size) const;
    // For reading and writing: `fd` is for preadv, pwritev and fsync.
    int open(uint32_t how, int &fd) const;
    int create(const Place &in, const std::string &name, uint32_t how, uint32_t mode, int &fd);
    int makeFolder(const std::string &name, uint32_t mode, struct stat &s) const;
    int remove(const std::string &name, bool folder) const;
    int rename(const std::string &name, const Place &to, const std::string &as) const;
    // What is in the open folder, from `off` on. each: its number, its kind and where to go on; false: that is enough.
    int list(int fd, uint64_t off, const std::function<bool(uint64_t ino, uint8_t kind, uint64_t next, const char *name)> &each) const;
    static int64_t read(int fd, const iovec *v, int n, uint64_t at);
    static int64_t write(int fd, const iovec *v, int n, uint64_t at);
    static int error();                                // errno, in Linux's numbers
    static std::string why();                          // the same in words, right after something failed

private:
#ifdef _WIN32
    std::string path_;
    mutable std::mutex m_;
    mutable std::vector<std::pair<std::string, uint8_t>> names_;       // as they were when it was read from the start
#else
    int at_ = -1;
#endif
};

} // namespace qv
