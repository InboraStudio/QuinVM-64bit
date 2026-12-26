// Windows has no handle that names are looked up from, so a place is a path here, and it is checked at every step that
// no part of the way has become a link.
#include "../engine/devices/place.h"
#include "../engine/pc.h"
#include <cerrno>

namespace qv {
namespace {

int number(int e)
{
    switch (e) {                                       // most have the same number in both
    case ENOTEMPTY: return 39;
    case ENAMETOOLONG: return 36;
    case ELOOP: return 40;
    case EOPNOTSUPP: return 95;
    default: return e < 35 ? e : 5;
    }
}

std::string whole(const std::string &p) { return p.size() == 2 ? p + "/" : p; }       // "E:" alone means something else

struct Fd { int n; ~Fd() { if (n >= 0) close(n); } };

int folder(const std::string &path)
{
    struct stat s;
    if (lstat(whole(path).c_str(), &s)) return Place::error();
    return S_ISDIR(s.st_mode) ? 0 : 20;                // a link is none
}

} // namespace

Place::~Place() = default;
bool Place::there() const { return !path_.empty(); }
int Place::error() { return number(errno); }
std::string Place::why() { return winError("Windows"); }
int Place::again(const Place &p) { path_ = p.path_; return 0; }
std::string Place::path() const { return path_; }

int Place::top(const std::string &p)
{
    std::string f = fullPath(p);
    if (f.empty()) return error();
    while (f.size() > 1 && f.back() == '/') f.pop_back();
    if (int e = folder(f)) return e;
    path_ = f;
    return 0;
}

int Place::enter(const Place &from, const std::string &name)
{
    if (!usableName(name)) return 2;
    if (int e = folder(from.path_)) return e;
    struct stat s;
    std::string p = from.path_ + "/" + name;
    if (lstat(p.c_str(), &s)) return error();
    path_ = p;
    return 0;
}

int Place::look(struct stat &s) const { return lstat(whole(path_).c_str(), &s) ? error() : 0; }

int Place::room(uint32_t &block, uint64_t n[5]) const
{
    struct statvfs s;
    if (statvfs(whole(path_).c_str(), &s)) return error();
    block = static_cast<uint32_t>(s.f_bsize);
    n[0] = s.f_blocks; n[1] = s.f_bfree; n[2] = s.f_bavail; n[3] = s.f_files; n[4] = s.f_ffree;
    return 0;
}

int Place::link(std::string &) const { return 22; }    // where one leads means nothing to Quin

int Place::resize(uint64_t size) const
{
    Fd f{qv::open(path_.c_str(), O_WRONLY | O_NOFOLLOW)};
    return f.n < 0 || ftruncate(f.n, static_cast<int64_t>(size)) ? error() : 0;
}

static int flags(uint32_t how) { return ((how & Place::Access) == Place::Write ? O_WRONLY : how & Place::ReadWrite ? O_RDWR : O_RDONLY) | (how & Place::Empty ? O_TRUNC : 0) | O_NOFOLLOW | O_PARALLEL; }

int Place::open(uint32_t how, int &fd) const
{
    // Emptying one to read it is something Windows will not do in a single step.
    if (how & Empty && !(how & Access)) { if (int e = resize(0)) return e; how &= ~static_cast<uint32_t>(Empty); }
    return (fd = qv::open(whole(path_).c_str(), flags(how))) < 0 ? error() : 0;
}

int Place::create(const Place &in, const std::string &name, uint32_t how, uint32_t, int &fd)
{
    if (!usableName(name)) return 22;
    if (int e = folder(in.path_)) return e;
    std::string p = in.path_ + "/" + name;
    struct stat s;
    // Emptying a file through Windows would also change what it is; so it is opened first.
    fd = qv::open(p.c_str(), (flags(how & ~static_cast<uint32_t>(Empty)) & ~O_PARALLEL) | O_CREAT | (how & Alone ? O_EXCL : 0));
    if (fd < 0) return error();
    if ((how & Empty && how & Access && ftruncate(fd, 0)) || fstat(fd, &s)) return error();
    path_ = p;
    return 0;
}

int Place::makeFolder(const std::string &name, uint32_t, struct stat &s) const
{
    if (!usableName(name)) return 22;
    if (int e = folder(path_)) return e;
    std::string p = path_ + "/" + name;
    return mkdir(p.c_str(), 0755) || lstat(p.c_str(), &s) ? error() : 0;
}

int Place::remove(const std::string &name, bool dir) const
{
    if (!usableName(name)) return 2;
    if (int e = folder(path_)) return e;
    std::string p = path_ + "/" + name;
    return (dir ? rmdir(p.c_str()) : unlink(p.c_str())) ? error() : 0;
}

int Place::rename(const std::string &name, const Place &to, const std::string &as) const
{
    if (!usableName(name)) return 2;
    if (!usableName(as)) return 22;
    if (int e = folder(path_)) return e;
    if (int e = folder(to.path_)) return e;
    return qv::rename((path_ + "/" + name).c_str(), (to.path_ + "/" + as).c_str()) ? error() : 0;
}

int Place::list(int, uint64_t off, const std::function<bool(uint64_t, uint8_t, uint64_t, const char *)> &each) const
{
    std::lock_guard g(m_);
    if (!off) {
        names_.clear();
        DIR *d = opendir(whole(path_).c_str());
        if (!d) return error();
        while (dirent *e = readdir(d)) names_.emplace_back(e->d_name, e->d_type);
        closedir(d);
    }
    for (size_t i = off; i < names_.size(); i++)
        if (!each(i + 1, names_[i].second, i + 1, names_[i].first.c_str())) break;
    return 0;
}

int64_t Place::read(int fd, const iovec *v, int n, uint64_t at) { return preadv2(fd, v, n, static_cast<int64_t>(at), 0); }
int64_t Place::write(int fd, const iovec *v, int n, uint64_t at) { return pwritev(fd, v, n, static_cast<int64_t>(at)); }

} // namespace qv
