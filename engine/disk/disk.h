// disk.h -- a disk image: raw, or qcow2 with an optional backing file. All calls may come from several threads.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <sys/uio.h>
#include <vector>

namespace qv {

using IoVec = std::vector<iovec>;

class Disk {
public:
    virtual ~Disk() = default;
    virtual uint64_t size() const = 0;
    // 0, or -errno. With nowait, -EAGAIN when the data is not in the PC's memory already.
    virtual int read(uint64_t off, const IoVec &v, bool nowait = false) = 0;
    virtual int write(uint64_t off, const IoVec &v) = 0;
    virtual int flush() = 0;

    int readBuf(uint64_t off, void *p, size_t n) { return read(off, {{p, n}}); }
    int writeBuf(uint64_t off, const void *p, size_t n) { return write(off, {{const_cast<void *>(p), n}}); }

    // Opens an image and locks it the way QEMU does, so the two never write to one disk at once.
    static std::unique_ptr<Disk> open(const std::string &path, bool writable, std::string &err);
    // Makes an empty qcow2 on top of `backing`: the backing file is only read from then on.
    static bool createOverlay(const std::string &path, const std::string &backing, std::string &err);
    static bool create(const std::string &path, uint64_t bytes, std::string &err);
    // The file a qcow2 is built on, as written in it; empty for anything else.
    static std::string backingOf(const std::string &path);
    // The backing file is somewhere else now, with the same contents.
    static bool setBacking(const std::string &path, const std::string &backing, std::string &err);
};

// Helpers shared by the formats and the unit tests.
size_t iovLen(const IoVec &v);
IoVec iovSlice(const IoVec &v, size_t off, size_t len);
std::unique_ptr<Disk> openQcow2(int fd, const std::string &path, bool writable, std::string &err);
int preadvAll(int fd, IoVec v, uint64_t off, bool nowait);
int pwritevAll(int fd, IoVec v, uint64_t off);

} // namespace qv
