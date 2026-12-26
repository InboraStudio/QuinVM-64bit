#include "../engine/devices/place.h"
#include <cerrno>
#include <climits>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

namespace qv {
namespace {
std::string own(int fd) { return "/proc/self/fd/" + std::to_string(fd); }
constexpr int kAlways = O_CLOEXEC | O_NONBLOCK;        // opening a pipe would otherwise wait for ever
}

Place::~Place() { if (at_ >= 0) close(at_); }
bool Place::there() const { return at_ >= 0; }
int Place::error() { return errno; }
std::string Place::why() { return strerror(errno); }
int Place::top(const std::string &p) { return (at_ = ::open(p.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC)) < 0 ? errno : 0; }
int Place::enter(const Place &from, const std::string &name) { return (at_ = openat(from.at_, name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC)) < 0 ? errno : 0; }
int Place::again(const Place &p) { return (at_ = fcntl(p.at_, F_DUPFD_CLOEXEC, 0)) < 0 ? errno : 0; }
int Place::look(struct stat &s) const { return fstat(at_, &s) ? errno : 0; }

std::string Place::path() const
{
    char b[PATH_MAX];
    ssize_t n = readlink(own(at_).c_str(), b, sizeof b);
    return n > 0 ? std::string(b, static_cast<size_t>(n)) : "";
}

int Place::room(uint32_t &block, uint64_t n[5]) const
{
    struct statfs s;
    if (fstatfs(at_, &s)) return errno;
    block = static_cast<uint32_t>(s.f_bsize);
    n[0] = s.f_blocks; n[1] = s.f_bfree; n[2] = s.f_bavail; n[3] = s.f_files; n[4] = s.f_ffree;
    return 0;
}

int Place::link(std::string &to) const
{
    char b[PATH_MAX];
    ssize_t n = readlinkat(at_, "", b, sizeof b);
    if (n < 0) return errno;
    to.assign(b, static_cast<size_t>(n));
    return 0;
}

int Place::resize(uint64_t size) const { return truncate(own(at_).c_str(), static_cast<off_t>(size)) ? errno : 0; }
int Place::open(uint32_t how, int &fd) const { return (fd = ::open(own(at_).c_str(), static_cast<int>(how & (Access | Empty)) | kAlways)) < 0 ? errno : 0; }

int Place::create(const Place &in, const std::string &name, uint32_t how, uint32_t mode, int &fd)
{
    fd = openat(in.at_, name.c_str(), static_cast<int>(how & (Access | Alone | Empty)) | O_CREAT | O_NOFOLLOW | kAlways, mode & 0777);
    if (fd < 0) return errno;
    return (at_ = ::open(own(fd).c_str(), O_PATH | O_CLOEXEC)) < 0 ? errno : 0;
}

int Place::makeFolder(const std::string &name, uint32_t mode, struct stat &s) const { return mkdirat(at_, name.c_str(), mode & 0777) || fstatat(at_, name.c_str(), &s, AT_SYMLINK_NOFOLLOW) ? errno : 0; }
int Place::remove(const std::string &name, bool folder) const { return unlinkat(at_, name.c_str(), folder ? AT_REMOVEDIR : 0) ? errno : 0; }
int Place::rename(const std::string &name, const Place &to, const std::string &as) const { return renameat(at_, name.c_str(), to.at_, as.c_str()) ? errno : 0; }

int Place::list(int fd, uint64_t off, const std::function<bool(uint64_t, uint8_t, uint64_t, const char *)> &each) const
{
    if (lseek(fd, static_cast<off_t>(off), SEEK_SET) < 0) return errno;
    struct Raw { uint64_t ino; int64_t off; uint16_t len; uint8_t type; char name[1]; };
    alignas(8) char buf[32768];
    for (;;) {
        long got = syscall(SYS_getdents64, fd, buf, sizeof buf);
        if (got < 0) return errno;
        if (!got) return 0;
        for (long k = 0; k < got;) {
            auto *d = reinterpret_cast<Raw *>(buf + k);
            if (!each(d->ino, d->type, static_cast<uint64_t>(d->off), d->name)) return 0;
            k += d->len;
        }
    }
}

int64_t Place::read(int fd, const iovec *v, int n, uint64_t at) { return preadv(fd, v, n, static_cast<off_t>(at)); }
int64_t Place::write(int fd, const iovec *v, int n, uint64_t at) { return pwritev(fd, v, n, static_cast<off_t>(at)); }

} // namespace qv
