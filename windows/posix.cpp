// posix.cpp -- the functions of engine/os.h, with what Windows has.
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#include <winsock2.h>
#include <ws2tcpip.h>
#include <afunix.h>
#include <windows.h>
#include <winioctl.h>
#include <initguid.h>
#include <knownfolders.h>
#include <shlobj.h>
#include "../engine/os.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <vector>

namespace qv {
namespace {

int errnoOf(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_INVALID_DRIVE: case ERROR_BAD_NETPATH: case ERROR_BAD_NET_NAME: return ENOENT;
    case ERROR_ACCESS_DENIED: case ERROR_WRITE_PROTECT: return EACCES;
    case ERROR_SHARING_VIOLATION: case ERROR_LOCK_VIOLATION: case ERROR_BUSY: return EBUSY;
    case ERROR_FILE_EXISTS: case ERROR_ALREADY_EXISTS: return EEXIST;
    case ERROR_DIR_NOT_EMPTY: return ENOTEMPTY;
    case ERROR_DISK_FULL: case ERROR_HANDLE_DISK_FULL: return ENOSPC;
    case ERROR_INVALID_NAME: case ERROR_BAD_PATHNAME: case ERROR_INVALID_PARAMETER: return EINVAL;
    case ERROR_DIRECTORY: return ENOTDIR;
    case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: return ENOMEM;
    case ERROR_TOO_MANY_OPEN_FILES: return EMFILE;
    case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
    case ERROR_INVALID_HANDLE: return EBADF;
    case ERROR_NOT_SAME_DEVICE: return EXDEV;
    case ERROR_PRIVILEGE_NOT_HELD: return EPERM;
    default: return EIO;
    }
}
int fail(DWORD e = GetLastError()) { errno = errnoOf(e); return -1; }

int netFail()
{
    int e = WSAGetLastError();
    errno = e == WSAEWOULDBLOCK ? EAGAIN : e == WSAEINTR ? EINTR : e == WSAEADDRINUSE ? EADDRINUSE : e == WSAECONNREFUSED ? ECONNREFUSED : e == WSAECONNRESET ? ECONNRESET
          : e == WSAETIMEDOUT ? EAGAIN : e == WSAEAFNOSUPPORT ? EAFNOSUPPORT : e == WSAEACCES ? EACCES : e == WSAEINVAL ? EINVAL : e == WSAENOTSOCK ? EBADF : EIO;
    return -1;
}

// A socket is a handle, a file a small number of the C library. Handles are small numbers too, so this bit tells them apart.
constexpr int kSock = 0x40000000;
bool isSock(int fd) { return fd >= 0 && fd & kSock; }
SOCKET sock(int fd) { return isSock(fd) ? static_cast<SOCKET>(fd & ~kSock) : INVALID_SOCKET; }
void net()
{
    static std::once_flag once;
    std::call_once(once, [] { WSADATA w; WSAStartup(MAKEWORD(2, 2), &w); });
}

// Names longer than 260 characters need the prefix, and that takes only whole paths with backslashes.
std::wstring native(const char *path)
{
    std::wstring w = wide(std::string(path));
    std::replace(w.begin(), w.end(), L'/', L'\\');
    if (w.size() < 240 || w.rfind(L"\\\\?\\", 0) == 0) return w;
    std::wstring full(32768, 0);
    DWORD n = GetFullPathNameW(w.c_str(), 32768, full.data(), nullptr);
    if (!n || n >= 32768) return w;
    full.resize(n);
    return full.rfind(L"\\\\", 0) == 0 ? L"\\\\?\\UNC" + full.substr(1) : L"\\\\?\\" + full;
}

HANDLE handle(int fd) { return isSock(fd) ? INVALID_HANDLE_VALUE : reinterpret_cast<HANDLE>(_get_osfhandle(fd)); }

// The event each thread waits with. The lowest bit keeps a completion port out of it.
struct Event { HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr); ~Event() { CloseHandle(h); } };

