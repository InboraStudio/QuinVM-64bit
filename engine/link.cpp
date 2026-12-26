#include "link.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace qv {
namespace {

constexpr size_t kRoom = 1 << 20;                      // file data waiting for Quin; the clipboard and the rest may go over it
constexpr size_t kFull = 48 << 20;                     // but never this far: Quin has stopped reading
constexpr int kDepth = 32;

struct Out {                                           // writes a message
    std::string s;
    Out &u32(uint32_t v) { s.append(reinterpret_cast<char *>(&v), 4); return *this; }
    Out &u64(uint64_t v) { s.append(reinterpret_cast<char *>(&v), 8); return *this; }
    Out &text(const std::string &t) { s += t; return *this; }
};

struct In {                                            // reads one, and knows when it was too short
    const char *d;
    size_t n;
    bool ok = true;
    uint32_t u32() { uint32_t v = 0; get(&v, 4); return v; }
    uint64_t u64() { uint64_t v = 0; get(&v, 8); return v; }
    std::string rest() { std::string s(d, n); n = 0; return s; }
private:
    void get(void *v, size_t k) { if (n < k) { ok = false; n = 0; return; } memcpy(v, d, k); d += k; n -= k; }
};

std::string nameOf(std::string p)
{
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    size_t s = p.rfind('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

// What Quin writes about itself ends up on a terminal and in the window.
std::string plain(std::string s, size_t most = 300)
{
    if (s.size() > most) s.resize(most);
    std::replace_if(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 32 || c == 127; }, ' ');
    return s;
}
}

bool safeRelative(const std::string &p)
{
    if (p.empty() || p.size() > 4096 || p[0] == '/' || p.find('\0') != std::string::npos) return false;
    for (size_t i = 0; i <= p.size();) {
        size_t e = std::min(p.find('/', i), p.size());
        std::string part = p.substr(i, e - i);
        if (part.empty() || part == "." || part == "..") return false;
        i = e + 1;
    }
    return true;
}

Link::Link() : worker_([this] { work(); }) {}

Link::~Link()
{
    { std::lock_guard g(m_); quit_ = true; for (auto &j : jobs_) j.second.cancelled = true; }
    cv_.notify_all();
    worker_.join();
    closeGot();
}

void Link::attach(std::function<void()> wake) { std::lock_guard g(wakeM_); wake_ = std::move(wake); }
void Link::ring() { std::lock_guard g(wakeM_); if (wake_) wake_(); }

void Link::reset() { fresh_ = true; forget(); }

void Link::forget()
{
    {
        std::lock_guard g(m_);
        connected_ = false;
        out_.clear();
        outAt_ = 0;
        answer_.clear();
    }
    cv_.notify_all();
}

size_t Link::take(void *to, size_t max)
{
    size_t n;
    {
        std::lock_guard g(m_);
        n = std::min(max, out_.size() - outAt_);
        memcpy(to, out_.data() + outAt_, n);
        outAt_ += n;
        if (outAt_ == out_.size()) { out_.clear(); outAt_ = 0; }
        else if (outAt_ > kRoom) { out_.erase(0, outAt_); outAt_ = 0; }
    }
    if (n) cv_.notify_all();
    return n;
}

void Link::queue(uint32_t type, const std::string &body, bool wait)
{
    {
        std::unique_lock g(m_);
        if (wait) cv_.wait(g, [this] { return quit_ || !connected_ || out_.size() - outAt_ < kRoom; });
        if (!connected_ || out_.size() - outAt_ > kFull) return;
        uint32_t h[3] = {kMagic, type, static_cast<uint32_t>(body.size())};
        out_.append(reinterpret_cast<char *>(h), sizeof h);
        out_ += body;
    }
    ring();
}

void Link::feed(const void *data, size_t n)
{
    if (fresh_.exchange(false)) in_.clear();
    in_.append(static_cast<const char *>(data), n);
    size_t at = 0;
    while (in_.size() - at >= 12) {
        uint32_t h[3];
        memcpy(h, in_.data() + at, 12);
        if (h[0] != kMagic || h[2] > kMaxFrame) { at++; continue; }        // the end of something cut off by a restart
        if (in_.size() - at < 12 + h[2]) break;
        message(h[1], in_.data() + at + 12, h[2]);
        at += 12 + h[2];
    }
    in_.erase(0, at);
}

void Link::message(uint32_t type, const char *d, size_t n)
{
    In in{d, n};
    if (type == Hello) {
        uint32_t version = in.u32();
        if (!in.ok || !version) return;
        uint32_t abilities = in.u32();                 // 0 when it says nothing about them
        forget();                                      // whatever was going on belonged to a Quin that is gone
        clip_.clear();
        clipKind_ = 0;
        closeGot();
        uint32_t w, h;
        { std::lock_guard g(m_); abilities_ = abilities; connected_ = true; w = w_; h = h_; }
        queue(Welcome, Out().u32(kVersion).u32(clipboard_).u32(w).u32(h).s);
        return;
    }
    if (!connected_) return;
    switch (type) {
    case ShutdownReply: {
        uint32_t state = in.u32();
        std::string who = plain(in.rest(), 100);
        if (!in.ok) return;
        std::lock_guard g(m_);
        answer_ = state == 0 ? "going" : state == 1 ? "asking " + who : "kept";
        return;
    }
    case ClipIn: {
        clipKind_ = in.u32();
        clipSize_ = in.u32();
        clip_.clear();
        if (!in.ok || (clipKind_ != Text && clipKind_ != Png) || !clipSize_ || clipSize_ > kMaxClip || !clipboard_) clipKind_ = 0;
        return;
    }
    case ClipInData:
        if (!clipKind_) return;
        clip_.append(d, std::min(n, clipSize_ - clip_.size()));
        if (clip_.size() == clipSize_) { uint32_t k = clipKind_; clipKind_ = 0; if (k == Text) { std::lock_guard g(m_); lastText_ = plain(clip_, 32768); } if (onClip) onClip(k, std::move(clip_)); clip_.clear(); }
        return;
    case PutDone: case GetDone: {
        int id = static_cast<int>(in.u32());
        uint32_t bad = in.u32();
        std::string what = plain(in.rest());
        if (!in.ok) return;
        if (type == GetDone) closeGot();
        {
            std::lock_guard g(m_);
            auto i = jobs_.find(id);
            if (i == jobs_.end() || id != current_ || i->second.get != (type == GetDone)) return;
            Job &j = i->second;
            j.answered = true;
            if (bad) { if (j.p.error.empty()) j.p.error = what.empty() ? "Quin could not do it" : what; }
            else j.p.note = what;
        }
        cv_.notify_all();
        return;
    }
    case GetEntry: gotEntry(d, n); return;
    case GetData: {
        int id = static_cast<int>(in.u32());
        std::unique_lock g(m_);
        auto i = jobs_.find(id);
        if (!in.ok || i == jobs_.end() || id != current_ || !i->second.get || got_ < 0) return;
        i->second.p.bytes += in.n;
        gotLeft_ -= in.n;                              // more than was said: below zero, which is not zero either
        g.unlock();
        while (in.n) {
            ssize_t k = write(got_, in.d, in.n);
            if (k > 0) { in.d += k; in.n -= static_cast<size_t>(k); continue; }
            if (k < 0 && errno == EINTR) continue;
            std::string why = gotPath_ + ": " + strerror(errno);
            closeGot();
            g.lock();
            if (auto j = jobs_.find(id); j != jobs_.end()) j->second.p.error = why;
            return;
        }
        return;
    }
    default: return;                                   // from a newer Quin
    }
}

void Link::state(Archive &a)
{
    std::lock_guard g(m_);
    a.mark("link");
    bool c = connected_;
    uint32_t able = abilities_;
    auto running = jobs_.find(current_);
    int put = running != jobs_.end() && !running->second.get && !running->second.answered ? current_ : 0;
    std::string out = out_.substr(outAt_);
    a & c & able & nextJob_ & put & out & in_ & clipKind_ & clip_;
    uint64_t size = clipSize_;
    a & size;
    if (!a.loading) return;
    a.check(size <= kMaxClip && clip_.size() <= size && nextJob_ > 0);
    if (a.bad) { in_.clear(); clip_.clear(); clipKind_ = 0; nextJob_ = 1; return; }
    fresh_ = false;                                    // what is in in_ belongs to what comes next
    clipSize_ = size;
    out_ = std::move(out);
    outAt_ = 0;
    if (put) {                                         // nobody sends the rest of it any more
        uint32_t m[5] = {kMagic, PutEnd, 8, static_cast<uint32_t>(put), 1};
        out_.append(reinterpret_cast<char *>(m), sizeof m);
    }
    abilities_ = able;
    connected_ = c;
}

void Link::resumed()
{
    uint32_t w, h;
    { std::lock_guard g(m_); w = w_; h = h_; }
    timespec t{};
    clock_gettime(CLOCK_REALTIME, &t);
    queue(Resumed, Out().u64(static_cast<uint64_t>(t.tv_sec) * 1000000000ull + static_cast<uint64_t>(t.tv_nsec)).u32(w).u32(h).s);
}

// ── screen, clipboard, switching off ────────────────────────────────────────

void Link::setScreen(uint32_t w, uint32_t h)
{
    {
        std::lock_guard g(m_);
        if (w == w_ && h == h_) return;
        w_ = w;
        h_ = h;
    }
    if (w && h) queue(Screen, Out().u32(w).u32(h).s);
}

void Link::sendClip(uint32_t kind, const std::string &data)
{
    if (!clipboard_ || data.empty() || data.size() > kMaxClip) return;
    static std::mutex one;                             // two threads must not mix theirs
    std::lock_guard g(one);
    queue(ClipOut, Out().u32(kind).u32(static_cast<uint32_t>(data.size())).s);
    for (size_t i = 0; i < data.size(); i += kMaxFrame) queue(ClipOutData, data.substr(i, kMaxFrame));
}

std::string Link::lastText() { std::lock_guard g(m_); return lastText_; }

bool Link::shutdown(bool restart)
{
    if (!connected_) return false;
    { std::lock_guard g(m_); answer_.clear(); }
    queue(Shutdown, Out().u32(restart).s);
    return true;
}

std::string Link::answer() { std::lock_guard g(m_); return answer_; }

// ── copying ─────────────────────────────────────────────────────────────────

int Link::put(std::vector<std::string> paths, int x, int y, const std::string &folder, std::string &err)
{
    if (!connected_) { err = "This Quin cannot take files. It needs a newer Quin, and it has to be running"; return 0; }
    for (auto &p : paths) if (access(p.c_str(), R_OK)) { err = p + ": " + strerror(errno); return 0; }
    if (paths.empty()) { err = "Which file?"; return 0; }
    std::lock_guard g(m_);
    int id = nextJob_++;
    jobs_[id] = Job{id, false, std::move(paths), folder, x, y, false, false, {}};
    todo_.push_back(id);
    cv_.notify_all();
    return id;
}

int Link::get(const std::string &path, const std::string &to, std::string &err)
{
    if (!connected_) { err = "This Quin cannot give files. It needs a newer Quin, and it has to be running"; return 0; }
    std::string root = to.empty() ? "." : to, name = nameOf(path);
    struct stat st{};
    if (!stat(root.c_str(), &st) && S_ISDIR(st.st_mode)) {
        if (!safeRelative(name) || name == "~") { err = "Say which file"; return 0; }
        root += "/" + name;
    }
    if (!lstat(root.c_str(), &st)) { err = root + " is already there"; return 0; }
    std::lock_guard g(m_);
    int id = nextJob_++;
    jobs_[id] = Job{id, true, {path}, root, 0, 0, false, false, {}};
    todo_.push_back(id);
    cv_.notify_all();
    return id;
}

bool Link::progress(int job, Progress &p)
{
    std::lock_guard g(m_);
    auto i = jobs_.find(job);
    if (i == jobs_.end()) return false;
    p = i->second.p;
    return true;
}

void Link::cancel(int job)
{
    { std::lock_guard g(m_); if (auto i = jobs_.find(job); i != jobs_.end()) i->second.cancelled = true; }
    cv_.notify_all();
}

void Link::finish(Job &j, const std::string &error)
{
    int id = j.id;
    {
        std::lock_guard g(m_);
        if (!error.empty() && j.p.error.empty()) j.p.error = error;
        j.p.done = true;
        current_ = 0;
        while (jobs_.size() > 64 && jobs_.begin()->second.p.done && jobs_.begin()->first != id) jobs_.erase(jobs_.begin());
    }
    if (onJob) onJob(id);
}

void Link::work()
{
    for (;;) {
        Job *j;
        {
            std::unique_lock g(m_);
            cv_.wait(g, [this] { return quit_ || !todo_.empty(); });
            if (quit_) return;
            j = &jobs_[todo_.front()];                 // stays where it is until it is done
            todo_.pop_front();
            current_ = j->id;
            skipped_ = 0;
        }
        if (j->get) { gotRoot_ = j->to; queue(Get, Out().u32(static_cast<uint32_t>(j->id)).text(j->paths[0]).s); }
        else sendFiles(*j);
        std::string why;
        {
            std::unique_lock g(m_);
            cv_.wait(g, [&] { return quit_ || !connected_ || j->answered || j->cancelled; });
            if (!j->answered) why = j->cancelled ? "Stopped" : "Quin was switched off or restarted meanwhile";
            if (skipped_ && j->p.error.empty()) j->p.note += (j->p.note.empty() ? "" : ". ") + std::to_string(skipped_) + (skipped_ == 1 ? " link or special file was" : " links or special files were") + " left out";
        }
        finish(*j, why);
    }
}

void Link::sendFiles(Job &j)
{
    auto id = static_cast<uint32_t>(j.id);
    uint64_t total = 0;                                // of the files named; a folder's is added when it is read
    for (auto &p : j.paths) { struct stat st{}; if (!stat(p.c_str(), &st) && S_ISREG(st.st_mode)) total += static_cast<uint64_t>(st.st_size); }
    { std::lock_guard g(m_); j.p.total = total; }
    queue(PutBegin, Out().u32(id).u32(static_cast<uint32_t>(j.x)).u32(static_cast<uint32_t>(j.y)).text(j.to).s);
    bool ok = true;
    for (auto &p : j.paths) {
        std::string name = nameOf(p);
        if (safeRelative(name) && !(ok = sendOne(j, p, name, 0))) break;
    }
    queue(PutEnd, Out().u32(id).u32(!ok).s);
}

bool Link::sendOne(Job &j, const std::string &path, const std::string &name, int depth)
{
    auto stopped = [&] { std::lock_guard g(m_); return quit_ || !connected_ || j.cancelled || j.answered; };
    auto broken = [&](const std::string &why) { std::lock_guard g(m_); if (j.p.error.empty()) j.p.error = why; return false; };
    if (stopped()) return false;
    struct stat st{};
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | (depth ? O_NOFOLLOW : 0));      // a link the user picked is followed, one inside a folder is not
    if (fd < 0 && depth && errno == ELOOP) { std::lock_guard g(m_); skipped_++; return true; }
    if (fd < 0 || fstat(fd, &st)) { std::string why = path + ": " + strerror(errno); if (fd >= 0) close(fd); return broken(why); }
    bool folder = S_ISDIR(st.st_mode);
    if ((!folder && !S_ISREG(st.st_mode)) || depth > kDepth) { close(fd); std::lock_guard g(m_); skipped_++; return true; }
    uint64_t size = folder ? 0 : static_cast<uint64_t>(st.st_size);
    if (size > 0xFFFFFFFFull) { close(fd); return broken(path + " is larger than 4 GB, which Quin's files cannot be"); }
    queue(PutEntry, Out().u32(static_cast<uint32_t>(j.id)).u32(folder).u64(size).u32(st.st_mode & 0777).u64(static_cast<uint64_t>(st.st_mtime)).text(name).s, true);
    if (folder) {
        close(fd);
        std::vector<std::string> names;
        if (DIR *d = opendir(path.c_str())) {
            while (dirent *e = readdir(d)) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) names.push_back(e->d_name);
            closedir(d);
        } else return broken(path + ": " + strerror(errno));
        std::sort(names.begin(), names.end());
        for (auto &n : names) if (!sendOne(j, path + "/" + n, name + "/" + n, depth + 1)) return false;
        return true;
    }
    if (depth) { std::lock_guard g(m_); j.p.total += size; }
    std::string b(kMaxFrame, 0);
    auto id = static_cast<uint32_t>(j.id);
    memcpy(b.data(), &id, 4);
    for (uint64_t left = size; left;) {                // a file that grows meanwhile is cut where it ended before
        b.resize(kMaxFrame);
        ssize_t n = read(fd, b.data() + 4, std::min<uint64_t>(left, kMaxFrame - 4));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { std::string why = path + ": " + strerror(errno); close(fd); return broken(why); }
        if (!n) break;
        b.resize(static_cast<size_t>(n) + 4);
        queue(PutData, b, true);
        left -= static_cast<uint64_t>(n);
        { std::lock_guard g(m_); j.p.bytes += static_cast<uint64_t>(n); }
        if (stopped()) { close(fd); return false; }
    }
    close(fd);
    return true;
}

