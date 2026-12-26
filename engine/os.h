// os.h -- the system functions the shared code calls. Linux has them all. On Windows the ones below do the same with
// what Windows offers; they live in our namespace, so the code that calls them is one and the same. There this file is
// put in front of every source by the build (see CMakeLists.txt); on Linux it is only needed for a qualified qv::open().
#pragma once
#ifndef _WIN32
#include <dirent.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string>
namespace qv {
using ::send; using ::open; using ::read; using ::write; using ::close; using ::rename; using ::connect;
constexpr int O_PARALLEL = 0;                          // several threads read and write it at once
inline bool absolute(const std::string &p) { return !p.empty() && p[0] == '/'; }
}
#else
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <io.h>
#include <direct.h>
#include <process.h>
#include <pthread_time.h>
#include <string>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#define O_CLOEXEC 0
#define O_NOFOLLOW 0x01000000
#define O_DIRECTORY 0x02000000
#define O_NONBLOCK 0
#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8
#define DT_UNKNOWN 0
#define DT_DIR 4
#define DT_REG 8
#define DT_LNK 10
#undef S_IFLNK
#define S_IFLNK 0xA000
#undef S_ISLNK
#define S_ISLNK(m) (((m) & S_IFMT) == S_IFLNK)
#define IOV_MAX 1024
#define RWF_NOWAIT 8
#define EFD_CLOEXEC 0
#define EFD_NONBLOCK 0
#define SOCK_CLOEXEC 0
#define MSG_NOSIGNAL 0
#define MSG_DONTWAIT 0x40000000
#define UTIME_OMIT ((1l << 30) - 2l)
#ifndef EDQUOT
#define EDQUOT 10069
#endif

struct sockaddr;
struct iovec { void *iov_base; size_t iov_len; };

static_assert(sizeof(off_t) == 8, "a disk is larger than 2 GB");

namespace qv {

constexpr int O_PARALLEL = 0x04000000;

struct stat {
    uint64_t st_dev = 0, st_ino = 0;
    uint32_t st_mode = 0, st_nlink = 1, st_uid = 0, st_gid = 0;
    uint64_t st_rdev = 0;
    int64_t st_size = 0, st_blksize = 4096, st_blocks = 0;
    timespec st_atim{}, st_mtim{}, st_ctim{};
    int64_t st_mtime = 0;
};
struct statvfs { uint64_t f_bsize, f_frsize, f_blocks, f_bfree, f_bavail, f_files, f_ffree, f_favail, f_namemax; };
struct dirent { uint64_t d_ino; unsigned char d_type; char d_name[1024]; };
struct DIR;
struct pollfd { int fd; short events, revents; };

// Paths are UTF-8 with either slash; what comes back has '/'.
int open(const char *path, int flags, int mode = 0);
int close(int fd);                                     // also of a socket
int64_t read(int fd, void *p, size_t n);
int64_t write(int fd, const void *p, size_t n);
int64_t pread(int fd, void *p, size_t n, int64_t at);
int64_t pwrite(int fd, const void *p, size_t n, int64_t at);
int64_t preadv2(int fd, const iovec *v, int n, int64_t at, int flags);
int64_t pwritev(int fd, const iovec *v, int n, int64_t at);
int fsync(int fd);
inline int fdatasync(int fd) { return fsync(fd); }
int ftruncate(int fd, int64_t size);
int flock(int fd, int how);
bool lockByteRange(int fd, uint64_t at, bool alone);   // false: another has it. Nothing is really there, it is only a sign
int stat(const char *path, struct stat *s);
int lstat(const char *path, struct stat *s);
int fstat(int fd, struct stat *s);
int statvfs(const char *path, struct statvfs *s);
int fstatvfs(int fd, struct statvfs *s);
int mkdir(const char *path, int mode);
int rmdir(const char *path);
int unlink(const char *path);
inline int remove(const char *path) { return unlink(path); }
int rename(const char *from, const char *to);
int chmod(const char *path, int mode);                 // only "nobody may write to it" has a meaning
inline int fchmod(int, int) { return 0; }
int futimens(int fd, const timespec t[2]);
int access(const char *path, int how);
char *realpath(const char *path, char *);              // to be freed
DIR *opendir(const char *path);
dirent *readdir(DIR *d);
int closedir(DIR *d);

int socket(int family, int type, int protocol);
int bind(int s, const sockaddr *a, int n);
int listen(int s, int n);
int accept4(int s, sockaddr *a, int *n, int flags);
int connect(int s, const sockaddr *a, int n);
int64_t send(int s, const void *p, size_t n, int flags);
int64_t recv(int s, void *p, size_t n, int flags);
int setsockopt(int s, int level, int name, const void *v, int n);
int getsockname(int s, sockaddr *a, int *n);
int poll(pollfd *p, unsigned n, int ms);
int fromSocket(uint64_t s);                            // a socket another library made, as poll() above takes it
int eventfd(unsigned, int);                            // write() wakes a poll(), one read() quiets it
int pipe(int p[2]);                                    // only to wake a poll(): both ends are that same thing
inline int pipe2(int p[2], int) { return pipe(p); }

std::string wide(const std::wstring &w);
std::wstring wide(const std::string &s);
std::string winError(const std::string &what, uint32_t code = 0);      // 0: the last one
std::string knownFolder(const char *which);            // "LocalAppData", "Downloads", "Documents", "Home"
inline bool absolute(const std::string &p)
{
    return p.size() > 2 && ((p[1] == ':' && (p[2] == '/' || p[2] == '\\')) || (p[0] == '\\' && p[1] == '\\') || (p[0] == '/' && p[1] == '/'));
}

}

#endif