int64_t transfer(int fd, void *p, size_t n, int64_t at, bool out)
{
    static thread_local Event ev;
    HANDLE h = handle(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    OVERLAPPED o{};
    o.Offset = static_cast<DWORD>(at);
    o.OffsetHigh = static_cast<DWORD>(static_cast<uint64_t>(at) >> 32);
    o.hEvent = ev.h;
    auto size = static_cast<DWORD>(std::min<size_t>(n, 64 << 20));
    DWORD did = 0;
    BOOL ok = out ? WriteFile(h, p, size, &did, &o) : ReadFile(h, p, size, &did, &o);
    if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(h, &o, &did, TRUE);
    if (ok) return did;
    if (GetLastError() == ERROR_HANDLE_EOF) return 0;
    return fail();
}

timespec when(LARGE_INTEGER t)
{
    int64_t n = t.QuadPart - 116444736000000000ll;
    return {static_cast<time_t>(n / 10000000), static_cast<long>(n % 10000000 * 100)};
}

int describe(HANDLE h, struct stat *s)
{
    if (GetFileType(h) != FILE_TYPE_DISK) { *s = {}; s->st_mode = S_IFCHR; return 0; }
    FILE_BASIC_INFO b;
    FILE_STANDARD_INFO z;
    BY_HANDLE_FILE_INFORMATION i;
    if (!GetFileInformationByHandleEx(h, FileBasicInfo, &b, sizeof b) || !GetFileInformationByHandleEx(h, FileStandardInfo, &z, sizeof z) || !GetFileInformationByHandle(h, &i)) return fail();
    *s = {};
    FILE_ATTRIBUTE_TAG_INFO t{};
    bool link = b.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && GetFileInformationByHandleEx(h, FileAttributeTagInfo, &t, sizeof t) &&
                (t.ReparseTag == IO_REPARSE_TAG_SYMLINK || t.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT);
    bool ro = b.FileAttributes & FILE_ATTRIBUTE_READONLY;
    s->st_mode = link ? S_IFLNK | 0777u : z.Directory ? S_IFDIR | 0755u : S_IFREG | (ro ? 0444u : 0644u);
    s->st_nlink = z.NumberOfLinks;
    s->st_size = z.Directory ? 0 : z.EndOfFile.QuadPart;
    s->st_blocks = (z.AllocationSize.QuadPart + 511) / 512;
    s->st_dev = i.dwVolumeSerialNumber;
    s->st_ino = static_cast<uint64_t>(i.nFileIndexHigh) << 32 | i.nFileIndexLow;
    s->st_atim = when(b.LastAccessTime);
    s->st_mtim = when(b.LastWriteTime);
    s->st_ctim = when(b.ChangeTime);
    s->st_mtime = s->st_mtim.tv_sec;
    return 0;
}

int statAt(const char *path, struct stat *s, bool follow)
{
    HANDLE h = CreateFileW(native(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail();
    int r = describe(h, s);
    CloseHandle(h);
    return r;
}

} // namespace

// ── words ───────────────────────────────────────────────────────────────────

std::string wide(const std::wstring &w)
{
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring wide(const std::string &s)
{
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string winError(const std::string &what, uint32_t code)
{
    if (!code) code = GetLastError();
    wchar_t *t = nullptr;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0, reinterpret_cast<wchar_t *>(&t), 0, nullptr);
    std::string s = n ? wide(std::wstring(t, n)) : "";
    if (t) LocalFree(t);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' ' || s.back() == '.')) s.pop_back();
    char c[24];
    snprintf(c, sizeof c, " (%08x)", static_cast<unsigned>(code));
    return what + (s.empty() ? "" : ": " + s) + c;
}

std::string knownFolder(const char *which)
{
    std::string w = which;
    const GUID &id = w == "Downloads" ? FOLDERID_Downloads : w == "Documents" ? FOLDERID_Documents : w == "Home" ? FOLDERID_Profile : FOLDERID_LocalAppData;
    PWSTR p = nullptr;
    std::string s;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) s = wide(std::wstring(p));
    CoTaskMemFree(p);
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

// ── files ───────────────────────────────────────────────────────────────────

int open(const char *path, int flags, int)
{
    bool folder = flags & O_DIRECTORY;
    DWORD want = (flags & (O_WRONLY | O_RDWR)) == O_WRONLY ? GENERIC_WRITE : (flags & O_RDWR) ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
    if (flags & O_APPEND) want = (want & ~GENERIC_WRITE) | FILE_APPEND_DATA | SYNCHRONIZE | FILE_READ_ATTRIBUTES;
    bool empty = flags & O_TRUNC && flags & O_NOFOLLOW && !(flags & O_CREAT);          // once it is known to be no link
    if (empty) flags &= ~O_TRUNC;
    DWORD how = flags & O_CREAT ? (flags & O_EXCL ? CREATE_NEW : flags & O_TRUNC ? CREATE_ALWAYS : OPEN_ALWAYS) : flags & O_TRUNC ? TRUNCATE_EXISTING : OPEN_EXISTING;
    DWORD attr = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS | (flags & O_PARALLEL ? FILE_FLAG_OVERLAPPED : 0) | (flags & O_NOFOLLOW ? FILE_FLAG_OPEN_REPARSE_POINT : 0);
    HANDLE h = CreateFileW(native(path).c_str(), want, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, how, attr, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail();
    BY_HANDLE_FILE_INFORMATION i{};
    if (GetFileType(h) == FILE_TYPE_DISK && GetFileInformationByHandle(h, &i)) {
        bool dir = i.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY;
        FILE_ATTRIBUTE_TAG_INFO t{};
        bool link = flags & O_NOFOLLOW && i.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && GetFileInformationByHandleEx(h, FileAttributeTagInfo, &t, sizeof t) &&
                    (t.ReparseTag == IO_REPARSE_TAG_SYMLINK || t.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT);
        if ((folder && !dir) || link) { CloseHandle(h); errno = link ? ELOOP : ENOTDIR; return -1; }
        // A file in OneDrive is a kind of link too: opened like this it is only the stand-in for what is in the cloud,
        // and cannot be read. Opened the usual way Windows fetches it. It must still be the same file.
        if (flags & O_NOFOLLOW && i.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT && !dir) {
            BY_HANDLE_FILE_INFORMATION j{};
            HANDLE real = CreateFileW(native(path).c_str(), want, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, attr & ~static_cast<DWORD>(FILE_FLAG_OPEN_REPARSE_POINT), nullptr);
            DWORD e = GetLastError();
            CloseHandle(h);
            if (real == INVALID_HANDLE_VALUE) return fail(e);
            h = real;
            if (!GetFileInformationByHandle(h, &j) || j.dwVolumeSerialNumber != i.dwVolumeSerialNumber || j.nFileIndexHigh != i.nFileIndexHigh || j.nFileIndexLow != i.nFileIndexLow) {
                CloseHandle(h);
                errno = ELOOP;
                return -1;
            }
        }
    }
    if (empty) {
        FILE_END_OF_FILE_INFO z{};
        if (!SetFileInformationByHandle(h, FileEndOfFileInfo, &z, sizeof z)) { DWORD e = GetLastError(); CloseHandle(h); return fail(e); }
    }
    if (flags & O_PARALLEL && flags & O_CREAT) {       // holes take no room
        DWORD n;
        OVERLAPPED o{};
        o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, nullptr, &o) && GetLastError() == ERROR_IO_PENDING) GetOverlappedResult(h, &o, &n, TRUE);
        CloseHandle(o.hEvent);
    }
    int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), (flags & (O_WRONLY | O_RDWR | O_APPEND)) | _O_BINARY | _O_NOINHERIT);
    if (fd < 0) CloseHandle(h);
    return fd;
}

