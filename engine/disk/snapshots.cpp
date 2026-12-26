#include "snapshots.h"
#include "../os.h"
#include "../state.h"
#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <utility>
#include <zlib.h>

namespace qv {
namespace {

constexpr uint64_t kPage = 4096, kRoom = 512ull << 20;       // kRoom: never fill the PC's disk further than this
constexpr size_t kMost = 128;                          // clusters in one record
constexpr int64_t kSecond = 1000000000;

std::string sysErr(const std::string &what) { return what + ": " + strerror(errno); }
uint32_t sum(const void *p, size_t n) { return static_cast<uint32_t>(crc32_z(crc32_z(0, nullptr, 0), static_cast<const Bytef *>(p), n)); }

bool syncFolder(const std::string &dir)
{
    int fd = qv::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    bool ok = !fsync(fd);
    close(fd);
    return ok;
}

bool blank(const char *p, size_t n) { return !n || (!*p && !memcmp(p, p + 1, n - 1)); }

uint64_t takes(const std::string &path)
{
    struct stat s{};
    return stat(path.c_str(), &s) ? 0 : static_cast<uint64_t>(s.st_blocks) * 512;
}

std::string oldFile(const std::string &folder, int id) { return folder + "/" + std::to_string(id) + ".old"; }

} // namespace

// The list of snapshots, a text file. `disk` is how the disk file looked when QuinVM was last done with it.
struct SnapDisk::Index {
    struct { uint64_t inode = 0, size = 0; int64_t changed = 0; } disk;
    bool open = false, suspended = false;
    int reverting = 0;
    std::vector<Snapshot> all;

    static std::string file(const std::string &folder) { return folder + "/index"; }

    bool load(const std::string &folder)
    {
        std::ifstream f(file(folder));
        if (!f) return false;
        std::string line, key, eq;
        while (std::getline(f, line)) {
            std::istringstream s(line);
            if (!(s >> key >> eq) || eq != "=") continue;
            if (key == "disk") s >> disk.inode >> disk.size >> disk.changed;
            else if (key == "open") s >> open;
            else if (key == "suspended") s >> suspended;
            else if (key == "reverting") s >> reverting;
            else if (key == "snapshot") {
                Snapshot n;
                std::string how;
                if (!(s >> n.id >> n.time >> how >> n.kept) || n.id < 1) continue;
                std::getline(s >> std::ws, n.name);
                n.memory = how.find('m') != std::string::npos;
                n.lost = how.find('l') != std::string::npos;
                n.stage = how.find('w') != std::string::npos ? Snapshot::Whole : how.find('d') != std::string::npos ? Snapshot::Deleting : Snapshot::Making;
                all.push_back(n);
            }
        }
        return true;
    }

    std::string text() const
    {
        std::ostringstream o;
        o << "disk = " << disk.inode << " " << disk.size << " " << disk.changed << "\nopen = " << open << "\nsuspended = " << suspended << "\nreverting = " << reverting << "\n";
        for (auto &s : all)
            o << "snapshot = " << s.id << " " << s.time << " " << (s.stage == Snapshot::Whole ? "w" : s.stage == Snapshot::Deleting ? "d" : "-") << (s.memory ? "m" : "") << (s.lost ? "l" : "") << " " << s.kept << " " << s.name << "\n";
        return o.str();
    }

    // The disk has to be as QuinVM left it. After a crash it may be a little newer than the last note about it.
    bool fits(const Index &now) const
    {
        return now.disk.inode == disk.inode && now.disk.size == disk.size &&
               (now.disk.changed == disk.changed || (open && now.disk.changed < disk.changed + 30 * kSecond));
    }

