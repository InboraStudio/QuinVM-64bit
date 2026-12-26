#include "store.h"
#include "../engine/control.h"
#include "../engine/disk/fresh.h"
#include "../engine/disk/snapshots.h"
#include "../engine/os.h"
#include "../engine/pc.h"
#include <filesystem>
#include <sys/file.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <sstream>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#ifndef _WIN32
#include <linux/fs.h>
#include <sys/ioctl.h>
#endif

namespace qv {
namespace {

std::string trim(const std::string &s)
{
    size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

bool exists(const std::string &p) { return access(p.c_str(), F_OK) == 0; }
std::string sysErr(const std::string &what) { return what + ": " + strerror(errno); }

std::string whole(const std::string &p)                // the full path, of something that need not be there
{
    std::string f = fullPath(p);
    if (!f.empty() || p.empty() || absolute(p)) return f.empty() ? p : f;
    return fullPath(".") + "/" + p;
}

bool number(const std::string &s, long &v)
{
    char *end = nullptr;
    errno = 0;
    v = strtol(s.c_str(), &end, 10);
    return !s.empty() && !errno && !*end;
}

bool makeDirs(const std::string &path)
{
    for (size_t i = 1; i <= path.size(); i++)
        if (i == path.size() || path[i] == '/') {
            std::string dir = path.substr(0, i);
            if (dir.size() == 2 && dir[1] == ':') continue;            // a drive of Windows, which refuses to make one
            if (mkdir(dir.c_str(), 0700) && errno != EEXIST) return false;
        }
    return true;
}

bool writeFile(const std::string &path, const std::string &text)
{
    // Written beside it and swapped in, so a full disk never leaves half a file.
    std::string t = path + ".new";
    int fd = open(t.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size()) && !fsync(fd);
    int e = errno;
    ok = !close(fd) && ok && !rename(t.c_str(), path.c_str());
    if (!ok) { unlink(t.c_str()); errno = e ? e : EIO; }
    return ok;
}

} // namespace

// ── one machine ─────────────────────────────────────────────────────────────

std::string SavedMachine::text() const
{
    std::ostringstream o;
    const auto &c = config;
    auto yes = [](bool b) { return b ? "yes" : "no"; };
    o << "name = " << name << "\n";
    if (isTemplate) o << "template = yes\n";
    if (!c.kernel.empty()) o << "kernel = " << c.kernel << "\ninitrd = " << c.initrd << "\n";
    o << "system = " << c.iso << "\n";
    o << "disk = " << (ownDisk ? c.disk.substr(c.disk.rfind('/') + 1) : c.disk) << "\n";
    if (!storage.empty()) o << "storage = " << storage << "\n";
    o << "memory = " << c.memoryMb << "\ncpus = " << c.cpus << "\n";
    o << "graphics = " << (c.gpu ? "card" : "processor") << "\n";
    o << "screen = ";
    if (size == Size::Fixed) o << c.width << "x" << c.height; else o << (size == Size::Pc ? "pc" : size == Size::Quin ? "quin" : "window");
    o << "\nfullscreen = " << yes(fullScreen) << "\n";
    o << "sound = " << (c.sound == MachineConfig::Sound::Off ? "off" : c.sound == MachineConfig::Sound::Silent ? "silent" : "on") << "\n";
    o << "clipboard = " << yes(c.clipboard) << "\n";
    o << "network = " << yes(c.network) << "\n";
    for (auto &f : c.forwards) o << "forward = " << f.host << ":" << f.guest << "\n";
    for (auto &f : c.folders) o << (f.readOnly ? "share-read-only = " : "share = ") << f.path << "\n";
    o << "drives = " << yes(c.drives) << "\n";
    o << "engine = " << (engine == Engine::Own ? "quinvm" : engine == Engine::Qemu ? "qemu" : "auto") << "\n";
    if (!build.empty()) o << "build = " << build << "\n";
    for (auto &u : unknown) o << u << "\n";
    return o.str();
}

bool SavedMachine::set(const std::string &key, const std::string &value, std::string &err)
{
    MachineConfig &c = config;
    long n = 0;
    auto wrong = [&](const char *should) { err = key + " must be " + should; return false; };
    auto yesNo = [&](bool &b) {
        if (value != "yes" && value != "no" && value != "on" && value != "off") return wrong("yes or no");
        b = value == "yes" || value == "on";
        return true;
    };
    if (value.find('\n') != std::string::npos) return wrong("one line");
    if (key == "name") { if (value.empty()) return wrong("a name"); name = value; }
    else if (key == "template") return yesNo(isTemplate);
    else if (key == "system") c.iso = value;
    else if (key == "disk") c.disk = value;
    else if (key == "kernel") c.kernel = value;
    else if (key == "initrd") c.initrd = value;
    else if (key == "memory") {
        std::string v = value;
        bool gb = !v.empty() && (v.back() == 'G' || v.back() == 'g');
        if (gb) v.pop_back();
        if (!number(v, n) || n < 1 || n > (gb ? 1024 : 1048576)) return wrong("a size in MB, or like 8G");
        if (gb) n *= 1024;
        if (n < 1024) return wrong("at least 1024 MB");
        c.memoryMb = static_cast<uint32_t>(n);
    }
    else if (key == "cpus") { if (!number(value, n) || n < 1 || n > MachineConfig::kMaxCpus) return wrong("from 1 to 16"); c.cpus = static_cast<int>(n); }
    else if (key == "graphics") { if (value != "card" && value != "processor") return wrong("card or processor"); c.gpu = value == "card"; }
    else if (key == "screen") {
        unsigned w = 0, h = 0;
        char more = 0;
        if (value == "window") size = Size::Window;
        else if (value == "quin") size = Size::Quin;
        else if (value == "pc") size = Size::Pc;
        else if (sscanf(value.c_str(), "%ux%u%c", &w, &h, &more) == 2 && w >= 640 && h >= 480 && w <= 4096 && h <= 2160) { size = Size::Fixed; c.width = w; c.height = h; }
        else return wrong("window, quin, pc, or a size from 640x480 to 4096x2160");
    }
    else if (key == "fullscreen") return yesNo(fullScreen);
    else if (key == "sound") {
        if (value == "on") c.sound = MachineConfig::Sound::Pc;
        else if (value == "silent") c.sound = MachineConfig::Sound::Silent;
        else if (value == "off") c.sound = MachineConfig::Sound::Off;
        else return wrong("on, silent or off");
    }
    else if (key == "build") build = value;
    else if (key == "clipboard") return yesNo(c.clipboard);
    else if (key == "network") return yesNo(c.network);
    else if (key == "drives") return yesNo(c.drives);
    else if (key == "engine") {
        if (value == "auto") engine = Engine::Auto;
        else if (value == "quinvm") engine = Engine::Own;
        else if (value == "qemu") engine = Engine::Qemu;
        else return wrong("auto, quinvm or qemu");
    }
    else if (key == "forward" || key == "share" || key == "share-read-only") return change(key, '+', value, err);
    else { err = "There is no setting called " + key; return false; }
    return true;
}

bool SavedMachine::change(const std::string &key, char how, const std::string &value, std::string &err)
{
    if (key == "forward") {
        unsigned h = 0, g = 0;
        char more = 0;
        if (sscanf(value.c_str(), "%u:%u%c", &h, &g, &more) != 2 || !h || !g || h > 65535 || g > 65535) { err = "forward must be like 2222:22, the PC's port and Quin's"; return false; }
        std::erase_if(config.forwards, [&](auto &f) { return f.host == h; });
        if (how == '+') config.forwards.push_back({static_cast<uint16_t>(h), static_cast<uint16_t>(g)});
        return true;
    }
    if (key == "share" || key == "share-read-only") {
        std::string p = value;
        while (p.size() > 1 && p.back() == '/') p.pop_back();
        if (p.empty() || p == "/") { err = "share must be a folder, but not the whole PC"; return false; }
        if (!absolute(p)) p = whole(p);
        std::erase_if(config.folders, [&](auto &f) { return f.path == p; });
        if (how == '-') return true;
        std::string label = p.substr(p.rfind('/') + 1), base = label;
        for (int i = 2; std::any_of(config.folders.begin(), config.folders.end(), [&](auto &f) { return f.name == label; }); i++) label = base + " " + std::to_string(i);
        config.folders.push_back({label, p, key != "share"});
        return true;
    }
    err = key + " is not a list";
    return false;
}

// ── all of them ─────────────────────────────────────────────────────────────

std::string Store::defaultRoot()
{
    if (const char *own = getenv("QUINVM_HOME"); own && *own) return own;
    return placeFolder() + "/machines";
}

std::string placeFolder()
{
    std::ifstream f(dataFolder() + "/place.txt");
    std::string p;
    std::getline(f, p);
    p = trim(p);
    return absolute(p) ? p : dataFolder();
}

namespace {

// path, when it is inside of `dir`, as it is called in `to`. Otherwise as it is.
std::string movedPath(const std::string &path, const std::string &dir, const std::string &to)
{
#ifdef _WIN32
    bool in = path.size() > dir.size() && !strncasecmp(path.c_str(), dir.c_str(), dir.size());
#else
    bool in = path.size() > dir.size() && !path.compare(0, dir.size(), dir);
#endif
    return in && path[dir.size()] == '/' ? to + path.substr(dir.size()) : path;
}

struct Tree { std::vector<std::string> dirs, files; };    // dirs: each one before what is in it

bool walk(const std::string &dir, Tree &t, std::string &err)
{
    DIR *d = opendir(dir.c_str());
    if (!d) { if (errno == ENOENT) return true; err = sysErr(dir); return false; }
    t.dirs.push_back(dir);
    std::vector<std::string> names;
    while (dirent *e = readdir(d)) if (std::string n = e->d_name; n != "." && n != "..") names.push_back(n);
    closedir(d);
    for (auto &n : names) {
        std::string p = dir + "/" + n;
        struct stat s{};
        if (lstat(p.c_str(), &s)) { err = sysErr(p); return false; }
        if (S_ISDIR(s.st_mode)) { if (!walk(p, t, err)) return false; }
        else if (S_ISREG(s.st_mode)) t.files.push_back(p);
        else { err = p + " is a link, and QuinVM did not put it there"; return false; }
    }
    return true;
}

void drop(const Tree &t)                              // only what is in the list; a folder with anything else stays
{
    for (auto &f : t.files) { chmod(f.c_str(), 0600); unlink(f.c_str()); }
    for (auto d = t.dirs.rbegin(); d != t.dirs.rend(); ++d) rmdir(d->c_str());
}

// Copies, or compares what is in both. Pieces that are all zero are left out and take no room.
bool copyOrCompare(const std::string &from, const std::string &to, bool compare, std::string &err)
{
    int in = open(from.c_str(), O_RDONLY | O_CLOEXEC), out = in < 0 ? -1 : open(to.c_str(), compare ? O_RDONLY | O_CLOEXEC : O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (in < 0 || out < 0) { err = sysErr(in < 0 ? from : to); if (in >= 0) close(in); return false; }
    constexpr size_t kPiece = 64 << 10;
    std::vector<char> a(4 << 20), b(compare ? a.size() : 0);
    struct stat s{}, o{};
    bool ok = !fstat(in, &s) && !fstat(out, &o) && (!compare || s.st_size == o.st_size) && (compare || !ftruncate(out, s.st_size));
    if (!ok) err = compare ? to + " is not like the original" : sysErr(to);
    for (int64_t at = 0; ok && at < s.st_size;) {
        size_t want = static_cast<size_t>(std::min<int64_t>(s.st_size - at, static_cast<int64_t>(a.size())));
        int64_t n = pread(in, a.data(), want, at);
        if (n <= 0) { err = sysErr(from); ok = false; break; }
        if (compare) {
            for (int64_t got = 0; ok && got < n;) {
                int64_t k = pread(out, &b[static_cast<size_t>(got)], static_cast<size_t>(n - got), at + got);
                if (k <= 0) ok = false; else got += k;
            }
            ok = ok && !memcmp(a.data(), b.data(), static_cast<size_t>(n));
            if (!ok) err = to + " is not like the original";
        } else for (size_t i = 0; ok && i < static_cast<size_t>(n); i += kPiece) {
            size_t k = std::min(kPiece, static_cast<size_t>(n) - i);
            if (!a[i] && !memcmp(&a[i], &a[i] + 1, k - 1)) continue;
            if (pwrite(out, &a[i], k, at + static_cast<int64_t>(i)) != static_cast<int64_t>(k)) { err = sysErr(to); ok = false; }
        }
        at += n;
    }
    if (ok && !compare && fsync(out)) { err = sysErr(to); ok = false; }
    close(in);
    close(out);
    return ok;
}

} // namespace

// What is in the old folder is copied and compared first. Then place.txt says the new one, and only after that the old
// files go: whatever happens in between, one whole Quin is there and is the one that is used.
bool setPlace(const std::string &folder, std::string &err)
{
    std::string to = folder, file = dataFolder() + "/place.txt", from = placeFolder();
#ifdef _WIN32
    std::replace(to.begin(), to.end(), '\\', '/');
#endif
    while (to.size() > 1 && to.back() == '/') to.pop_back();
    if (!absolute(to + "/")) { err = "A full path is needed, like D:/QuinVM"; return false; }
    if (to.size() == 2 && to[1] == ':') { err = "Choose a folder on the drive, like " + to + "/QuinVM"; return false; }
    if (movedPath(to + "/", from, "") == "/") return true;
    static const char *const kParts[] = {"/Quin", "/machines"};
    for (auto part : kParts) if (movedPath(to + "/", from + part, "") != to + "/") { err = "That folder is inside of the one Quin is in now"; return false; }

    auto note = [&] {
        if (!makeDirs(dataFolder())) { err = sysErr(dataFolder()); return false; }
        if (to == dataFolder()) { if (unlink(file.c_str()) && errno != ENOENT) { err = sysErr(file); return false; } return true; }
        if (!writeFile(file, to + "\n")) { err = sysErr(file); return false; }
        return true;
    };
    Tree old, there;
    for (auto part : kParts) if (!walk(from + part, old, err) || !walk(to + part, there, err)) return false;
    if (!makeDirs(to)) { err = sysErr(to); return false; }
    if (old.files.empty()) { if (!note()) return false; drop(old); return true; }
    if (!there.files.empty()) { err = "There is a Quin in " + to + " already. Choose another folder"; return false; }

    Store was(from + "/machines");
    // Only these two folders go along. A machine can have its storage elsewhere, and that stays.
    auto goes = [&](std::string p) { for (auto part : kParts) p = movedPath(p, from + part, to + part); return p; };
    std::vector<std::unique_ptr<Disk>> held;           // nobody may start one meanwhile
    std::vector<std::string> disks;
    auto hold = [&](const std::string &disk, bool write) {
        if (disk.empty() || !exists(disk) || goes(disk) == disk || std::find(disks.begin(), disks.end(), disk) != disks.end()) return true;
        disks.push_back(disk);
        held.push_back(Disk::open(disk, write, err));
        return static_cast<bool>(held.back());
    };
    auto machines = was.list();
    for (auto &m : machines) {
        if (isRunning(m.id)) { err = m.name + " is running. Switch it off first"; return false; }
        if (!hold(m.config.disk, !m.isTemplate)) return false;
        std::string base = Disk::backingOf(m.config.disk);
        if (goes(m.config.disk) == m.config.disk && goes(base) != base) { err = "The disk of " + m.name + " is in " + was.home(m) + " and builds on a template that is here. Delete that machine first, or leave Quin where it is"; return false; }
    }
    if (!hold(from + "/Quin/quin_disk.qcow2", true)) return false;

    uint64_t need = 0;
    for (auto &f : old.files) need += diskUse(f);
    if (uint64_t room = freeSpace(to); room < need + (1ull << 30)) {
        char b[160];
        snprintf(b, sizeof b, "Quin takes %.1f GB and %.1f GB is free there. At least 1 GB should stay free.", static_cast<double>(need) / 1e9, static_cast<double>(room) / 1e9);
        err = b;
        return false;
    }

    std::string temp = to + "/quin-is-moving";
    Tree left;                                         // of one that was cut off
    if (!walk(temp, left, err)) return false;
    drop(left);
    auto undo = [&] {
        std::string e;
        Tree t;
        walk(temp, t, e);
        for (auto part : kParts) walk(to + part, t, e);
        drop(t);
        return false;
    };
    drop(there);                                       // empty folders
    if (mkdir(temp.c_str(), 0700)) { err = sysErr(temp); return false; }
    for (auto &d : old.dirs) if (std::string n = movedPath(d, from, temp); mkdir(n.c_str(), 0700)) { err = sysErr(n); return undo(); }
    for (auto &f : old.files) {
        std::string n = movedPath(f, from, temp);
        if (!copyOrCompare(f, n, false, err) || !copyOrCompare(f, n, true, err)) return undo();
    }
    // The paths in them.
    for (auto &m : machines) {
        std::string conf = movedPath(was.folder(m.id) + "/machine.conf", from, temp), text, line;
        std::ifstream f(conf);
        while (std::getline(f, line)) {
            size_t eq = line.find('=');
            std::string v = eq == std::string::npos ? "" : trim(line.substr(eq + 1)), n = goes(v);
            text += (n == v ? line : line.substr(0, eq + 1) + " " + n) + "\n";
        }
        f.close();
        if (!writeFile(conf, text)) { err = sysErr(conf); return undo(); }
        std::string disk = m.config.disk, base = Disk::backingOf(disk), now = goes(base);
        if (goes(disk) != disk && now != base && !Disk::setBacking(movedPath(disk, from, temp), now, err)) return undo();
    }
    for (auto part : kParts)
        if (exists(temp + part) && rename((temp + part).c_str(), (to + part).c_str())) { err = sysErr(to + part); return undo(); }
    rmdir(temp.c_str());
    for (auto &m : machines) {
        std::string disk = goes(m.config.disk);
        if (disk != m.config.disk && !SnapDisk::moved(m.config.disk, disk, goes(was.snapshots(m.id)), err)) return undo();
        if (m.isTemplate && m.ownDisk) chmod(disk.c_str(), 0400);
    }
    if (!note()) return undo();
    held.clear();
    drop(old);
    rmdir(from.c_str());                               // when nothing else is in it
    return true;
}

bool Store::load(const std::string &id, SavedMachine &m) const
{
    std::ifstream f(folder(id) + "/machine.conf");
    if (!f) return false;
    m = {};
    m.id = m.name = id;
    m.config.forwards.clear();
    std::string line, err;
    while (std::getline(f, line)) {
        size_t eq = line.find('=');
        std::string k = eq == std::string::npos ? "" : trim(line.substr(0, eq));
        if (k.empty()) continue;
        if (k == "storage") m.storage = trim(line.substr(eq + 1));
        else if (!m.set(k, trim(line.substr(eq + 1)), err)) m.unknown.push_back(line);
    }
    m.ownDisk = !m.config.disk.empty() && !absolute(m.config.disk);
    if (m.ownDisk) m.config.disk = home(m) + "/" + m.config.disk;
    m.config.name = id;                                // the control socket's name; the window shows m.name
    return true;
}

std::vector<SavedMachine> Store::list() const
{
    std::vector<SavedMachine> all;
    if (DIR *d = opendir(root_.c_str())) {
        while (dirent *e = readdir(d)) {
            SavedMachine m;
            if (e->d_name[0] != '.' && load(e->d_name, m)) all.push_back(std::move(m));
        }
        closedir(d);
    }
    std::sort(all.begin(), all.end(), [](auto &a, auto &b) {
        if (a.isTemplate != b.isTemplate) return b.isTemplate;
        int c = strcasecmp(a.name.c_str(), b.name.c_str());
        return c ? c < 0 : a.id < b.id;
    });
    return all;
}

bool Store::find(const std::string &n, SavedMachine &m, std::string &err) const
{
    auto all = list();
    for (auto &x : all) if (x.name == n || x.id == n) { m = x; return true; }
    for (auto &x : all) if (!strcasecmp(x.name.c_str(), n.c_str())) { m = x; return true; }
    err = "There is no machine called " + n;
    return false;
}

bool Store::checkName(const std::string &name, const std::string &exceptId, std::string &err) const
{
    if (name.empty()) { err = "The machine needs a name"; return false; }
    if (name.size() > 60 || name.find_first_of("\n\r/") != std::string::npos || name[0] == '-' || name != trim(name)) { err = "This name cannot be used"; return false; }
    for (auto &m : list())
        if (m.id != exceptId && !strcasecmp(m.name.c_str(), name.c_str())) { err = "There is a machine called " + m.name + " already"; return false; }
    return true;
}

std::string Store::freeName(const std::string &wish) const
{
    std::string err;
    if (checkName(wish, "", err)) return wish;
    for (int i = 2; i < 1000; i++) if (std::string n = wish + " " + std::to_string(i); checkName(n, "", err)) return n;
    return wish;
}

uint16_t Store::freePort(uint16_t from) const
{
    auto all = list();
    auto used = [&](uint16_t p) {
        for (auto &m : all) for (auto &f : m.config.forwards) if (f.host == p) return true;
        return false;
    };
    while (used(from) && from < 65000) from++;
    return from;
}

std::string Store::snapshots(const std::string &id) const
{
    SavedMachine m;
    return (load(id, m) ? home(m) : folder(id)) + "/snapshots";
}

static std::string above(const std::string &path) { return path.substr(0, path.rfind('/') == std::string::npos ? 0 : path.rfind('/')); }

bool Store::makeFolder(SavedMachine &m, std::string &err) const
{
#ifdef _WIN32
    std::replace(m.storage.begin(), m.storage.end(), '\\', '/');
#endif
    while (m.storage.size() > 1 && m.storage.back() == '/') m.storage.pop_back();
    if (!m.storage.empty() && !absolute(m.storage + "/")) { err = "The storage needs a full path, like D:/Machines"; return false; }
    if (m.storage == root_) m.storage.clear();
    if (!checkName(m.name, "", err)) return false;
    std::string id;
    for (char c : m.name) id += isalnum(static_cast<unsigned char>(c)) ? static_cast<char>(tolower(c)) : '-';
    while (!id.empty() && id.front() == '-') id.erase(0, 1);
    if (id.empty()) id = "quin";
    id.resize(std::min<size_t>(id.size(), 32));        // a socket's path has little room
    std::string base = id;
    if (!makeDirs(root_)) { err = sysErr(root_); return false; }
    for (int i = 2; mkdir(folder(id).c_str(), 0700); i++) {
        if (errno != EEXIST || i > 999) { err = sysErr(folder(id)); return false; }
        id = base + "-" + std::to_string(i);
    }
    m.id = m.config.name = id;
    if (m.storage.empty()) return true;
    std::string in = m.storage;
    m.storage = in + "/" + id;
    bool ok = makeDirs(in);
    for (int i = 2; ok && mkdir(m.storage.c_str(), 0700); i++) {
        ok = errno == EEXIST && i < 1000;
        if (ok) m.storage = in + "/" + id + "-" + std::to_string(i);
    }
    if (!ok) { err = sysErr(in); rmdir(folder(id).c_str()); }
    return ok;
}

void Store::tidy() const
{
    std::error_code e;
    for (auto &d : std::filesystem::directory_iterator(root_, e)) {
        std::string at = d.path().string();
        if (!d.is_directory(e) || !access((at + "/machine.conf").c_str(), F_OK)) continue;
        for (const char *n : {"/disk.raw.part", "/disk.qcow2.part"}) {
            int fd = open((at + n).c_str(), O_RDONLY | O_CLOEXEC);
            if (fd < 0) continue;
            if (!flock(fd, LOCK_EX | LOCK_NB)) unlink((at + n).c_str());
            close(fd);
        }
        struct stat s{};
        if (!stat(at.c_str(), &s) && time(nullptr) - s.st_mtime > 60) rmdir(at.c_str());      // only when empty; a new one is just being filled
    }
}

bool Store::save(const SavedMachine &m, std::string &err) const
{
    if (!checkName(m.name, m.id, err)) return false;
    if (!writeFile(folder(m.id) + "/machine.conf", m.text())) { err = sysErr(folder(m.id)); return false; }
    return true;
}

// So that the library does not show an empty screen for it.
static void copyPreview(const std::string &from, const std::string &to)
{
    std::ifstream in(from, std::ios::binary);
    if (in) std::ofstream(to, std::ios::binary) << in.rdbuf();
}

static bool isQcow2(const std::string &path)
{
    char b[4] = {};
    std::ifstream f(path, std::ios::binary);
    return f.read(b, 4) && !memcmp(b, "QFI\xfb", 4);
}

bool Store::create(SavedMachine &m, DiskFrom from, const std::string &source, std::string &err, const Progress &p)
{
    m.config.iso = m.config.iso.empty() ? "" : whole(m.config.iso);
    if (from == DiskFrom::Path && !m.storage.empty()) from = DiskFrom::Copy;
    if (from == DiskFrom::Path) {
        if (!Disk::open(source, false, err) && access(source.c_str(), R_OK)) return false;     // one in use right now is fine
        err.clear();
        m.ownDisk = false;
        m.config.disk = whole(source);
        return makeFolder(m, err) && (save(m, err) || (rmdir(folder(m.id).c_str()), false));
    }
    long size = 0;
    if (from == DiskFrom::Fresh && !number(source, size)) { err = "The size of a new disk is in GB, like 32"; return false; }
    if (from == DiskFrom::Fresh && m.config.iso.empty()) { err = "Choose a Quin disc (quin.iso)"; return false; }
    SavedMachine t;
    if (from == DiskFrom::Template) {
        if (!find(source, t, err)) return false;
        if (!t.isTemplate) { err = t.name + " is not a template"; return false; }
        if (m.config.iso.empty()) m.config.iso = t.config.iso;
    }
    if (!makeFolder(m, err)) return false;
    std::string origin = from == DiskFrom::Template ? t.config.disk : source;
    m.ownDisk = true;
    m.config.disk = home(m) + (from == DiskFrom::Template || from == DiskFrom::Fresh || isQcow2(origin) ? "/disk.qcow2" : "/disk.raw");
    bool room = from != DiskFrom::Fresh || freeSpace(home(m)) >= 3ull << 30;
    if (!room) err = "A new disk needs 3 GB to begin with, and " + home(m) + " has less";
    bool ok = !room ? false : from == DiskFrom::Fresh ? makeQuinDisk(m.config.disk, static_cast<uint64_t>(std::max(0L, size)) << 30, m.config.iso, err, p) :
              from == DiskFrom::Template ? Disk::createOverlay(m.config.disk, origin, err) : copyDisk(origin, m.config.disk, err, p);
    if (ok && save(m, err)) return true;
    unlink(m.config.disk.c_str());
    unlink((folder(m.id) + "/machine.conf").c_str());
    rmdir(home(m).c_str());
    rmdir(folder(m.id).c_str());
    return false;
}

bool Store::clone(const SavedMachine &from, const std::string &name, SavedMachine &made, std::string &err, const Progress &p)
{
    if (from.config.disk.empty()) { err = from.name + " has no disk to copy"; return false; }
    if (isRunning(from.id)) { err = "Shut " + from.name + " down first, so that the copy of its disk is whole"; return false; }
    if (SnapDisk::isSuspended(snapshots(from.id))) { err = from.name + " was put away while it ran. Start it and switch it off first, so that the copy of its disk is whole"; return false; }
    made = from;
    made.name = name;
    made.isTemplate = false;
    made.storage = above(from.storage);
    // Two machines cannot answer on one port of the PC. Ports asked for by hand are the user's to sort out.
    for (auto &f : made.config.forwards) if (f.host == 8081 || f.guest == 80) f.host = freePort(f.host);
    if (!create(made, from.isTemplate ? DiskFrom::Template : DiskFrom::Copy, from.isTemplate ? from.id : from.config.disk, err, p)) return false;
    copyPreview(preview(from.id), preview(made.id));
    return true;
}

bool Store::makeTemplate(const SavedMachine &from, const std::string &name, SavedMachine &made, std::string &err, const Progress &p)
{
    if (from.isTemplate) { err = from.name + " is a template already"; return false; }
    if (from.config.disk.empty()) { err = from.name + " has no disk"; return false; }
    if (isRunning(from.id)) { err = "Shut " + from.name + " down first, so that the template's disk is whole"; return false; }
    if (SnapDisk::isSuspended(snapshots(from.id))) { err = from.name + " was put away while it ran. Start it and switch it off first, so that the template's disk is whole"; return false; }
    if (from.ownDisk && !SnapDisk::read(snapshots(from.id)).empty()) { err = from.name + " has snapshots, and its disk would move to the template. Make a copy of it and a template of that"; return false; }
    made = from;
    made.name = name;
    made.isTemplate = true;
    made.storage = above(from.storage);
    if (!from.ownDisk) {                               // somebody else's file: leave it alone and copy it
        if (!create(made, DiskFrom::Copy, from.config.disk, err, p)) return false;
        chmod(made.config.disk.c_str(), 0400);
        copyPreview(preview(from.id), preview(made.id));
        return true;
    }
    // Its own disk moves to the template, and the machine goes on with its changes in a new file on top. Takes no room.
    { if (!Disk::open(from.config.disk, true, err)) return false; }
    if (!makeFolder(made, err)) return false;
    const std::string &old = from.config.disk;
    std::string file = old.substr(old.rfind('/')), fresh = home(from) + "/disk-" + made.id + ".qcow2";
    made.config.disk = home(made) + file;
    SavedMachine after = from;
    after.config.disk = fresh;
    bool moved = !rename(old.c_str(), made.config.disk.c_str());
    if (!moved) err = sysErr(old);
    if (moved && Disk::createOverlay(fresh, made.config.disk, err) && save(made, err) && save(after, err)) {
        chmod(made.config.disk.c_str(), 0400);
        copyPreview(preview(from.id), preview(made.id));
        return true;
    }
    if (moved && rename(made.config.disk.c_str(), old.c_str())) err += " (the disk is now " + made.config.disk + ")";
    else { unlink((folder(made.id) + "/machine.conf").c_str()); rmdir(home(made).c_str()); rmdir(folder(made.id).c_str()); }
    unlink(fresh.c_str());
    return false;
}

std::vector<std::string> Store::dependants(const SavedMachine &t) const
{
    std::vector<std::string> names;
    if (!t.ownDisk) return names;
    std::string base = whole(t.config.disk);
    for (auto &m : list())
        if (m.id != t.id)
            for (std::string d = m.config.disk; !(d = Disk::backingOf(d)).empty();)
                if (whole(d) == base) { names.push_back(m.name); break; }
    return names;
}

bool Store::mayRemove(const SavedMachine &m, std::string &err) const
{
    if (isRunning(m.id)) { err = m.name + " is running. Switch it off first."; return false; }
    if (auto d = dependants(m); !d.empty()) {
        err = "The disk of " + m.name + " is still part of ";
        for (size_t i = 0; i < d.size(); i++) err += (i ? i + 1 == d.size() ? " and " : ", " : "") + d[i];
        err += d.size() > 1 ? ". Delete those first." : ". Delete that one first.";
        return false;
    }
    return true;
}

bool Store::remove(const SavedMachine &m, std::string &err) const
{
    if (!mayRemove(m, err)) return false;
    // Only what QuinVM puts there. Anything else in the folder is somebody's, and then the folder stays too.
    std::string dir = folder(m.id), saved = snapshots(m.id);
    if (unlink((dir + "/machine.conf").c_str())) { err = sysErr(dir); return false; }
    if (m.ownDisk) unlink(m.config.disk.c_str());
    SnapDisk::removeAll(saved);
    if (!m.storage.empty()) rmdir(m.storage.c_str());
    for (const char *f : {"log.txt", "log.old.txt", "preview.png", "problem.txt"}) unlink((dir + "/" + f).c_str());
    rmdir(dir.c_str());
    return true;
}

// ── helpers ─────────────────────────────────────────────────────────────────

bool isRunning(const std::string &id)
{
    std::string r;
    return ControlServer::ask(ControlServer::pathFor(id), "status", r);
}

uint64_t diskUse(const std::string &path)
{
    struct stat s{};
    return stat(path.c_str(), &s) ? 0 : static_cast<uint64_t>(s.st_blocks) * 512;
}

uint64_t freeSpace(const std::string &path)
{
    struct statvfs s{};
    std::string p = path;
    while (statvfs(p.c_str(), &s)) {                   // the folder may not be there yet
        size_t i = p.rfind('/');
        if (i == std::string::npos || p == "/") return 0;
        p = i ? p.substr(0, i) : "/";
    }
    return static_cast<uint64_t>(s.f_bavail) * s.f_frsize;
}

#ifdef _WIN32
bool copyDisk(const std::string &from, const std::string &to, std::string &err, const Progress &p)
{
    auto held = Disk::open(from, false, err);          // nobody may write to it meanwhile
    if (!held) return false;
    int in = open(from.c_str(), O_RDONLY | O_PARALLEL);
    if (in < 0) { err = sysErr(from); return false; }
    std::string part = to + ".part";
    int out = open(part.c_str(), O_RDWR | O_CREAT | O_EXCL | O_PARALLEL);
    if (out < 0) { err = sysErr(to); close(in); return false; }
    flock(out, LOCK_EX | LOCK_NB);
    struct stat s{};
    bool ok = !fstat(in, &s);
    if (ok && freeSpace(to) < static_cast<uint64_t>(s.st_blocks) * 512 + (1ull << 30)) {
        char b[160];
        snprintf(b, sizeof b, "The copy needs %.1f GB and %.1f GB is free. At least 1 GB should stay free.", static_cast<double>(s.st_blocks) * 512 / 1e9, static_cast<double>(freeSpace(to)) / 1e9);
        err = b;
        ok = false;
    }
    if (ok && ftruncate(out, s.st_size)) { err = sysErr(to); ok = false; }
    constexpr size_t kPiece = 64 << 10;                // pieces that are all zero are left out and take no room
    std::vector<char> b(4 << 20);
    for (int64_t at = 0; ok && at < s.st_size;) {
        int64_t n = pread(in, b.data(), b.size(), at);
        if (n <= 0) { err = n ? sysErr(from) : from + " became shorter while it was copied"; ok = false; break; }
        for (size_t i = 0; ok && i < static_cast<size_t>(n); i += kPiece) {
            size_t k = std::min(kPiece, static_cast<size_t>(n) - i);
            if (!b[i] && !memcmp(&b[i], &b[i] + 1, k - 1)) continue;
            if (pwrite(out, &b[i], k, at + static_cast<int64_t>(i)) != static_cast<int64_t>(k)) { err = sysErr(to); ok = false; }
        }
        at += n;
        if (ok && p && !p(static_cast<double>(at) / static_cast<double>(s.st_size))) { err = "Stopped"; ok = false; }
    }
    if (ok && fsync(out)) { err = sysErr(to); ok = false; }
    close(in);
    close(out);
    if (ok && (!access(to.c_str(), F_OK) || rename(part.c_str(), to.c_str()))) { err = sysErr(to); ok = false; }
    unlink(part.c_str());
    return ok;
}
#else
bool copyDisk(const std::string &from, const std::string &to, std::string &err, const Progress &p)
{
    auto held = Disk::open(from, false, err);          // nobody may write to it meanwhile
    if (!held) return false;
    int in = open(from.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) { err = sysErr(from); return false; }
    std::string part = to + ".part";                   // a copy that was cut off can be told from a disk by its name
    int out = open(part.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (out < 0) { err = sysErr(to); close(in); return false; }
    flock(out, LOCK_EX | LOCK_NB);                     // tidy() of another QuinVM sees that it is still growing
    struct stat s{};
    bool ok = !fstat(in, &s);
    if (ok && ioctl(out, FICLONE, in)) {               // Btrfs and XFS share the blocks; others really copy
        uint64_t todo = static_cast<uint64_t>(s.st_blocks) * 512, done = 0, room = freeSpace(to);
        constexpr uint64_t kSpare = 1ull << 30;
        if (room < todo + kSpare) {
            char b[160];
            snprintf(b, sizeof b, "The copy needs %.1f GB and %.1f GB is free. At least 1 GB should stay free.", todo / 1e9, room / 1e9);
            err = b;
            ok = false;
        }
        off_t at = 0;
        while (ok && at < s.st_size) {
            off_t a = lseek(in, at, SEEK_DATA);
            if (a < 0) { if (errno == ENXIO) break; err = sysErr(from); ok = false; break; }
            off_t e = lseek(in, a, SEEK_HOLE);
            if (e < 0) e = s.st_size;
            while (a < e) {
                off_t o = a;
                ssize_t n = copy_file_range(in, &a, out, &o, static_cast<size_t>(std::min<off_t>(e - a, 64 << 20)), 0);
                if (n < 0 && errno == EINTR) continue;
                if (n < 0 && (errno == EXDEV || errno == EINVAL || errno == EOPNOTSUPP || errno == ENOSYS)) {     // another file system
                    static thread_local std::vector<char> b(4 << 20);
                    n = pread(in, b.data(), static_cast<size_t>(std::min<off_t>(e - a, static_cast<off_t>(b.size()))), a);
                    if (n > 0) n = pwrite(out, b.data(), static_cast<size_t>(n), a);
                    if (n > 0) a += n;
                }
                if (n <= 0) { err = n ? sysErr(to) : from + " became shorter while it was copied"; ok = false; break; }
                done += static_cast<uint64_t>(n);
                if (p && !p(todo ? std::min(1.0, static_cast<double>(done) / static_cast<double>(todo)) : 1)) { err = "Stopped"; ok = false; break; }
            }
            at = e;
        }
        if (ok && (ftruncate(out, s.st_size) || fsync(out))) { err = sysErr(to); ok = false; }
    }
    if (ok && link(part.c_str(), to.c_str()) && (errno == EEXIST || rename(part.c_str(), to.c_str()))) { err = sysErr(to); ok = false; }    // some disks have no links
    unlink(part.c_str());
    close(in);
    close(out);
    return ok;
}

#endif

std::string quinVersion(const std::string &iso)
{
    size_t i = iso.rfind("/build/");
    std::string v;
    if (i != std::string::npos) if (std::ifstream f(iso.substr(0, i) + "/VERSION"); f) std::getline(f, v);
    return v.size() < 40 ? trim(v) : "";
}

FoundQuin findQuin()
{
    std::vector<std::string> starts{selfPath(), fullPath(".") + "/", placeFolder() + "/", dataFolder() + "/"};      // the last two are where the installer puts it
    for (auto &p : starts)
        for (size_t i; (i = p.rfind('/')) != std::string::npos;) {
            p.resize(i);
            for (auto &d : {p + "/", p + "/Quin/"})    // as it is given away
                if (exists(d + "quin.iso") && exists(d + "quin_disk.qcow2")) return {d + "quin.iso", d + "quin_disk.qcow2", ""};
            if (std::string d = p + "/build/"; exists(d + "quin.iso") && exists(d + "quin_root.ext2")) return {d + "quin.iso", d + "quin_root.ext2", quinVersion(d + "quin.iso")};
        }
    for (auto &p : {selfPath(), placeFolder() + "/Quin/", dataFolder() + "/Quin/"})       // a disc alone is enough to look at Quin
        if (std::string d = p.substr(0, p.rfind('/')) + "/quin.iso"; exists(d)) return {d, "", ""};
    return {};
}

} // namespace qv