int close(int fd)
{
    if (isSock(fd)) return closesocket(sock(fd)) ? netFail() : 0;
    return _close(fd);
}

int64_t read(int fd, void *p, size_t n)
{
    if (isSock(fd)) return recv(fd, p, n, 0);
    return _read(fd, p, static_cast<unsigned>(std::min<size_t>(n, 1 << 30)));
}

int64_t write(int fd, const void *p, size_t n)
{
    if (isSock(fd)) return send(fd, p, n, 0);
    return _write(fd, p, static_cast<unsigned>(std::min<size_t>(n, 1 << 30)));
}

int64_t pread(int fd, void *p, size_t n, int64_t at) { return n ? transfer(fd, p, n, at, false) : 0; }
int64_t pwrite(int fd, const void *p, size_t n, int64_t at) { return n ? transfer(fd, const_cast<void *>(p), n, at, true) : 0; }

int64_t preadv2(int fd, const iovec *v, int n, int64_t at, int flags)
{
    if (flags & RWF_NOWAIT) { errno = EAGAIN; return -1; }             // nobody can say here whether it would have to wait
    int64_t all = 0;
    for (int i = 0; i < n; i++) {
        int64_t k = pread(fd, v[i].iov_base, v[i].iov_len, at + all);
        if (k < 0) return all ? all : -1;
        all += k;
        if (static_cast<size_t>(k) < v[i].iov_len) break;
    }
    return all;
}