    bool write(const std::string &folder, std::string &err) const
    {
        std::string t = text(), at = file(folder), fresh = at + ".new";
        int fd = qv::open(fresh.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        bool ok = fd >= 0 && qv::write(fd, t.data(), t.size()) == static_cast<ssize_t>(t.size()) && !fsync(fd);
        int e = errno;
        if (fd >= 0) close(fd);
        errno = e;
        ok = ok && !qv::rename(fresh.c_str(), at.c_str()) && syncFolder(folder);
        if (!ok) err = sysErr(at);
        return ok;
    }

    bool look(const std::string &path)
    {
        struct stat s{};
        if (stat(path.c_str(), &s)) return false;
        disk.inode = s.st_ino;
        disk.size = static_cast<uint64_t>(s.st_size);
        disk.changed = s.st_mtim.tv_sec * kSecond + s.st_mtim.tv_nsec;
        return true;
    }
};

// What a snapshot has put away: records of a page that names the clusters, and after it their contents. The last record may
// be cut off by a crash; then the change it was made for never happened either.
struct SnapDisk::Log {
    struct Head { char magic[8]; uint64_t size; uint32_t cluster, sum; };
    struct Entry { uint64_t cluster; uint32_t sum, blank; };
    struct Record { uint32_t magic, count; Entry e[kMost]; uint32_t sum; };
    static_assert(sizeof(Record) <= kPage);
    static constexpr uint32_t kRecord = 0x51524543;
    static constexpr char kMagic[9] = "QUINOLD1";
    struct Place { uint64_t at = 0; uint32_t sum = 0; };             // at: 0 not here, 1 all zeros

    int fd = -1;
    uint64_t size = 0, end = kPage;
    std::vector<Place> where;
    ~Log() { if (fd >= 0) close(fd); }

    uint64_t length(uint64_t c) const { return std::min(kCluster, size - c * kCluster); }

    static std::unique_ptr<Log> create(const std::string &path, uint64_t size, std::string &err)
    {
        auto l = std::make_unique<Log>();
        l->size = size;
        l->where.resize((size + kCluster - 1) / kCluster);
        l->fd = qv::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC | O_PARALLEL, 0600);
        char page[kPage] = {};
        Head h{};
        memcpy(h.magic, kMagic, 8);
        h.size = size;
        h.cluster = kCluster;
        h.sum = qv::sum(&h, offsetof(Head, sum));
        memcpy(page, &h, sizeof h);
        if (l->fd < 0 || pwrite(l->fd, page, kPage, 0) != static_cast<ssize_t>(kPage) || fsync(l->fd)) { err = sysErr(path); return nullptr; }
        return l;
    }

    static std::unique_ptr<Log> open(const std::string &path, uint64_t size, uint64_t kept, std::string &err)
    {
        auto l = std::make_unique<Log>();
        l->size = size;
        l->where.resize((size + kCluster - 1) / kCluster);
        l->fd = qv::open(path.c_str(), O_RDWR | O_CLOEXEC | O_PARALLEL);
        Head h{};
        struct stat st{};
        if (l->fd < 0 || fstat(l->fd, &st)) { err = sysErr(path); return nullptr; }
        if (pread(l->fd, &h, sizeof h, 0) != sizeof h || memcmp(h.magic, kMagic, 8) || h.sum != qv::sum(&h, offsetof(Head, sum)) || h.cluster != kCluster || h.size != size) {
            err = "What the snapshot has put away is damaged";
            return nullptr;
        }
        auto all = static_cast<uint64_t>(st.st_size);
        std::vector<std::pair<uint64_t, Record>> last; // only these may have been under way when it stopped
        while (l->end + kPage <= all) {
            Record r{};
            if (pread(l->fd, &r, sizeof r, static_cast<off_t>(l->end)) != sizeof r || r.magic != kRecord || !r.count || r.count > kMost || r.sum != qv::sum(&r, offsetof(Record, sum))) break;
            uint64_t next = l->end + kPage;
            bool ok = true;
            for (uint32_t i = 0; ok && i < r.count; i++) { ok = r.e[i].cluster < l->where.size(); if (ok && !r.e[i].blank) next += kCluster; }
            if (!ok || next > all) break;
            if (last.size() == 32) { l->note(last[0].first, last[0].second); last.erase(last.begin()); }
            last.push_back({l->end, r});
            l->end = next;
        }
        std::vector<char> b(kCluster);
        for (auto &[at, r] : last) {
            uint64_t p = at + kPage;
            bool ok = true;
            for (uint32_t i = 0; ok && i < r.count; i++) if (!r.e[i].blank) { ok = l->fetch({p, r.e[i].sum}, r.e[i].cluster, b.data()); p += kCluster; }
            if (!ok) { l->end = at; break; }
            l->note(at, r);
        }
        if (l->end < kept) { err = "What the snapshot has put away is damaged"; return nullptr; }
        if (l->end < all && ftruncate(l->fd, static_cast<off_t>(l->end))) { err = sysErr(path); return nullptr; }
        return l;
    }