void Link::closeGot()
{
    if (got_ < 0) return;
    if (gotLeft_) {
        std::lock_guard g(m_);
        if (auto i = jobs_.find(gotJob_); i != jobs_.end() && i->second.p.error.empty()) i->second.p.error = gotPath_ + " did not arrive whole";
    }
    fchmod(got_, gotMode_ & 0777);
    timespec t[2] = {{0, UTIME_OMIT}, {static_cast<time_t>(gotTime_), 0}};
    if (gotTime_) futimens(got_, t);
    close(got_);
    got_ = -1;
}

// The first name is what was asked for and is called as the user wants it here; the rest are below it.
void Link::gotEntry(const char *d, size_t n)
{
    In in{d, n};
    int id = static_cast<int>(in.u32());
    bool folder = in.u32() & 1;
    uint64_t size = in.u64();
    uint32_t mode = in.u32();
    uint64_t time = in.u64();
    std::string name = in.rest(), root;
    closeGot();
    {
        std::lock_guard g(m_);
        auto i = jobs_.find(id);
        if (!in.ok || i == jobs_.end() || id != current_ || !i->second.get || !i->second.p.error.empty()) return;
        if (!safeRelative(name)) { i->second.p.error = "Quin sent a name that cannot be used here"; return; }
        root = i->second.to;
        i->second.p.total += folder ? 0 : size;
    }
    size_t s = name.find('/');
    gotPath_ = root + (s == std::string::npos ? "" : name.substr(s));
    int bad = 0;
    // Never through a link and never over something that is there.
    if (folder) bad = mkdir(gotPath_.c_str(), 0755) ? errno : 0;
    else if ((got_ = open(gotPath_.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600)) < 0) bad = errno;
    gotMode_ = (mode & 0777) | 0600;
    gotTime_ = time;
    gotLeft_ = size;
    gotJob_ = id;
    if (bad) { std::lock_guard g(m_); jobs_[id].p.error = gotPath_ + ": " + strerror(bad); }
}

} // namespace qv