int64_t pwritev(int fd, const iovec *v, int n, int64_t at)
{
    int64_t all = 0;
    for (int i = 0; i < n; i++) {
        int64_t k = pwrite(fd, v[i].iov_base, v[i].iov_len, at + all);
        if (k < 0) return all ? all : -1;
        all += k;
        if (static_cast<size_t>(k) < v[i].iov_len) break;
    }
    return all;
}

int fsync(int fd)
{
    HANDLE h = handle(fd);
    if (FlushFileBuffers(h)) return 0;
    BY_HANDLE_FILE_INFORMATION i;                      // a folder opened to read has nothing of its own to write
    if (GetLastError() == ERROR_ACCESS_DENIED && GetFileInformationByHandle(h, &i)) return 0;
    return fail();
}

int ftruncate(int fd, int64_t size)
{
    FILE_END_OF_FILE_INFO e;
    e.EndOfFile.QuadPart = size;
    return SetFileInformationByHandle(handle(fd), FileEndOfFileInfo, &e, sizeof e) ? 0 : fail();
}

bool lockByteRange(int fd, uint64_t at, bool alone)
{
    OVERLAPPED o{};
    at += 1ull << 62;                                  // far behind the end, where nobody reads or writes
    o.Offset = static_cast<DWORD>(at);
    o.OffsetHigh = static_cast<DWORD>(at >> 32);
    o.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    BOOL ok = LockFileEx(handle(fd), LOCKFILE_FAIL_IMMEDIATELY | (alone ? LOCKFILE_EXCLUSIVE_LOCK : 0), 0, 1, 0, &o);
    DWORD e = ok ? 0 : GetLastError(), n;
    if (e == ERROR_IO_PENDING) e = GetOverlappedResult(handle(fd), &o, &n, TRUE) ? 0 : GetLastError();
    CloseHandle(o.hEvent);
    return e != ERROR_LOCK_VIOLATION;                  // some network drives have no locks at all
}

int flock(int fd, int how)
{
    if (how & LOCK_UN) return 0;                       // closing it does that
    if (lockByteRange(fd, 0, how & LOCK_EX)) return 0;
    errno = EWOULDBLOCK;
    return -1;
}

int stat(const char *path, struct stat *s) { return statAt(path, s, true); }
int lstat(const char *path, struct stat *s) { return statAt(path, s, false); }
int fstat(int fd, struct stat *s) { return describe(handle(fd), s); }

int statvfs(const char *path, struct statvfs *s)
{
    ULARGE_INTEGER mine, all, free;
    std::wstring p = native(path);
    DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return fail();
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) p = p.substr(0, p.find_last_of(L'\\') + 1);
    if (!GetDiskFreeSpaceExW(p.empty() ? nullptr : p.c_str(), &mine, &all, &free)) return fail();
    *s = {4096, 4096, all.QuadPart / 4096, free.QuadPart / 4096, mine.QuadPart / 4096, 1 << 30, 1 << 30, 1 << 30, 255};
    return 0;
}