    void note(uint64_t at, const Record &r)
    {
        at += kPage;
        for (uint32_t i = 0; i < r.count; i++) {
            Place &p = where[r.e[i].cluster];
            if (!p.at) p = {r.e[i].blank ? 1 : at, r.e[i].sum};
            if (!r.e[i].blank) at += kCluster;
        }
    }

    bool fetch(Place p, uint64_t c, char *to) const
    {
        uint64_t n = length(c);
        if (p.at == 1) { memset(to, 0, n); return true; }
        for (uint64_t k = 0; k < n;) {
            ssize_t r = pread(fd, to + k, n - k, static_cast<off_t>(p.at + k));
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return false;
            k += static_cast<uint64_t>(r);
        }
        return qv::sum(to, n) == p.sum;
    }

    // At most kMost; data[i]: the cluster's contents, length(c) bytes.
    bool append(const std::vector<uint64_t> &c, const std::vector<const char *> &data)
    {
        std::vector<char> page(kPage);
        Record r{};
        r.magic = kRecord;
        r.count = static_cast<uint32_t>(c.size());
        IoVec v{{page.data(), kPage}};
        static const std::vector<char> zero(kCluster);
        for (size_t i = 0; i < c.size(); i++) {
            size_t n = length(c[i]);
            r.e[i] = {c[i], qv::sum(data[i], n), blank(data[i], n)};
            if (r.e[i].blank) continue;
            v.push_back({const_cast<char *>(data[i]), n});
            if (n < kCluster) v.push_back({const_cast<char *>(zero.data()), kCluster - n});
        }
        r.sum = qv::sum(&r, offsetof(Record, sum));
        memcpy(page.data(), &r, sizeof r);
        if (int e = pwritevAll(fd, v, end)) { errno = -e; return false; }
        note(end, r);
        end += iovLen(v);
        return true;
    }
};

// ── opening and closing ─────────────────────────────────────────────────────

std::unique_ptr<SnapDisk> SnapDisk::open(const std::string &path, const std::string &folder, std::string &err)
{
    std::unique_ptr<SnapDisk> d(new SnapDisk);
    if (!(d->base_ = Disk::open(path, true, err))) return nullptr;
    d->path_ = path;
    d->folder_ = folder;
    Index was, now;
    if (!was.load(folder)) return d;
    now.look(path);
    bool same = was.fits(now);
    d->all_ = was.all;
    d->reverting_ = was.reverting;
    d->suspended_ = was.suspended && !was.open;
    if (!same) {
        for (auto &s : d->all_) s.lost = true;
        d->reverting_ = 0;
        if (d->suspended_) {
            d->sealed_ = true;                         // nothing is noted down: the next try has to find the same
            err = "The disk was changed by another program after this machine was put away, so it cannot go on where it was";
            return nullptr;
        }
    }
    if (!d->suspended_) dropState(suspendedFile(folder));
    if (d->all_.empty() && !d->suspended_) { unlink(Index::file(folder).c_str()); rmdir(folder.c_str()); return d; }
    if (!d->activate(err)) {
        for (auto &s : d->all_) s.lost = true;
        d->reverting_ = 0;
        err.clear();
    }
    if (!d->suspended_ && !d->save(err)) { d->sealed_ = true; return nullptr; }
    std::vector<int> unfinished;
    for (auto &s : d->all_) if (s.stage != Snapshot::Whole) unfinished.push_back(s.id);
    if (d->reverting_ && !d->revert(d->reverting_, err)) return nullptr;
    for (int id : unfinished) if (!d->remove(id, err)) return nullptr;
    return d;
}

SnapDisk::~SnapDisk()
{
    std::string err;
    if (!base_ || sealed_) return;
    base_->flush();
    if (!all_.empty() || suspended_) save(err, true);
}

bool SnapDisk::save(std::string &err, bool closed)
{
    Index x;
    x.all = all_;
    x.open = !closed && !suspended_;
    x.suspended = suspended_;
    x.reverting = reverting_;
    if (!x.look(path_)) { err = sysErr(path_); return false; }
    if (mkdir(folder_.c_str(), 0700) && errno != EEXIST) { err = sysErr(folder_); return false; }
    return x.write(folder_, err);
}

bool SnapDisk::moved(const std::string &from, const std::string &to, const std::string &folder, std::string &err)
{
    Index was, now;
    if (!was.load(folder) || !now.look(from) || !was.fits(now)) return true;       // none, or they were lost before
    if (!was.look(to)) { err = sysErr(to); return false; }
    return was.write(folder, err);
}

bool SnapDisk::activate(std::string &err)
{
    log_.reset();
    std::vector<std::atomic<uint8_t>> none;
    done_.swap(none);
    if (all_.empty() || all_.back().lost) return true;
    if (!(log_ = Log::open(oldFile(folder_, all_.back().id), size(), all_.back().kept, err))) return false;
    std::vector<std::atomic<uint8_t>> d(log_->where.size());
    for (size_t i = 0; i < d.size(); i++) d[i] = log_->where[i].at != 0;
    done_.swap(d);
    return true;
}

void SnapDisk::tick()
{
    if (full_.exchange(false)) {
        std::unique_lock g(ops_);
        log_.reset();
        // What they put away is not complete, so it is of no use to anyone, and the room is needed.
        for (auto &s : all_) if (s.lost) { unlink(oldFile(folder_, s.id).c_str()); dropState(stateFile(folder_, s.id)); }
    }
    base_->flush();
    std::shared_lock g(ops_);
    std::lock_guard k(m_);
    std::string err;
    if (!all_.empty()) save(err);
}

// ── the guest's writes ──────────────────────────────────────────────────────

int SnapDisk::write(uint64_t off, const IoVec &v)
{
    std::shared_lock g(ops_);
    uint64_t n = iovLen(v);
    if (log_ && n && off < size() && n <= size() - off) {
        std::vector<uint64_t> c;
        for (uint64_t i = off / kCluster; i <= (off + n - 1) / kCluster; i++) if (done_[i].load(std::memory_order_acquire) != 1) c.push_back(i);
        for (size_t i = 0; i < c.size(); i += kMost) if (!keep({c.begin() + static_cast<ptrdiff_t>(i), c.begin() + static_cast<ptrdiff_t>(std::min(c.size(), i + kMost))})) break;
    }
    return base_->write(off, v);
}

// Puts away what is on the disk now, for those not put away yet. When this returns it is safe from a power cut.
bool SnapDisk::keep(const std::vector<uint64_t> &want)
{
    std::unique_lock g(m_);
    std::vector<uint64_t> mine;
    for (uint64_t c : want) if (!done_[c]) { done_[c] = 2; mine.push_back(c); }
    auto finish = [&] { for (uint64_t c : mine) done_[c].store(1, std::memory_order_release); cv_.notify_all(); };
    if (!mine.empty() && all_.back().lost) finish();
    else if (!mine.empty()) {
        std::vector<char> b(mine.size() * kCluster);
        std::vector<const char *> data;
        int e = 0;
        for (size_t i = 0; i < mine.size() && !e; i++) {
            data.push_back(&b[i * kCluster]);
            e = base_->readBuf(mine[i] * kCluster, &b[i * kCluster], log_->length(mine[i]));
        }
        struct statvfs s{};
        if (!e && !fstatvfs(log_->fd, &s) && static_cast<uint64_t>(s.f_bavail) * s.f_frsize < kRoom + b.size()) e = -ENOSPC;
        if (!e && !log_->append(mine, data)) e = -errno;
        if (e) { giveUp(e == -ENOSPC ? "the disk of this PC is almost full" : strerror(-e)); finish(); return false; }
        uint64_t my = ++appended_, end = log_->end;
        g.unlock();
        bool ok = true;
        {
            std::lock_guard k(sync_);                  // one of several that wait does it for all
            if (synced_ < my) { uint64_t upTo = appended_; ok = !fdatasync(log_->fd); if (ok) synced_ = upTo; }
        }
        g.lock();
        if (!ok) giveUp(strerror(errno));
        else all_.back().kept = std::max(all_.back().kept, end);
        finish();
    }
    cv_.wait(g, [&] { return std::all_of(want.begin(), want.end(), [this](uint64_t c) { return done_[c] == 1; }); });
    return !all_.back().lost;
}

// The guest goes on, which matters more than the snapshots.
void SnapDisk::giveUp(const std::string &why)          // m_ held
{
    if (all_.back().lost) return;
    for (auto &s : all_) s.lost = true;
    full_ = true;
    std::string err;
    save(err);
    if (say) say("the snapshots could not be kept: " + why);
}

// ── what the user does ──────────────────────────────────────────────────────

int SnapDisk::find(int id) const
{
    for (size_t i = 0; i < all_.size(); i++) if (all_[i].id == id) return static_cast<int>(i);
    return -1;
}

static void measure(const std::string &folder, std::vector<Snapshot> &all)
{
    for (auto &s : all) s.bytes = takes(SnapDisk::stateFile(folder, s.id)) + takes(oldFile(folder, s.id)) + takes(SnapDisk::picture(folder, s.id));
}

std::vector<Snapshot> SnapDisk::list()
{
    std::shared_lock g(ops_);
    std::vector<Snapshot> r;
    { std::lock_guard k(m_); r = all_; }
    measure(folder_, r);
    return r;
}

static std::string clean(std::string n)
{
    std::replace_if(n.begin(), n.end(), [](char c) { return static_cast<unsigned char>(c) < 32; }, ' ');
    n.erase(0, n.find_first_not_of(' '));
    if (n.size() > 80) { n.resize(80); while (!n.empty() && (n.back() & 0xC0) == 0x80) n.pop_back(); if (!n.empty() && (n.back() & 0x80)) n.pop_back(); }
    return n;
}

bool SnapDisk::begin(const std::string &name, Snapshot &made, std::string &err)
{
    std::unique_lock g(ops_);
    if (suspended_) { err = "The machine was put away while it ran. Start it first"; return false; }
    Snapshot s;
    for (auto &x : all_) s.id = std::max(s.id, x.id);
    s.id++;
    s.time = time(nullptr);
    s.name = clean(name);
    s.stage = Snapshot::Making;
    s.kept = kPage;
    struct statvfs v{};
    if (mkdir(folder_.c_str(), 0700) && errno != EEXIST) { err = sysErr(folder_); return false; }
    if (!statvfs(folder_.c_str(), &v) && static_cast<uint64_t>(v.f_bavail) * v.f_frsize < kRoom * 2) { err = "This PC's disk is almost full. A snapshot needs at least 1 GB free"; return false; }
    if (base_->flush()) { err = "The disk could not be written"; return false; }
    if (!Log::create(oldFile(folder_, s.id), size(), err)) return false;
    all_.push_back(s);
    if (!activate(err) || !save(err)) {
        all_.pop_back();
        unlink(oldFile(folder_, s.id).c_str());
        std::string x;
        if (!activate(x)) for (auto &o : all_) o.lost = true;
        return false;
    }
    made = s;
    return true;
}

bool SnapDisk::finish(int id, bool memory, std::string &err)
{
    std::unique_lock g(ops_);
    int i = find(id);
    if (i < 0) { err = "There is no such snapshot"; return false; }
    auto &s = all_[static_cast<size_t>(i)];
    s.memory = memory;
    s.stage = Snapshot::Whole;
    return save(err);
}

std::vector<std::unique_ptr<SnapDisk::Log>> SnapDisk::logs(int from, std::string &err)
{
    std::vector<std::unique_ptr<Log>> r;
    for (size_t i = static_cast<size_t>(from); i < all_.size(); i++) {
        auto l = Log::open(oldFile(folder_, all_[i].id), size(), all_[i].kept, err);
        if (!l) return {};
        r.push_back(std::move(l));
    }
    return r;
}

bool SnapDisk::revert(int id, std::string &err)
{
    std::unique_lock g(ops_);
    int i = find(id);
    if (i < 0) { err = "There is no such snapshot"; return false; }
    if (all_[static_cast<size_t>(i)].lost) { err = "The disk was changed outside QuinVM after this snapshot, so it does not fit any more"; return false; }
    auto from = logs(i, err);
    if (from.empty()) return false;
    // A cluster as it was then: in the first snapshot from there on that has put it away; otherwise it is still on the disk.
    std::vector<std::pair<uint64_t, Log *>> todo;
    for (uint64_t c = 0; c < from[0]->where.size(); c++)
        for (auto &l : from) if (l->where[c].at) { todo.push_back({c, l.get()}); break; }
    std::vector<char> b(kMost * kCluster);
    for (auto &[c, l] : todo) if (!l->fetch(l->where[c], c, b.data())) { err = "The snapshot is damaged. The disk was left as it is"; return false; }
    bool slept = std::exchange(suspended_, false);     // what was put away goes on from a disk that is about to change
    reverting_ = id;                                   // cut off from here on, it is done again at the next start
    if (!save(err)) { reverting_ = 0; suspended_ = slept; return false; }
    if (slept) dropState(suspendedFile(folder_));
    for (size_t k = 0; k < todo.size(); k += kMost) {
        size_t n = std::min(todo.size() - k, kMost);
        std::vector<uint64_t> cs;
        bool ok = true;
        for (size_t j = 0; j < n; j++) {
            auto [c, l] = todo[k + j];
            cs.push_back(c);
            ok = ok && l->fetch(l->where[c], c, &b[j * kCluster]);
        }
        if (!ok || !keep(cs)) { err = ok ? "The disk of this PC is too full to go back" : "The snapshot is damaged"; return false; }
        for (size_t j = 0; j < n; j++)
            if (base_->writeBuf(cs[j] * kCluster, &b[j * kCluster], log_->length(cs[j]))) { err = "The disk could not be written"; return false; }
    }
    if (base_->flush()) { err = "The disk could not be written"; return false; }
    if (static_cast<size_t>(i) + 1 == all_.size()) {   // the disk is that snapshot now: nothing needs to be put away for it
        std::string x, file = oldFile(folder_, id);
        uint64_t had = std::exchange(all_.back().kept, kPage);        // noted first: a longer file is no harm
        if (!save(x)) all_.back().kept = had;
        else {
            bool fresh = Log::create(file + ".new", size(), x) != nullptr;
            from.clear();
            log_.reset();                              // none is open now: Windows does not always replace an open file
            if (fresh && !qv::rename((file + ".new").c_str(), file.c_str())) syncFolder(folder_);
            else { unlink((file + ".new").c_str()); all_.back().kept = had; }      // what it holds is still right
            if (!activate(err)) return false;
        }
    }
    reverting_ = 0;
    return save(err);
}

bool SnapDisk::remove(int id, std::string &err)
{
    std::unique_lock g(ops_);
    int i = find(id);
    if (i < 0) { err = "There is no such snapshot"; return false; }
    auto at = static_cast<size_t>(i);
    all_[at].stage = Snapshot::Deleting;
    if (!save(err)) return false;
    // What it has put away, the one before it may need: that one takes over what it has not put away itself.
    if (i > 0 && !all_[at].lost && !all_[at - 1].lost) {
        auto from = Log::open(oldFile(folder_, id), size(), all_[at].kept, err), to = from ? Log::open(oldFile(folder_, all_[at - 1].id), size(), all_[at - 1].kept, err) : nullptr;
        if (!to) return false;
        std::vector<uint64_t> cs;
        std::vector<char> b(kMost * kCluster);
        std::vector<const char *> data;
        auto put = [&] {
            struct statvfs s{};
            bool room = fstatvfs(to->fd, &s) || static_cast<uint64_t>(s.f_bavail) * s.f_frsize > b.size() + (64 << 20);
            if (!cs.empty() && (!room || !to->append(cs, data))) { err = room ? sysErr("The snapshot before it") : "This PC's disk is too full to delete it: what it holds is part of the one before. Delete the oldest first"; return false; }
            cs.clear();
            data.clear();
            return true;
        };
        for (uint64_t c = 0; c < from->where.size(); c++) {
            if (!from->where[c].at || to->where[c].at) continue;
            char *p = &b[cs.size() * kCluster];
            if (!from->fetch(from->where[c], c, p)) { err = "The snapshot is damaged"; return false; }
            cs.push_back(c);
            data.push_back(p);
            if (cs.size() == kMost && !put()) return false;
        }
        if (!put()) return false;
        if (fsync(to->fd)) { err = sysErr("The snapshot before it"); return false; }
        all_[at - 1].kept = to->end;
    }
    bool newest = at + 1 == all_.size();
    all_.erase(all_.begin() + i);
    if (newest && !activate(err)) { for (auto &s : all_) s.lost = true; log_.reset(); }
    if (all_.empty()) unlink(Index::file(folder_).c_str());
    else if (!save(err)) return false;
    for (auto &f : {oldFile(folder_, id), picture(folder_, id)}) unlink(f.c_str());
    dropState(stateFile(folder_, id));
    if (all_.empty()) rmdir(folder_.c_str());
    return true;
}

bool SnapDisk::suspend(std::string &err)
{
    std::unique_lock g(ops_);
    if (base_->flush()) { err = "The disk could not be written"; return false; }
    suspended_ = true;
    if (!save(err, true)) { suspended_ = false; return false; }
    sealed_ = true;
    return true;
}

bool SnapDisk::wake(std::string &err)
{
    std::unique_lock g(ops_);
    suspended_ = false;
    if (!save(err)) return false;
    dropState(suspendedFile(folder_));
    if (all_.empty()) { unlink(Index::file(folder_).c_str()); rmdir(folder_.c_str()); }
    return true;
}

// ── from outside ────────────────────────────────────────────────────────────

std::vector<Snapshot> SnapDisk::read(const std::string &folder)
{
    Index x;
    x.load(folder);
    std::erase_if(x.all, [](auto &s) { return s.stage != Snapshot::Whole; });
    measure(folder, x.all);
    return x.all;
}

bool SnapDisk::isSuspended(const std::string &folder)
{
    Index x;
    return x.load(folder) && x.suspended && !x.open;
}

void SnapDisk::dropSuspended(const std::string &folder)
{
    Index x;
    dropState(suspendedFile(folder));
    if (!x.load(folder) || !x.suspended) return;
    x.suspended = false;
    std::string file = Index::file(folder);
    { std::ofstream(file + ".new") << x.text(); }
    qv::rename((file + ".new").c_str(), file.c_str());
}

uint64_t SnapDisk::bytes(const std::string &folder)
{
    uint64_t n = 0;
    if (DIR *d = opendir(folder.c_str())) {
        while (dirent *e = readdir(d)) if (e->d_name[0] != '.') n += takes(folder + "/" + e->d_name);
        closedir(d);
    }
    return n;
}

void SnapDisk::removeAll(const std::string &folder)
{
    Index x;
    x.load(folder);
    for (auto &s : x.all) { for (auto &f : {oldFile(folder, s.id), picture(folder, s.id)}) unlink(f.c_str()); dropState(stateFile(folder, s.id)); }
    dropState(suspendedFile(folder));
    unlink(Index::file(folder).c_str());
    unlink((Index::file(folder) + ".new").c_str());
    rmdir(folder.c_str());
}

} // namespace qv
