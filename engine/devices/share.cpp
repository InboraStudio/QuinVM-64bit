#include "share.h"
#include "../pc.h"
#include "place.h"
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

namespace qv {
namespace {

enum : uint8_t {
    kError = 7, kStatfs = 8, kOpen = 12, kCreate = 14, kReadlink = 22, kGetattr = 24, kSetattr = 26, kReaddir = 40, kFsync = 50,
    kMkdir = 72, kRenameat = 74, kUnlinkat = 76, kVersion = 100, kAttach = 104, kFlush = 108, kWalk = 110, kRead = 116, kWrite = 118, kClunk = 120,
};
constexpr uint32_t kMaxMessage = 1u << 20;
constexpr size_t kReadHeader = 11, kWriteHeader = 23;  // what comes before the file's own bytes
constexpr const char *kTag = "usb";

bool plain(const std::string &n) { return !n.empty() && n != "." && n != ".." && n.find('/') == std::string::npos && n.find('\0') == std::string::npos; }

// The part of a chain after its first `skip` bytes, at most n long: files are read straight into the guest's memory.
IoVec part(const IoVec &v, size_t skip, size_t n)
{
    IoVec r;
    for (auto &i : v) {
        if (skip >= i.iov_len) { skip -= i.iov_len; continue; }
        size_t k = std::min(n, i.iov_len - skip);
        if (k) r.push_back({static_cast<char *>(i.iov_base) + skip, k});
        n -= k;
        skip = 0;
        if (!n) break;
    }
    return r;
}

} // namespace

struct Share::File {
    Place at;                                          // the thing itself
    std::atomic<int> io{-1};                           // and once opened its contents
    uint32_t how = 0;
    std::mutex opening;
    bool root = false, readOnly = false;
    std::vector<Entry> list;                           // the top folder's, from when it was opened
    ~File() { if (io >= 0) close(io); }
};

struct Share::Message {
    std::vector<uint8_t> b;
    size_t p = 0;
    bool bad = false;
    template <class T> T get() { T v{}; if (b.size() - p < sizeof v) { bad = true; p = b.size(); } else { memcpy(&v, &b[p], sizeof v); p += sizeof v; } return v; }
    std::string str()
    {
        size_t n = get<uint16_t>();
        if (b.size() - p < n) { bad = true; return {}; }
        std::string s(reinterpret_cast<char *>(b.data()) + p, n);
        p += n;
        return s;
    }
    template <class T> void put(T v) { auto *c = reinterpret_cast<uint8_t *>(&v); b.insert(b.end(), c, c + sizeof v); }
    void put(const std::string &s) { put(static_cast<uint16_t>(s.size())); b.insert(b.end(), s.begin(), s.end()); }
};

Share::Share(GuestMemory &mem, std::vector<SharedFolder> folders, bool drives, std::function<void(const std::string &)> say)
    : VirtioDevice(9, 0x01, 0x80, {128}, mem), folders_(std::move(folders)), drives_(drives), say_(std::move(say))
{
    for (int i = 0; i < 4; i++) threads_.emplace_back([this] { nameThread("quin-files"); work(); });
}

Share::~Share()
{
    { std::lock_guard g(q_); quit_ = true; }
    cv_.notify_all();
    for (auto &t : threads_) t.join();
}

void Share::tell(const File &f, const char *what)
{
    std::string why = Place::why();                    // first: anything else could change it
    if (say_ && told_++ < 50) say_("the shared file " + f.at.path() + " could not be " + what + ": " + why);
}

uint8_t Share::configRead(uint32_t off)
{
    size_t n = strlen(kTag);
    return off == 0 ? static_cast<uint8_t>(n) : off >= 2 && off < 2 + n ? static_cast<uint8_t>(kTag[off - 2]) : 0;
}

void Share::notify(int)
{
    std::lock_guard g(q_);
    Chain c;
    while (queues_[0].pop(mem_, c)) { jobs_.push_back({std::move(c), generation_}); cv_.notify_one(); }
}

void Share::onReset()
{
    std::lock_guard g(q_);
    jobs_.clear();
    generation_++;                                     // answers still being worked out have nowhere to go
    std::lock_guard k(f_);
    fids_.clear();
}

void Share::work()
{
    std::unique_lock g(q_);
    for (;;) {
        cv_.wait(g, [this] { return quit_ || !jobs_.empty(); });
        if (quit_) return;
        Job j = std::move(jobs_.front());
        jobs_.pop_front();
        busy_++;
        g.unlock();
        uint32_t n = answer(j.c);
        g.lock();
        if (j.generation == generation_) queues_[0].push(mem_, j.c.head, n);
        if (!--busy_ && jobs_.empty()) idle_.notify_all();
    }
}

uint32_t Share::answer(Chain &c)
{
    struct { uint32_t size; uint8_t type; uint16_t tag; } __attribute__((packed)) h;
    size_t have = 0;
    for (auto &i : c.out) have += i.iov_len;
    if (copyOut(c.out, &h, sizeof h) != sizeof h || h.size < sizeof h || h.size > have || h.size > kMaxMessage + kWriteHeader) return 0;
    Message in, out;
    in.b.resize(h.type == kWrite ? std::min<size_t>(h.size, kWriteHeader) : h.size);
    copyOut(c.out, in.b.data(), in.b.size());
    in.p = sizeof h;
    out.b.resize(sizeof h);
    size_t moved = 0;                                  // put into the guest's memory already
    int e = handle(h.type, in, out, c, moved);
    if (!e && in.bad) e = EINVAL;
    if (e) { out.b.resize(sizeof h); out.put(static_cast<uint32_t>(e)); moved = 0; }
    h.type = static_cast<uint8_t>(e ? kError : h.type + 1);
    h.size = static_cast<uint32_t>(out.b.size() + moved);
    memcpy(out.b.data(), &h, sizeof h);
    size_t n = copyIn(c.in, out.b.data(), out.b.size());
    return static_cast<uint32_t>(n + moved);
}

// What /media holds: chosen folders first, then the PC's drives, each name once.
std::vector<Share::Entry> Share::top() const
{
    std::vector<Entry> r;
    auto add = [&](const std::string &name, const std::string &path, bool ro) {
        if (!plain(name)) return;
        for (auto &e : r) if (e.name == name) return;
        r.push_back({name, path, ro});
    };
    for (auto &f : folders_) add(f.name, f.path, f.readOnly);
    int64_t changed;
    if (drives_) for (auto &d : pcDrives(changed)) add(d.name, d.path, false);
    return r;
}

Share::FilePtr Share::find(uint32_t fid)
{
    std::lock_guard g(f_);
    auto i = fids_.find(fid);
    return i == fids_.end() ? nullptr : i->second;
}

int Share::step(const File &from, const std::string &name, FilePtr &to)
{
    if (!plain(name)) return ENOENT;
    auto f = std::make_shared<File>();
    if (from.root) {
        for (auto &e : top())
            if (e.name == name) { f->at.top(e.path); f->readOnly = e.readOnly; break; }
        if (!f->at.there()) return ENOENT;
    } else {
        if (int e = f->at.enter(from.at, name)) return e;
        f->readOnly = from.readOnly;
    }
    to = std::move(f);
    return 0;
}

void Share::qid(Message &out, const struct stat &st)
{
    uint64_t disk;
    { std::lock_guard g(f_); disk = disks_.try_emplace(st.st_dev, disks_.size() + 1).first->second; }
    out.put(static_cast<uint8_t>(S_ISDIR(st.st_mode) ? 0x80 : S_ISLNK(st.st_mode) ? 0x02 : 0));
    out.put(static_cast<uint32_t>(st.st_mtim.tv_sec));
    out.put(static_cast<uint64_t>(st.st_ino) ^ disk << 48);
}

int Share::handle(uint8_t type, Message &in, Message &out, Chain &c, size_t &moved)
{
    // The top folder is not a real one.
    auto stat = [this](const File &f, struct stat &st) -> int {
        if (!f.root) return f.at.look(st);
        st = {};
        st.st_mode = S_IFDIR | 0755;
        st.st_nlink = 2;
        st.st_blksize = 4096;
        int64_t changed = 0;
        if (drives_) pcDrives(changed);
        st.st_mtim.tv_sec = static_cast<time_t>(changed);
        return 0;
    };
    auto set = [this](uint32_t fid, FilePtr f) { std::lock_guard g(f_); std::swap(fids_[fid], f); };

    if (type == kVersion) {
        uint32_t size = in.get<uint32_t>();
        std::string v = in.str();
        if (in.bad || size < 4096) return EINVAL;
        { std::lock_guard g(f_); fids_.clear(); }
        out.put(std::min(size, kMaxMessage));
        out.put(std::string(v == "9P2000.L" ? "9P2000.L" : "unknown"));
        return 0;
    }
    if (type == kFlush) return 0;
    uint32_t fid = in.get<uint32_t>();
    if (in.bad) return EINVAL;
    struct stat st;
    if (type == kAttach) {
        auto f = std::make_shared<File>();
        f->root = true;
        stat(*f, st);
        set(fid, f);
        qid(out, st);
        return 0;
    }
    FilePtr f = find(fid);
    if (!f) return EBADF;

    switch (type) {
    case kClunk: { std::lock_guard g(f_); fids_.erase(fid); return 0; }
    case kWalk: {
        uint32_t to = in.get<uint32_t>();
        uint16_t n = in.get<uint16_t>(), done = 0;
        if (n > 16) return EINVAL;
        size_t at = out.b.size();
        out.put(done);
        FilePtr now = f;
        for (; done < n; done++) {
            FilePtr next;
            std::string name = in.str();
            if (in.bad) return EINVAL;
            if (int e = step(*now, name, next)) { if (!done) return e; break; }
            if (int e = stat(*next, st)) return e;
            now = next;
            qid(out, st);
        }
        memcpy(&out.b[at], &done, 2);
        if (done < n) return 0;                        // it stopped on the way: the new number stays unused
        if (now == f && to != fid) {                   // no names: a second hold on the same thing
            now = std::make_shared<File>();
            now->root = f->root;
            now->readOnly = f->readOnly;
            if (int e = f->root ? 0 : now->at.again(f->at)) return e;
        }
        set(to, now);
        return 0;
    }
    case kGetattr:
        if (int e = stat(*f, st)) return e;
        out.put<uint64_t>(0x7FF);
        qid(out, st);
        out.put<uint32_t>(st.st_mode); out.put<uint32_t>(st.st_uid); out.put<uint32_t>(st.st_gid);
        for (uint64_t v : {static_cast<uint64_t>(st.st_nlink), static_cast<uint64_t>(st.st_rdev), static_cast<uint64_t>(st.st_size),
                           static_cast<uint64_t>(st.st_blksize), static_cast<uint64_t>(st.st_blocks)}) out.put(v);
        for (auto &t : {st.st_atim, st.st_mtim, st.st_ctim, timespec{}}) { out.put<uint64_t>(static_cast<uint64_t>(t.tv_sec)); out.put<uint64_t>(static_cast<uint64_t>(t.tv_nsec)); }
        out.put<uint64_t>(0); out.put<uint64_t>(0);
        return 0;
    case kStatfs: {
        uint32_t block = 4096;
        uint64_t n[5] = {};
        if (int e = f->root ? 0 : f->at.room(block, n)) return e;
        out.put<uint32_t>(0x01021997); out.put(block);
        for (uint64_t v : n) out.put(v);
        out.put<uint64_t>(0);
        out.put<uint32_t>(255);
        return 0;
    }
    case kReadlink: {
        std::string to;
        if (int e = f->root ? EINVAL : f->at.link(to)) return e;
        out.put(to);
        return 0;
    }
    case kOpen: {
        uint32_t want = in.get<uint32_t>();
        if (int e = stat(*f, st)) return e;
        std::lock_guard g(f->opening);
        if (f->root) { if (want & Place::Access) return EISDIR; f->list = top(); f->list.insert(f->list.begin(), {{".", "", false}, {"..", "", false}}); }
        else {
            if (f->io >= 0) return EBUSY;
            if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return S_ISLNK(st.st_mode) ? 40 /* ELOOP */ : EACCES;     // opening a pipe would wait for ever
            if (f->readOnly && (want & (Place::Access | Place::Empty))) return EROFS;
            int io;
            if (int e = f->at.open(want, io)) { tell(*f, "opened"); return e; }
            f->how = want & Place::Access;
            f->io = io;
        }
        qid(out, st);
        out.put<uint32_t>(0);
        return 0;
    }
    case kRead: {
        uint64_t off = in.get<uint64_t>();
        uint32_t n = in.get<uint32_t>();
        if (f->io < 0) return EBADF;
        IoVec to = part(c.in, kReadHeader, n);
        int64_t r = to.empty() ? 0 : Place::read(f->io, to.data(), static_cast<int>(std::min<size_t>(to.size(), IOV_MAX)), off);
        if (r < 0) { int e = Place::error(); tell(*f, "read"); return e; }
        out.put(static_cast<uint32_t>(r));
        moved = static_cast<size_t>(r);
        return 0;
    }
    case kWrite: {
        uint64_t off = in.get<uint64_t>();
        uint32_t n = in.get<uint32_t>();
        if (f->io < 0) return EBADF;
        size_t have = 0;
        IoVec from = part(c.out, kWriteHeader, n);
        for (auto &i : from) have += i.iov_len;
        if (have != n) return EINVAL;
        int64_t r = from.empty() ? 0 : Place::write(f->io, from.data(), static_cast<int>(std::min<size_t>(from.size(), IOV_MAX)), off);
        if (r < 0) { int e = Place::error(); tell(*f, "written"); return e; }
        out.put(static_cast<uint32_t>(r));
        return 0;
    }
    case kReaddir: {
        uint64_t off = in.get<uint64_t>();
        uint32_t room = std::min(in.get<uint32_t>(), kMaxMessage);
        size_t at = out.b.size();
        out.put<uint32_t>(0);
        auto entry = [&](const struct stat &s, uint64_t next, uint8_t kind, const std::string &name) {
            if (out.b.size() - at - 4 + 24 + name.size() > room) return false;
            qid(out, s);
            out.put(next);
            out.put(kind);
            out.put(name);
            return true;
        };
        if (f->root) {
            for (size_t i = off; i < f->list.size(); i++) {
                Place p;
                if (i < 2 || p.top(f->list[i].path) || p.look(st)) stat(*f, st);
                if (!entry(st, i + 1, DT_DIR, f->list[i].name)) break;
            }
        } else {
            if (f->io < 0) return EBADF;
            struct stat here;
            if (int e = stat(*f, here)) return e;
            int e = f->at.list(f->io, off, [&](uint64_t ino, uint8_t kind, uint64_t next, const char *name) {
                here.st_ino = ino;
                here.st_mode = kind == DT_DIR ? S_IFDIR : kind == DT_LNK ? S_IFLNK : S_IFREG;
                return entry(here, next, kind, name);
            });
            if (e) return e;
        }
        auto n = static_cast<uint32_t>(out.b.size() - at - 4);
        memcpy(&out.b[at], &n, 4);
        return 0;
    }
    case kFsync: return f->io >= 0 && fsync(f->io) ? Place::error() : 0;
    }

    // Everything from here on changes something, and nothing is ever changed in the top folder.
    if (f->root) return EACCES;
    if (f->readOnly) return EROFS;
    switch (type) {
    case kSetattr: {
        uint32_t valid = in.get<uint32_t>();
        in.get<uint32_t>(); in.get<uint32_t>(); in.get<uint32_t>();
        uint64_t size = in.get<uint64_t>();
        if (int e = stat(*f, st)) return e;
        if (in.bad || (valid & 8 && !S_ISREG(st.st_mode))) return EINVAL;
        return valid & 8 ? f->at.resize(size) : 0;     // owners and modes mean nothing on a stick
    }
    case kCreate: {
        std::string name = in.str();
        uint32_t want = in.get<uint32_t>(), mode = in.get<uint32_t>();
        if (in.bad || !plain(name) || f->io >= 0) return EINVAL;
        auto n = std::make_shared<File>();
        int io = -1, e = n->at.create(f->at, name, want, mode, io);
        n->io = io;
        n->how = want & Place::Access;
        if (!e) e = n->at.look(st);
        if (e) return e;
        set(fid, n);
        qid(out, st);
        out.put<uint32_t>(0);
        return 0;
    }
    case kMkdir: {
        std::string name = in.str();
        uint32_t mode = in.get<uint32_t>();
        if (in.bad || !plain(name)) return EINVAL;
        if (int e = f->at.makeFolder(name, mode, st)) return e;
        qid(out, st);
        return 0;
    }
    case kUnlinkat: {
        std::string name = in.str();
        uint32_t flags = in.get<uint32_t>();
        if (in.bad || !plain(name)) return EINVAL;
        return f->at.remove(name, flags & 0x200);
    }
    case kRenameat: {
        std::string from = in.str();
        FilePtr dir = find(in.get<uint32_t>());
        std::string to = in.str();
        if (in.bad || !plain(from) || !plain(to)) return EINVAL;
        if (!dir) return EBADF;
        if (dir->root) return EACCES;
        if (dir->readOnly) return EROFS;
        return f->at.rename(from, dir->at, to);
    }
    }
    return 95;                                         // EOPNOTSUPP, as Linux numbers it
}

void Share::idle()
{
    std::unique_lock g(q_);
    idle_.wait(g, [this] { return jobs_.empty() && !busy_; });
}

void Share::state(Archive &a)
{
    VirtioDevice::state(a);
    std::vector<std::pair<uint64_t, uint64_t>> disks;
    std::vector<std::pair<uint32_t, FilePtr>> all;
    if (!a.loading) {
        std::lock_guard g(f_);
        disks.assign(disks_.begin(), disks_.end());
        all.assign(fids_.begin(), fids_.end());
    }
    size_t n = a.count(disks.size(), 16);
    disks.resize(n);
    for (auto &d : disks) a & d.first & d.second;
    n = a.count(all.size(), 5);
    all.resize(n);
    auto folders = top();
    File root;
    root.root = true;
    for (auto &[fid, f] : all) {
        struct { bool root, open, ro; uint32_t how; } k{};
        std::string name, path;                        // which shared folder, and the way from there
        if (f) {
            k = {f->root, f->root ? !f->list.empty() : f->io >= 0, f->readOnly, 0};
            k.how = f->how;
            std::string at = f->root ? "" : f->at.path();
            for (auto &e : folders)
                if (Place p; !f->root && !p.top(e.path)) {
                    std::string base = p.path();
                    if (at != base && at.rfind(base + "/", 0) != 0) continue;
                    name = e.name;
                    path = at.substr(std::min(at.size(), base.size() + 1));
                    break;
                }
        }
        a & fid & k & name & path;
        if (!a.loading || a.bad) continue;
        f = std::make_shared<File>();                  // stays an empty one when it is not there any more: every use of it fails
        f->readOnly = true;
        if (k.root) {
            f->root = true;
            f->readOnly = k.ro;
            if (k.open) { f->list = folders; f->list.insert(f->list.begin(), {{".", "", false}, {"..", "", false}}); }
            continue;
        }
        FilePtr now, next;
        bool ok = !step(root, name, now);
        for (size_t i = 0; ok && i < path.size();) {   // one step at a time and never through a link, as Quin itself has to
            size_t e = std::min(path.find('/', i), path.size());
            if ((ok = !step(*now, path.substr(i, e - i), next))) now = next;
            i = e + 1;
        }
        if (!ok) continue;
        f = now;
        int io;
        if (k.open && !(f->readOnly && k.how) && !f->at.open(k.how & Place::Access, io)) { f->io = io; f->how = k.how; }
    }
    if (!a.loading || a.bad) return;
    std::lock_guard g(f_);
    disks_ = {disks.begin(), disks.end()};
    fids_ = {all.begin(), all.end()};
}

} // namespace qv