int fstatvfs(int fd, struct statvfs *s)
{
    std::wstring w(32768, 0);
    DWORD n = GetFinalPathNameByHandleW(handle(fd), w.data(), 32768, FILE_NAME_NORMALIZED);
    if (!n || n >= 32768) return fail();
    w.resize(n);
    return statvfs(wide(w).c_str(), s);
}

int mkdir(const char *path, int) { return CreateDirectoryW(native(path).c_str(), nullptr) ? 0 : fail(); }
int rmdir(const char *path) { return RemoveDirectoryW(native(path).c_str()) ? 0 : fail(); }

int unlink(const char *path)
{
    std::wstring p = native(path);
    DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return DeleteFileW(p.c_str()) ? 0 : fail();      // a socket may not even say what it is
    if (a & FILE_ATTRIBUTE_DIRECTORY) {                // a link to a folder goes like a file, a folder does not
        if (a & FILE_ATTRIBUTE_REPARSE_POINT) return RemoveDirectoryW(p.c_str()) ? 0 : fail();
        errno = EISDIR;
        return -1;
    }
    if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p.c_str(), a & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
    if (DeleteFileW(p.c_str())) return 0;
    DWORD e = GetLastError();
    if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p.c_str(), a);
    return fail(e);
}

int rename(const char *from, const char *to)
{
    std::wstring f = native(from), t = native(to);
    for (int i = 0;; i++) {
        if (MoveFileExW(f.c_str(), t.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return 0;
        DWORD e = GetLastError();
        // A virus scanner or the indexer has just opened it: they let go soon.
        if (i == 40 || (e != ERROR_ACCESS_DENIED && e != ERROR_SHARING_VIOLATION)) return fail(e);
        if (GetFileAttributesW(f.c_str()) == INVALID_FILE_ATTRIBUTES) return fail(e);
        DWORD a = GetFileAttributesW(t.c_str());
        if (a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY) return fail(e);
        Sleep(25);
    }
}

int chmod(const char *path, int mode)
{
    std::wstring p = native(path);
    DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND ? fail() : 0;
    if (a & FILE_ATTRIBUTE_REPARSE_POINT) return 0;    // a socket: its folder is the user's own
    DWORD b = mode & 0200 ? a & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY) : a | FILE_ATTRIBUTE_READONLY;
    return a == b || a & FILE_ATTRIBUTE_DIRECTORY || SetFileAttributesW(p.c_str(), b) ? 0 : fail();
}

int futimens(int fd, const timespec t[2])
{
    FILETIME f[2];
    bool set[2];
    for (int i = 0; i < 2; i++) {
        set[i] = t[i].tv_nsec != UTIME_OMIT;
        int64_t n = t[i].tv_sec * 10000000ll + t[i].tv_nsec / 100 + 116444736000000000ll;
        f[i] = {static_cast<DWORD>(n), static_cast<DWORD>(n >> 32)};
    }
    return SetFileTime(handle(fd), nullptr, set[0] ? &f[0] : nullptr, set[1] ? &f[1] : nullptr) ? 0 : fail();
}

int access(const char *path, int how)
{
    std::wstring p = native(path);
    DWORD a = GetFileAttributesW(p.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return fail();
    bool dir = a & FILE_ATTRIBUTE_DIRECTORY;
    if (how & W_OK && !dir && a & FILE_ATTRIBUTE_READONLY) { errno = EACCES; return -1; }
    DWORD want = (how & R_OK ? (dir ? FILE_LIST_DIRECTORY : FILE_READ_DATA) : 0) | (how & W_OK ? (dir ? FILE_ADD_FILE : FILE_WRITE_DATA) : 0);
    if (!want) return 0;
    HANDLE h = CreateFileW(p.c_str(), want, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return fail();
    CloseHandle(h);
    return 0;
}

char *realpath(const char *path, char *)
{
    HANDLE h = CreateFileW(native(path).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) { fail(); return nullptr; }
    std::wstring w(32768, 0);
    DWORD n = GetFinalPathNameByHandleW(h, w.data(), 32768, FILE_NAME_NORMALIZED);
    if (!n || n >= 32768) n = GetFullPathNameW(native(path).c_str(), 32768, w.data(), nullptr);
    CloseHandle(h);
    if (!n || n >= 32768) { fail(); return nullptr; }
    w.resize(n);
    if (w.rfind(L"\\\\?\\UNC\\", 0) == 0) w = L"\\\\" + w.substr(8);
    else if (w.rfind(L"\\\\?\\", 0) == 0) w = w.substr(4);
    std::replace(w.begin(), w.end(), L'\\', L'/');
    return _strdup(wide(w).c_str());
}

struct DIR { HANDLE h; WIN32_FIND_DATAW f; bool first; dirent e; };

DIR *opendir(const char *path)
{
    std::wstring p = native(path);
    if (!p.empty() && p.back() != L'\\') p += L'\\';
    auto *d = new DIR{};
    d->h = FindFirstFileExW((p + L"*").c_str(), FindExInfoBasic, &d->f, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    d->first = true;
    if (d->h != INVALID_HANDLE_VALUE) return d;
    DWORD e = GetLastError();
    delete d;
    fail(e);
    return nullptr;
}

dirent *readdir(DIR *d)
{
    if (!d->first && !FindNextFileW(d->h, &d->f)) return nullptr;
    d->first = false;
    DWORD a = d->f.dwFileAttributes;
    bool link = a & FILE_ATTRIBUTE_REPARSE_POINT && (d->f.dwReserved0 == IO_REPARSE_TAG_SYMLINK || d->f.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
    d->e.d_ino = 1;
    d->e.d_type = link ? DT_LNK : a & FILE_ATTRIBUTE_DIRECTORY ? DT_DIR : DT_REG;
    std::string n = wide(std::wstring(d->f.cFileName));
    snprintf(d->e.d_name, sizeof d->e.d_name, "%s", n.c_str());
    return &d->e;
}

int closedir(DIR *d) { FindClose(d->h); delete d; return 0; }

// ── sockets ─────────────────────────────────────────────────────────────────

int fromSocket(uint64_t s) { return static_cast<int>(s) | kSock; }

// Only for tests in an old Wine, which has no AF_UNIX: QUINVM_TEST_PORT is a port of this PC to use instead.
static const sockaddr *stand(const sockaddr *a, int &n)
{
    static const char *port = getenv("QUINVM_TEST_PORT");
    static sockaddr_in in{};
    if (!port || a->sa_family != AF_UNIX) return a;
    in.sin_family = AF_INET;
    in.sin_port = htons(static_cast<u_short>(atoi(port)));
    in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    n = sizeof in;
    return reinterpret_cast<const sockaddr *>(&in);
}

int socket(int family, int type, int protocol)
{
    net();
    if (family == AF_UNIX && getenv("QUINVM_TEST_PORT")) family = AF_INET;
    SOCKET s = WSASocketW(family, type, protocol, nullptr, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) return netFail();
    if (s >= static_cast<SOCKET>(kSock)) { closesocket(s); errno = EMFILE; return -1; }
    return fromSocket(s);
}

int bind(int s, const sockaddr *a, int n)
{
    if (getenv("QUINVM_TEST_PORT") && a->sa_family == AF_UNIX) close(qv::open(reinterpret_cast<const sockaddr_un *>(a)->sun_path, O_CREAT | O_RDWR, 0600));
    a = stand(a, n);
    return ::bind(sock(s), a, n) ? netFail() : 0;
}
int listen(int s, int n) { return ::listen(sock(s), n) ? netFail() : 0; }
int accept4(int s, sockaddr *a, int *n, int)
{
    SOCKET c = ::accept(sock(s), a, n);
    if (c == INVALID_SOCKET) return netFail();
    SetHandleInformation(reinterpret_cast<HANDLE>(c), HANDLE_FLAG_INHERIT, 0);
    return fromSocket(c);
}
int connect(int s, const sockaddr *a, int n) { a = stand(a, n); return ::connect(sock(s), a, n) ? netFail() : 0; }

// MSG_DONTWAIT does not exist here, so it is asked first whether there would be a wait.
static bool now(int s, short what)
{
    WSAPOLLFD p{sock(s), what, 0};
    if (WSAPoll(&p, 1, 0) > 0) return true;
    errno = EAGAIN;
    return false;
}

int64_t send(int s, const void *p, size_t n, int flags)
{
    if (flags & MSG_DONTWAIT && !now(s, POLLWRNORM)) return -1;
    int k = ::send(sock(s), static_cast<const char *>(p), static_cast<int>(std::min<size_t>(n, flags & MSG_DONTWAIT ? 65536 : 1 << 30)), 0);
    return k < 0 ? netFail() : k;
}
int64_t recv(int s, void *p, size_t n, int flags)
{
    if (flags & MSG_DONTWAIT && !now(s, POLLRDNORM)) return -1;
    int k = ::recv(sock(s), static_cast<char *>(p), static_cast<int>(std::min<size_t>(n, 1 << 30)), flags & MSG_PEEK);
    return k < 0 ? netFail() : k;
}

int setsockopt(int s, int level, int name, const void *v, int n)
{
    DWORD ms;
    if (level == SOL_SOCKET && (name == SO_RCVTIMEO || name == SO_SNDTIMEO) && n == static_cast<int>(sizeof(timeval))) {
        auto *t = static_cast<const timeval *>(v);
        ms = static_cast<DWORD>(t->tv_sec * 1000 + t->tv_usec / 1000);
        v = &ms;
        n = sizeof ms;
    }
    return ::setsockopt(sock(s), level, name, static_cast<const char *>(v), n) ? netFail() : 0;
}
int getsockname(int s, sockaddr *a, int *n) { return ::getsockname(sock(s), a, n) ? netFail() : 0; }

int poll(pollfd *p, unsigned n, int ms)
{
    net();
    WSAPOLLFD few[16];
    std::vector<WSAPOLLFD> many;
    WSAPOLLFD *w = few;
    if (n > 16) { many.resize(n); w = many.data(); }
    for (unsigned i = 0; i < n; i++) {
        w[i] = {sock(p[i].fd), static_cast<short>(p[i].events & (POLLIN | POLLOUT)), 0};       // POLLPRI is an error here
        p[i].revents = 0;
    }
    int r = WSAPoll(w, n, ms);
    if (r < 0) return netFail();
    for (unsigned i = 0; i < n; i++) p[i].revents = w[i].revents;
    return r;
}

// A datagram socket that talks to itself.
int eventfd(unsigned, int)
{
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return -1;
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int n = sizeof a;
    u_long quiet = 1;
    if (::bind(sock(s), reinterpret_cast<sockaddr *>(&a), sizeof a) || ::getsockname(sock(s), reinterpret_cast<sockaddr *>(&a), &n) ||
        ::connect(sock(s), reinterpret_cast<sockaddr *>(&a), sizeof a) || ioctlsocket(sock(s), FIONBIO, &quiet)) {
        netFail();
        close(s);
        return -1;
    }
    return s;
}

int pipe(int p[2])
{
    p[0] = eventfd(0, 0);
    if (p[0] < 0) return -1;
    WSAPROTOCOL_INFOW i;
    SOCKET s = WSADuplicateSocketW(sock(p[0]), GetCurrentProcessId(), &i) ? INVALID_SOCKET
             : WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &i, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (s == INVALID_SOCKET) { netFail(); close(p[0]); return -1; }
    p[1] = fromSocket(s);
    return 0;
}

} // namespace qv
