#include "disk.h"
#include "../os.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace qv {

size_t iovLen(const IoVec &v)
{
    size_t n = 0;
    for (auto &i : v) n += i.iov_len;
    return n;
}

IoVec iovSlice(const IoVec &v, size_t off, size_t len)
{
    IoVec out;
    for (auto &i : v) {
        if (!len) break;
        if (off >= i.iov_len) { off -= i.iov_len; continue; }
        size_t n = std::min(i.iov_len - off, len);
        out.push_back({static_cast<char *>(i.iov_base) + off, n});
        len -= n;
        off = 0;
    }
    return out;
}

// Reads past the end of the file give zeros, as a sparse or truncated image should.
int preadvAll(int fd, IoVec v, uint64_t off, bool nowait)
{
    size_t left = iovLen(v), done = 0;
    IoVec cur = v;
    while (left) {
        ssize_t n = preadv2(fd, cur.data(), static_cast<int>(std::min<size_t>(cur.size(), IOV_MAX)),
                            static_cast<off_t>(off + done), nowait ? RWF_NOWAIT : 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (nowait && errno == EOPNOTSUPP) return -EAGAIN;
            return -errno;
        }
        if (n == 0) {
            for (auto &i : cur) memset(i.iov_base, 0, i.iov_len);
            return 0;
        }
        done += static_cast<size_t>(n);
        left -= static_cast<size_t>(n);
        if (left) cur = iovSlice(v, done, left);
    }
    return 0;
}

int pwritevAll(int fd, IoVec v, uint64_t off)
{
    size_t left = iovLen(v), done = 0;
    IoVec cur = v;
    while (left) {
        ssize_t n = pwritev(fd, cur.data(), static_cast<int>(std::min<size_t>(cur.size(), IOV_MAX)),
                            static_cast<off_t>(off + done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (n == 0) return -EIO;
        done += static_cast<size_t>(n);
        left -= static_cast<size_t>(n);
        if (left) cur = iovSlice(v, done, left);
    }
    return 0;
}

namespace {

// QEMU's scheme: a read lock on byte 100+p says "I use permission p", on 200+p "nobody else may".
enum { kRead = 0, kWrite = 1, kResize = 3 };

#ifdef _WIN32
// No other program there takes part in this, so one lock is enough: alone to write, together to read.
bool lockImage(int fd, bool writable) { return lockByteRange(fd, 0, writable); }
#else
bool lockByte(int fd, off_t b)
{
    struct flock l{};
    l.l_type = F_RDLCK; l.l_whence = SEEK_SET; l.l_start = b; l.l_len = 1;
    return fcntl(fd, F_OFD_SETLK, &l) == 0 || errno == EINVAL || errno == ENOLCK;
}

bool heldByOther(int fd, off_t b)
{
    struct flock l{};
    l.l_type = F_WRLCK; l.l_whence = SEEK_SET; l.l_start = b; l.l_len = 1;
    return fcntl(fd, F_OFD_GETLK, &l) == 0 && l.l_type != F_UNLCK;
}

bool lockImage(int fd, bool writable)
{
    bool ok = lockByte(fd, 100 + kRead) && lockByte(fd, 200 + kWrite) && lockByte(fd, 200 + kResize);
    if (writable) ok = ok && lockByte(fd, 100 + kWrite) && lockByte(fd, 100 + kResize);
    if (!ok || heldByOther(fd, 200 + kRead) || heldByOther(fd, 100 + kWrite) || heldByOther(fd, 100 + kResize)) return false;
    return !writable || (!heldByOther(fd, 200 + kWrite) && !heldByOther(fd, 200 + kResize));
}
#endif

class RawDisk final : public Disk {
public:
    RawDisk(int fd, uint64_t size, bool writable) : fd_(fd), size_(size), writable_(writable) {}
    ~RawDisk() override { if (writable_) fdatasync(fd_); close(fd_); }
    uint64_t size() const override { return size_; }
    int read(uint64_t off, const IoVec &v, bool nowait) override
    {
        size_t n = iovLen(v);
        return off > size_ || n > size_ - off ? -EINVAL : preadvAll(fd_, v, off, nowait);
    }
    int write(uint64_t off, const IoVec &v) override
    {
        size_t n = iovLen(v);
        if (!writable_) return -EROFS;
        return off > size_ || n > size_ - off ? -EINVAL : pwritevAll(fd_, v, off);
    }
    int flush() override { return writable_ && fdatasync(fd_) < 0 ? -errno : 0; }

private:
    int fd_;
    uint64_t size_;
    bool writable_;
};

} // namespace

std::unique_ptr<Disk> Disk::open(const std::string &path, bool writable, std::string &err)
{
    int fd = qv::open(path.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_PARALLEL);
    if (fd < 0) { err = path + ": " + strerror(errno); return nullptr; }
    struct stat st{};
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) { err = path + " is not a disk image"; close(fd); return nullptr; }
    if (!lockImage(fd, writable)) {
        err = path + " is in use by another virtual machine. Close that one first.";
        close(fd);
        return nullptr;
    }
    char magic[4] = {};
    if (pread(fd, magic, 4, 0) == 4 && !memcmp(magic, "QFI\xfb", 4)) return openQcow2(fd, path, writable, err);
    return std::make_unique<RawDisk>(fd, static_cast<uint64_t>(st.st_size), writable);
}

} // namespace qv
