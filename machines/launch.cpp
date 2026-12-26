#include "launch.h"
#include "../engine/disk/fresh.h"
#include "../engine/control.h"
#include "../engine/os.h"
#include "../engine/pc.h"
#include "develop.h"
#include "qemu.h"
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

namespace qv {
namespace {

const char *kHelp =
    "quinvm                          the library: every machine, in a window\n"
    "quinvm list                     the saved machines\n"
    "quinvm new NAME [WHERE] [SETTING=VALUE...]\n"
    "                                a new machine. WHERE its disk comes from: --disk FILE uses it where it is,\n"
    "                                --copy FILE copies it, --template NAME shares a template's, --fresh GB makes\n"
    "                                a new one from the disc: quinvm new Quin system=quin.iso --fresh 32\n"
    "                                --storage FOLDER keeps its own disk and its snapshots there, on any drive\n"
    "quinvm start NAME [--fullscreen] [--headless] [--previous | --disc] [--fresh] [--gdb] [--engine quinvm|qemu]\n"
    "quinvm run NAME                 the same, but stays in this terminal\n"
    "quinvm stop NAME [--force]      asks Quin to switch off, which saves everything. --force pulls the plug\n"
    "quinvm restart NAME [--force]   the same, and starts it again\n"
    "quinvm pause|resume NAME\n"
    "quinvm save NAME                puts it away as it is, with all its windows. The next start goes on from there;\n"
    "                                start NAME --fresh forgets that and starts Quin anew\n"
    "quinvm snapshot NAME [TEXT]     keeps how it is now, running or off. With --disk-only, without what is open\n"
    "quinvm snapshots NAME           lists them, with the room they take\n"
    "quinvm back NAME NUMBER [--yes] goes back to one. What is now is lost, the other snapshots stay\n"
    "quinvm forget NAME NUMBER       deletes one\n"
    "quinvm put NAME FILE... [--to FOLDER]\n"
    "                                copies files and folders into Quin, to Downloads or a folder there\n"
    "quinvm get NAME FILE [FOLDER]   copies a file or folder out of Quin, here or to a folder of this PC\n"
    "quinvm copy NAME TEXT           puts text on Quin's clipboard; paste NAME says what was copied there last\n"
    "quinvm show NAME                its settings and where its files are\n"
    "quinvm set NAME SETTING=VALUE...   memory=8G cpus=4 graphics=card|processor screen=window|quin|pc|1920x1080\n"
    "                                fullscreen=yes sound=on|silent|off clipboard=yes network=yes drives=yes\n"
    "                                engine=auto|quinvm|qemu name=... system=FILE disk=FILE\n"
    "                                forward+=2222:22 forward-=2222:22 share+=FOLDER share-read-only+=FOLDER share-=FOLDER\n"
    "quinvm clone NAME NEW-NAME      a copy of it. From a template it is instant and takes no room\n"
    "quinvm template NAME NEW-NAME   a template of it as it is now\n"
    "quinvm delete NAME [--yes]      for good, with its own disk\n"
    "quinvm log NAME [-f] [--problems] [--only TEXT] [--build]\n"
    "                                what Quin's kernel says; -f follows it, --problems shows crashes and failures,\n"
    "                                --build what the last rebuild said\n"
    "quinvm screenshot NAME FILE.png\n"
    "quinvm key NAME ctrl+t          also: type NAME TEXT, click NAME X Y, dclick, rclick, move, wheel, status\n"
    "\n"
    "For work on Quin itself:\n"
    "quinvm develop NAME             a window with the log, graphs and the build\n"
    "quinvm rebuild NAME             builds Quin, and restarts the machine with it when that went well.\n"
    "                                quinvm set NAME build=\"COMMAND\" for another command than make iso\n"
    "quinvm gdb NAME [ARGUMENT...]   gdb on the running kernel. start NAME --gdb waits for it at the first instruction\n"
    "quinvm where NAME ADDRESS       the function and line of an address in the running kernel\n"
    "quinvm stats NAME [-f]          frames, processor, exits, disk and network per second\n"
    "\n"
    "quinvm check [quin.iso]         tries everything on this PC, in two minutes, and writes a report\n"
#ifdef _WIN32
    "quinvm install [--undo]         the quinvm command in every new terminal\n"
#else
    "quinvm install [--undo]         the quinvm command in ~/.local/bin\n"
#endif
    "quinvm place [FOLDER]           where Quin's disk and the machines are kept, or moves them to that folder\n"
    "quinvm engine                   can this PC run Quin fast, and if not, why\n"
    "\n"
    "Without a saved machine:\n"
    "quinvm --iso FILE --disk FILE [--kernel FILE --initrd FILE] [--memory MB] [--cpus N] [--screen WxH]\n"
    "       [--fullscreen] [--no-gpu] [--name NAME] [--log FILE] [--previous | --disc] [--no-network]\n"
    "       [--forward PC-PORT:QUIN-PORT] [--share FOLDER] [--share-read-only FOLDER] [--no-drives]\n"
    "       [--no-sound | --silent | --sound-files OUT.wav IN.wav]\n"
    "       [--no-clipboard] [--engine quinvm|qemu]\n"
    "quinvm --overlay NEW.qcow2 ORIGINAL    a disk that keeps its changes apart from the original\n"
    "quinvm --send NAME COMMAND...\n";

void localTime(time_t t, tm &l)
{
#ifdef _WIN32
    localtime_s(&l, &t);
#else
    localtime_r(&t, &l);
#endif
}

int complain(const std::string &why) { fprintf(stderr, "%s\n", why.c_str()); return 1; }

int legacy(int argc, char **argv, Options &o)
{
    MachineConfig &c = o.machine;
    std::string err;
    auto usage = [](const std::string &a) { fprintf(stderr, "Not understood: %s. quinvm help lists everything.\n", a.c_str()); return 2; };
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&] { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--iso") c.iso = next();
        else if (a == "--disk") c.disk = next();
        else if (a == "--kernel") c.kernel = next();
        else if (a == "--initrd") c.initrd = next();
        else if (a == "--memory") c.memoryMb = static_cast<uint32_t>(atoi(next().c_str()));
        else if (a == "--cpus") c.cpus = atoi(next().c_str());
        else if (a == "--screen") { if (sscanf(next().c_str(), "%ux%u", &c.width, &c.height) != 2) return usage(a); o.screenGiven = c.forceScreen = true; }
        else if (a == "--no-network") c.network = false;
        else if (a == "--forward" || a == "--share" || a == "--share-read-only") {
            SavedMachine m;                            // the same rules as in a saved machine
            m.config = c;
            if (!m.change(a.substr(2), '+', next(), err)) return complain(err);
            c = m.config;
        }
        else if (a == "--no-clipboard") c.clipboard = false;
        else if (a == "--no-drives") c.drives = false;
        else if (a == "--no-gpu") c.gpu = false;
        else if (a == "--no-sound") c.sound = MachineConfig::Sound::Off;
        else if (a == "--silent") c.sound = MachineConfig::Sound::Silent;
        else if (a == "--sound-files") { c.sound = MachineConfig::Sound::Files; c.soundOut = next(); c.soundIn = next(); }
        else if (a == "--fullscreen") o.fullScreen = true;
        else if (a == "--headless") o.headless = true;
        else if (a == "--name") c.name = next();
        else if (a == "--log") o.log = next();
        else if (a == "--engine") { SavedMachine m; if (!m.set("engine", next(), err)) return complain(err); o.engine = m.engine; }
        else if (a == "--previous") c.pick = BootSource::Pick::Previous;
        else if (a == "--disc") c.pick = BootSource::Pick::Disc;
        else if (a == "--overlay") {
            std::string to = next(), from = next();
            return Disk::createOverlay(to, from, err) ? 0 : complain(err);
        } else if (a == "--send") {
            std::string name = next(), line, reply;
            while (i + 1 < argc) line += (line.empty() ? "" : " ") + next();
            if (!ControlServer::ask(ControlServer::pathFor(name), line, reply)) return complain(name + " is not running");
            puts(reply.c_str());
            return reply.rfind("error", 0) == 0;
        } else return usage(a);
    }
    o.title = c.name;
    o.matchWindow = !o.screenGiven;
    return -1;
}

std::string gb(uint64_t bytes)
{
    char b[32];
    snprintf(b, sizeof b, bytes < 100000000 ? "%.0f MB" : "%.1f GB", bytes < 100000000 ? bytes / 1e6 : bytes / 1e9);
    return b;
}

int list(const Store &s)
{
    auto all = s.list();
    if (all.empty()) { puts("No machines yet. Make one with: quinvm new NAME"); return 0; }
    size_t w = 4;
    for (auto &m : all) w = std::max(w, m.name.size());
    printf("%-*s  %-9s  %6s  %4s  %9s\n", static_cast<int>(w), "NAME", "STATE", "MEMORY", "CPUS", "DISK");
    for (auto &m : all) {
        std::string r, state = m.isTemplate ? "template" : SnapDisk::isSuspended(s.snapshots(m.id)) ? "saved" : "off";
        if (!m.isTemplate && ControlServer::ask(ControlServer::pathFor(m.id), "status", r, 2000)) state = r.rfind("ok paused", 0) == 0 ? "paused" : "running";
        printf("%-*s  %-9s  %4.3g G  %4d  %9s\n", static_cast<int>(w), m.name.c_str(), state.c_str(), m.config.memoryMb / 1024.0, m.config.cpus, gb(diskUse(m.config.disk)).c_str());
    }
    return 0;
}

bool applySettings(SavedMachine &m, const std::vector<std::string> &args, std::string &err)
{
    for (auto &a : args) {
        size_t eq = a.find('=');
        if (eq == std::string::npos || !eq) { err = "Not understood: " + a + ". Settings are written like memory=8G"; return false; }
        std::string k = a.substr(0, eq), v = a.substr(eq + 1);
        char how = k.back() == '+' || k.back() == '-' ? k.back() : 0;
        if (how) k.pop_back();
        if (k == "template") { err = "Use quinvm template to make one"; return false; }
        if ((k == "system" || k == "disk") && !v.empty()) if (std::string full = fullPath(v); !absolute(v) && !full.empty()) v = full;
        if ((k == "system" || k == "disk") && access(v.c_str(), R_OK)) { err = v + ": " + strerror(errno); return false; }
        if (k == "disk" && m.ownDisk) { err = "This machine has a disk of its own. Make a new machine for another disk."; return false; }
        if (!(how ? m.change(k, how, v, err) : m.set(k, v, err))) return false;
    }
    return true;
}

Progress terminalProgress()
{
    if (!isatty(2)) return {};
    return [last = -1](double p) mutable {
        int n = static_cast<int>(p * 100);
        if (n != last) { fprintf(stderr, "\rCopying the disk: %d%%%s", n, n == 100 ? "\n" : ""); last = n; }
        return true;
    };
}

int createCommand(Store &s, std::vector<std::string> a)
{
    std::string err, source, storage, name = a[0];
    a.erase(a.begin());
    auto from = Store::DiskFrom::Path;
    SavedMachine m;
    m.name = name;
    m.config = startConfig();
    m.config.forwards = {{s.freePort(8081), 80}};
    FoundQuin q = findQuin();
    m.config.iso = q.iso;
    for (size_t i = 0; i < a.size();) {
        if (a[i] != "--disk" && a[i] != "--copy" && a[i] != "--template" && a[i] != "--storage" && a[i] != "--fresh") { i++; continue; }
        if (i + 1 >= a.size()) return complain(a[i] + " needs a file or a name after it");
        if (a[i] == "--storage") storage = a[i + 1];
        else from = a[i] == "--disk" ? Store::DiskFrom::Path : a[i] == "--copy" ? Store::DiskFrom::Copy : a[i] == "--fresh" ? Store::DiskFrom::Fresh : Store::DiskFrom::Template;
        if (a[i] != "--storage") source = a[i + 1];
        a.erase(a.begin() + static_cast<long>(i), a.begin() + static_cast<long>(i) + 2);
    }
    if (from == Store::DiskFrom::Template) {           // as the template was, unless told otherwise
        SavedMachine t;
        if (!s.find(source, t, err)) return complain(err);
        auto ports = m.config.forwards;
        m = t;
        m.isTemplate = false;
        m.name = name;
        m.config.forwards = ports;
    }
    m.storage = storage;
    if (source.empty() && (q.disk.empty() || std::any_of(a.begin(), a.end(), [](auto &x) { return x.rfind("system=", 0) == 0; }))) { from = Store::DiskFrom::Fresh; source = std::to_string(kUsualDisk); }
    if (source.empty()) source = q.disk;
    if (!applySettings(m, a, err) || !(err = m.config.check()).empty()) return complain(err);
    if (!s.create(m, from, source, err, terminalProgress())) return complain(err);
    printf("%s is ready. Start it with: quinvm start %s\n", m.name.c_str(), m.id.c_str());
    return 0;
}

} // namespace

std::string windowProgram()
{
    std::string self = selfPath();
#ifdef _WIN32
    self.replace(self.rfind('/') + 1, std::string::npos, "quinvm.exe");
#endif
    return self;
}

MachineConfig startConfig()
{
    MachineConfig c;
    uint64_t mb = pcMemory(false) >> 20;
    c.memoryMb = static_cast<uint32_t>(std::clamp<uint64_t>(mb / 2 / 1024 * 1024, 2048, 8192));
    c.cpus = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 2, 1, 4);
    return c;
}

std::string engineProblem()
{
    std::string err;
    return Hypervisor::create(err) ? "" : err;
}

std::string memoryWarning(const SavedMachine &m)
{
    uint64_t have = pcMemory(true) >> 20;
    if (!have || m.config.memoryMb <= have) return "";
    char b[160];
    snprintf(b, sizeof b, "%s may use up to %.3g GB, and %.1f GB of this PC's memory is free right now.", m.name.c_str(), m.config.memoryMb / 1024.0, have / 1024.0);
    return b;
}

void prepare(const Store &s, const SavedMachine &m, Options &o)
{
    o.machine = m.config;
    o.title = m.name;
    o.log = s.logFile(m.id);
    o.preview = s.preview(m.id);
    o.machine.snapshots = s.snapshots(m.id);
    o.fullScreen = m.fullScreen;
    o.engine = m.engine;
    o.matchWindow = m.size == SavedMachine::Size::Window;
    o.pcSize = m.size == SavedMachine::Size::Pc;
    o.screenGiven = o.machine.forceScreen = m.size == SavedMachine::Size::Fixed;
}

bool startMachine(const Store &s, const SavedMachine &m, const std::vector<std::string> &extra, std::string &err)
{
    if (m.isTemplate) { err = m.name + " is a template. Make a machine from it: quinvm clone"; return false; }
    if (isRunning(m.id)) { err = m.name + " is already running"; return false; }
    std::string self = windowProgram(), problem = s.problemFile(m.id);
    unlink(problem.c_str());
    std::vector<std::string> a{self, "run", m.id, "--background"};
    a.insert(a.end(), extra.begin(), extra.end());
    Process p;                                         // closing the terminal or the library does not end Quin
    if (!p.start({.args = a, .with = false, .output = Process::How::Nowhere, .errors = Process::How::Nowhere, .seconds = 0, .environment = {}}, err)) return false;
    auto said = [&] { std::ifstream f(problem); return std::string(std::istreambuf_iterator<char>(f), {}); };
    for (int i = 0; i < 600; i++) {
        std::string r;
        if (p.ended()) {
            err = said();
            if (err.empty()) err = !p.crash().empty() ? "QuinVM crashed while starting it (" + p.crash() + ")" : "It ended again at once. See: quinvm log " + m.id;
            return false;
        }
        if (ControlServer::ask(ControlServer::pathFor(m.id), "status", r, 2000) && (r.find("frames=0 exits=0") == std::string::npos || r.find(" gdb=waiting") != std::string::npos)) return true;
        usleep(50000);
    }
    err = "It did not start within 30 seconds. See: quinvm log " + m.id;
    return false;
}

bool stopMachine(const std::string &id, bool force, std::string &why, bool restart)
{
    std::string r, sock = ControlServer::pathFor(id);
    if (!ControlServer::ask(sock, "status", r)) { why = "It is not running"; return false; }
    if (!force && r.find(" gdb=") != std::string::npos) { why = r.find(" gdb=waiting") != std::string::npos ? "It waits for gdb." : "gdb works with it, and Quin may stand still. Leave gdb first."; return false; }
    if (!force && r.rfind("ok paused", 0) == 0) { std::string x; ControlServer::ask(sock, "resume", x); }        // it has to be awake to answer
    size_t up = r.find(" up=");
    // It listens a moment after it was started.
    for (int i = 0; !force && i < 50 && up != std::string::npos && atoi(r.c_str() + up + 4) < 10 && r.find(" link=yes") == std::string::npos; i++) {
        usleep(100000);
        if (!ControlServer::ask(sock, "status", r)) return true;
        up = r.find(" up=");
    }
    bool linked = !force && r.find(" link=yes") != std::string::npos;
    if (!linked) {
        if (!ControlServer::ask(sock, restart ? "restart" : "kill", r)) return !isRunning(id);
        for (int i = 0; !restart && i < 200 && isRunning(id); i++) usleep(50000);
        if (restart || !isRunning(id)) return true;
        why = "It does not stop";
        return false;
    }
    ControlServer::ask(sock, restart ? "shutdown restart" : "shutdown", r);
    for (int i = 0; i < 300; i++) {
        usleep(100000);
        if (!ControlServer::ask(sock, "answer", r)) return true;       // gone
        if (r.rfind("ok asking ", 0) == 0) { why = r.substr(10) + " may have unsaved work. Answer it in Quin's window, then Quin " + (restart ? "restarts." : "switches off."); return false; }
        if (r == "ok kept") { why = "Quin was told to keep running."; return false; }
        if (restart && (r == "ok going" || r.rfind("error", 0) == 0)) return true;
    }
    why = "Quin does not answer.";
    return false;
}

// Starts something in a running machine and waits for it.
static bool working(const SavedMachine &m, const std::string &line, std::string &err)
{
    std::string r, sock = ControlServer::pathFor(m.id);
    bool there = ControlServer::ask(sock, line, r);
    while (there && r.rfind("ok", 0) == 0 && r != "ok done") { usleep(50000); there = ControlServer::ask(sock, "work", r); }
    if (!there) { err = m.name + " was switched off meanwhile"; return false; }
    if (r != "ok done") { err = r.rfind("error: ", 0) == 0 ? r.substr(7) : r; return false; }
    return true;
}

bool takeSnapshot(const Store &s, const SavedMachine &m, const std::string &name, bool diskOnly, std::string &err)
{
    if (m.isTemplate) { err = m.name + " is a template and never changes"; return false; }
    if (isRunning(m.id)) return working(m, std::string("snapshot ") + (diskOnly ? "disk " : "all ") + name, err);
    if (m.config.disk.empty()) { err = m.name + " has no disk"; return false; }
    std::string at = s.snapshots(m.id);
    Snapshot made;
    auto d = SnapDisk::open(m.config.disk, at, err);
    if (!d || !d->begin(name, made, err)) return false;
    if (std::ifstream in(s.preview(m.id), std::ios::binary); in) std::ofstream(SnapDisk::picture(at, made.id), std::ios::binary) << in.rdbuf();
    return d->finish(made.id, false, err);
}

bool goBack(const Store &s, const SavedMachine &m, int id, std::string &err)
{
    if (isRunning(m.id)) return working(m, "back " + std::to_string(id), err);
    return startMachine(s, m, {"--snapshot", std::to_string(id)}, err);
}

bool forgetSnapshot(const Store &s, const SavedMachine &m, int id, std::string &err)
{
    if (isRunning(m.id)) return working(m, "forget " + std::to_string(id), err);
    auto d = SnapDisk::open(m.config.disk, s.snapshots(m.id), err);
    return d && d->remove(id, err);
}

bool putAway(const Store &s, const SavedMachine &m, std::string &err)
{
    if (!isRunning(m.id)) { err = m.name + " is not running"; return false; }
    if (!working(m, "save", err) && !SnapDisk::isSuspended(s.snapshots(m.id))) return false;     // it may be gone before it can answer
    for (int i = 0; i < 200 && isRunning(m.id); i++) usleep(50000);
    err.clear();
    return true;
}

static int snapshotCommands(const Store &s, const SavedMachine &m, const std::string &op, std::vector<std::string> a)
{
    std::string err;
    if (op == "save") {
        if (!a.empty()) return complain("Not understood: " + a[0]);
        if (!putAway(s, m, err)) return complain(err);
        printf("%s is put away. quinvm start %s goes on from here\n", m.name.c_str(), m.id.c_str());
        return 0;
    }
    if (op == "snapshot") {
        std::string name;
        bool diskOnly = false;
        for (auto &x : a) if (x == "--disk-only") diskOnly = true; else name += (name.empty() ? "" : " ") + x;
        if (!takeSnapshot(s, m, name, diskOnly, err)) return complain(err);
        int id = 0;
        for (auto &x : SnapDisk::read(s.snapshots(m.id))) id = std::max(id, x.id);
        printf("Snapshot %d is made\n", id);
        return 0;
    }
    auto all = SnapDisk::read(s.snapshots(m.id));
    if (op == "snapshots") {
        if (all.empty()) { puts("No snapshots yet. Make one with: quinvm snapshot NAME"); return 0; }
        for (auto &x : all) {
            char when[32];
            time_t t = x.time;
            tm l{};
            localTime(t, l);
            strftime(when, sizeof when, "%Y-%m-%d %H:%M", &l);
            printf("%3d  %s  %8s  %-9s  %s\n", x.id, when, gb(x.bytes).c_str(), x.lost ? "unusable" : x.memory ? "running" : "disk", x.name.c_str());
        }
        for (auto &x : all) if (x.lost) { puts("Unusable: the disk was changed by something else than QuinVM after them, or this PC's disk was full."); break; }
        return 0;
    }
    bool yes = a.size() == 2 && a[1] == "--yes";
    int id = a.empty() ? 0 : atoi(a[0].c_str());
    const Snapshot *x = nullptr;
    for (auto &y : all) if (y.id == id) x = &y;
    if (!x || (a.size() != 1 && !yes)) return complain("Which snapshot? quinvm snapshots " + m.id + " shows their numbers.");
    if (op == "back") {
        if (!yes) {
            if (!isatty(0)) return complain("What " + m.name + " is now would be lost. To go back, add --yes");
            printf("Go back to snapshot %d? What %s is now is lost, unless you make a snapshot of it first. [y/N] ", id, m.name.c_str());
            std::string answer;
            std::getline(std::cin, answer);
            if (answer != "y" && answer != "yes") return 1;
        }
        if (!goBack(s, m, id, err)) return complain(err);
        printf("%s went back to snapshot %d\n", m.name.c_str(), id);
        return 0;
    }
    return forgetSnapshot(s, m, id, err) ? 0 : complain(err);
}

// Follows a copy until it has ended, with its progress in the terminal.
static int follow(const SavedMachine &m, const std::string &line)
{
    std::string r, sock = ControlServer::pathFor(m.id);
    if (!ControlServer::ask(sock, line, r)) return complain(m.name + " is not running");
    if (r.rfind("ok ", 0)) return complain(r.rfind("error: ", 0) == 0 ? r.substr(7) : r);
    std::string id = r.substr(3);
    bool tty = isatty(2), shown = false;
    for (;;) {
        if (!ControlServer::ask(sock, "job " + id, r)) return complain(m.name + " was switched off meanwhile");
        unsigned long long n = 0, all = 0;
        if (sscanf(r.c_str(), "ok running %llu %llu", &n, &all) < 1) break;
        if (tty && n) { fprintf(stderr, all ? "\r%s of %s   " : "\r%s   ", gb(n).c_str(), gb(all).c_str()); shown = true; }
        usleep(100000);
    }
    if (shown) fputs("\r                              \r", stderr);
    if (r.rfind("ok done", 0)) return complain(r.rfind("error: ", 0) == 0 ? r.substr(7) : r);
    if (r.size() > 8) puts(("Copied to " + r.substr(8)).c_str()); else puts("Copied");
    return 0;
}

static std::string inQuin(const std::string &p) { return !p.empty() && p[0] == '/' ? p : "/home/user/" + p; }

static int copyFiles(const SavedMachine &m, const std::string &op, std::vector<std::string> a)
{
    std::string line, b;
    if (op == "get") {
        if (a.empty() || a.size() > 2) return complain("quinvm get NAME FILE [FOLDER]");
        if ((b = fullPath(a.size() > 1 ? a[1] : ".")).empty()) return complain(a[1] + ": " + strerror(errno));
        line = "get " + inQuin(a[0]) + "\t" + b;
    } else {
        std::string to = "Downloads";
        if (a.size() > 1 && a[a.size() - 2] == "--to") { to = a.back(); a.resize(a.size() - 2); }
        if (a.empty()) return complain("quinvm put NAME FILE... [--to FOLDER]");
        line = "put " + inQuin(to);
        for (auto &f : a) { if ((b = fullPath(f)).empty()) return complain(f + ": " + strerror(errno)); line += "\t" + b; }
    }
    if (line.find('\n') != std::string::npos) return complain("A name with a line break in it cannot be copied this way");
    return follow(m, line);
}

#ifdef _WIN32
// The folder of this program in the user's own PATH. The installer lets us do it: its own texts end after 1024 letters, and a
// PATH cut off there would be a disaster.
int install(bool undo)
{
    std::wstring self = wide(selfPath()), path(32768, 0);
    std::replace(self.begin(), self.end(), L'/', L'\\');
    self.resize(self.rfind(L'\\'));
    HKEY k;
    if (LSTATUS e = RegCreateKeyExW(HKEY_CURRENT_USER, L"Environment", 0, nullptr, 0, KEY_READ | KEY_WRITE, nullptr, &k, nullptr)) return complain("The settings of this Windows account cannot be changed: error " + std::to_string(e));
    DWORD type = REG_EXPAND_SZ, n = static_cast<DWORD>(path.size() * 2 - 2);
    LSTATUS e = RegQueryValueExW(k, L"Path", nullptr, &type, reinterpret_cast<BYTE *>(path.data()), &n);
    if ((e && e != ERROR_FILE_NOT_FOUND) || (!e && type != REG_SZ && type != REG_EXPAND_SZ)) { RegCloseKey(k); return complain("The PATH of this Windows account cannot be read: error " + std::to_string(e)); }
    if (e) { path.clear(); type = REG_EXPAND_SZ; }
    path = path.c_str();
    std::vector<std::wstring> all;
    std::wistringstream parts(path);
    for (std::wstring x; std::getline(parts, x, L';');) if (!x.empty() && _wcsicmp(x.c_str(), self.c_str())) all.push_back(x);
    if (!undo) all.push_back(self);
    std::wstring now;
    for (auto &x : all) now += (now.empty() ? L"" : L";") + x;
    e = now == path ? 0 : now.empty() ? RegDeleteValueW(k, L"Path") : RegSetValueExW(k, L"Path", 0, type, reinterpret_cast<const BYTE *>(now.c_str()), static_cast<DWORD>(now.size() * 2 + 2));
    RegCloseKey(k);
    if (e) return complain("The PATH of this Windows account cannot be changed: error " + std::to_string(e));
    SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"Environment"), SMTO_ABORTIFHUNG, 2000, nullptr);
    puts(undo ? "The quinvm command is gone" : "A new terminal knows the quinvm command");
    return 0;
}
#else
int install(bool undo)
{
    const char *home = getenv("HOME");
    if (!home) return complain("There is no home folder");
    std::string dir = std::string(home) + "/.local/bin", link = dir + "/quinvm", self = selfPath();
    struct stat st{};
    if (undo) {
        if (!lstat(link.c_str(), &st) && S_ISLNK(st.st_mode) && fullPath(link) == fullPath(self)) unlink(link.c_str());
        return 0;
    }
    mkdir((std::string(home) + "/.local").c_str(), 0755);
    mkdir(dir.c_str(), 0755);
    if (!lstat(link.c_str(), &st)) {
        if (!S_ISLNK(st.st_mode)) return complain(link + " is there already and is not QuinVM's");
        unlink(link.c_str());
    }
    if (symlink(self.c_str(), link.c_str())) return complain(link + ": " + strerror(errno));
    printf("%s now starts QuinVM\n", link.c_str());
    const char *path = getenv("PATH");
    if (!path || (std::string(":") + path + ":").find(":" + dir + ":") == std::string::npos) puts("That folder is not in this terminal's PATH yet: log out and in once.");
    return 0;
}
#endif

int parseOptions(int argc, char **argv, Options &o)
{
    if (argc < 2) return -2;
    std::string op = argv[1], err;
    if (op == "help" || op == "--help" || op == "-h") { fputs(kHelp, stdout); return 0; }
    if (op.rfind("-", 0) == 0) return legacy(argc, argv, o);
    std::vector<std::string> a(argv + 2, argv + argc);
    Store s;
    if (op == "list" || op == "ls") return list(s);
    if (op == "install") return install(!a.empty() && a[0] == "--undo");
    if (op == "place") {
        bool file = a.size() == 2 && a[0] == "--to";   // for the installer, which reads letters like é only from a file in UTF-16
        if (!a.empty() && !file && !setPlace(a[0], err)) return complain(err);
        std::string p = placeFolder();
#ifdef _WIN32
        std::replace(p.begin(), p.end(), '/', '\\');
        if (file) {
            std::wstring w = L"\xFEFF" + wide(p);
            std::ofstream f(std::filesystem::path(wide(a[1])), std::ios::binary);
            f.write(reinterpret_cast<const char *>(w.data()), static_cast<std::streamsize>(w.size() * 2));
            return f ? 0 : 1;
        }
#endif
        puts(p.c_str());
        return 0;
    }
    if (op == "engine") { std::string p = engineProblem(); puts(p.empty() ? "QuinVM's own engine works on this PC" : p.c_str()); return !p.empty(); }
    if (op == "check") return checkPc(a.empty() ? "" : a[0]);
    static const std::vector<std::string> kNamed{"new", "start", "run", "stop", "restart", "pause", "resume", "save", "snapshot", "snapshots", "back", "forget", "show", "set", "clone", "template", "delete",
        "log", "screenshot", "put", "get", "copy", "paste", "key", "type", "click", "dclick", "rclick", "down", "up", "move", "wheel", "status",
        "develop", "rebuild", "gdb", "where", "stats"};
    if (std::find(kNamed.begin(), kNamed.end(), op) == kNamed.end()) return complain("Not understood: " + op + ". quinvm help lists everything.");
    if (a.empty()) return complain("Which machine? quinvm list shows them.");
    if (op == "new") return createCommand(s, a);
    SavedMachine m, made;
    if (!s.find(a[0], m, err)) return complain(err);
    a.erase(a.begin());

    if (op == "run" || op == "start") {
        for (size_t i = 0; i < a.size(); i++)
            if (a[i] != "--fullscreen" && a[i] != "--headless" && a[i] != "--background" && a[i] != "--previous" && a[i] != "--disc" && a[i] != "--fresh" && a[i] != "--gdb" && !((a[i] == "--engine" || a[i] == "--snapshot") && ++i < a.size())) return complain("Not understood: " + a[i]);
        if (op == "start") {
            if (auto w = memoryWarning(m); !w.empty()) fprintf(stderr, "%s\n", w.c_str());
            bool away = SnapDisk::isSuspended(s.snapshots(m.id)) && std::find(a.begin(), a.end(), "--fresh") == a.end();
            if (!startMachine(s, m, a, err)) return complain(err + (away ? ". To start Quin anew without what was put away: quinvm start " + m.id + " --fresh" : ""));
            if (std::find(a.begin(), a.end(), "--gdb") != a.end()) printf("%s waits for gdb: quinvm gdb %s\n", m.name.c_str(), m.id.c_str());
            else printf("%s is running\n", m.name.c_str());
            return 0;
        }
        if (m.isTemplate) return complain(m.name + " is a template. Make a machine from it: quinvm clone");
        prepare(s, m, o);
        for (size_t i = 0; i < a.size(); i++) {
            if (a[i] == "--fullscreen") o.fullScreen = true;
            else if (a[i] == "--headless") o.headless = true;
            else if (a[i] == "--background") o.problem = s.problemFile(m.id);
            else if (a[i] == "--previous") o.machine.pick = BootSource::Pick::Previous;
            else if (a[i] == "--disc") o.machine.pick = BootSource::Pick::Disc;
            else if (a[i] == "--fresh") o.machine.fresh = true;
            else if (a[i] == "--gdb") { o.machine.gdb = ControlServer::pathFor(m.id); o.machine.gdb.replace(o.machine.gdb.rfind('.'), std::string::npos, ".gdb"); }
            else if (a[i] == "--snapshot") o.machine.snapshot = atoi(a[++i].c_str());
            else if (a[i] == "--engine") { if (!m.set("engine", a[++i], err)) return complain(err); o.engine = m.engine; }
        }
        // Not while it runs: that log is in use.
        if (isRunning(m.id)) return fail(o, m.name + " is already running");
        rename(o.log.c_str(), (s.folder(m.id) + "/log.old.txt").c_str());
        o.logToo = o.problem.empty();                  // started in a terminal: the log goes there as well
        return -1;
    }
    if (op == "stop" || op == "restart") {
        bool force = a.size() == 1 && a[0] == "--force";
        if (!a.empty() && !force) return complain("Not understood: " + a[0]);
        if (!isRunning(m.id)) return complain(m.name + " is not running");
        if (stopMachine(m.id, force, err, op == "restart")) return 0;
        return complain(err + " To pull the plug: quinvm " + op + " " + m.id + " --force");
    }
    if (op == "save" || op == "snapshot" || op == "snapshots" || op == "back" || op == "forget") return snapshotCommands(s, m, op, a);
    if (op == "put" || op == "get") return copyFiles(m, op, a);
    if (op == "show") {
        fputs(m.text().c_str(), stdout);
        printf("\n# folder: %s\n# disk: %s (%s)\n# state: %s\n", s.folder(m.id).c_str(), m.config.disk.c_str(), gb(diskUse(m.config.disk)).c_str(), isRunning(m.id) ? "running" : "off");
        return 0;
    }
    if (op == "set") {
        if (a.empty()) return complain("Which setting? For example: quinvm set " + m.id + " memory=8G");
        if (!applySettings(m, a, err) || !(err = m.config.check()).empty() || !s.save(m, err)) return complain(err);
        if (std::all_of(a.begin(), a.end(), [](auto &x) { return x.rfind("build=", 0) == 0; })) puts("Saved.");
        else if (isRunning(m.id)) puts("Saved. It applies the next time the machine starts.");
        else if (SnapDisk::isSuspended(s.snapshots(m.id))) puts("Saved. It applies after Quin was switched off once: what was put away goes on as it was.");
        return 0;
    }
    if (op == "clone" || op == "template") {
        if (a.size() != 1) return complain("quinvm " + op + " NAME NEW-NAME");
        bool ok = op == "clone" ? s.clone(m, a[0], made, err, terminalProgress()) : s.makeTemplate(m, a[0], made, err, terminalProgress());
        if (!ok) return complain(err);
        printf("%s is ready\n", made.name.c_str());
        return 0;
    }
    if (op == "delete") {
        if (!s.mayRemove(m, err)) return complain(err);
        if (a.empty()) {
            if (!isatty(0)) return complain("To delete " + m.name + " for good, add --yes");
            if (m.ownDisk) printf("Delete %s for good, with its disk (%s)? [y/N] ", m.name.c_str(), gb(diskUse(m.config.disk)).c_str());
            else printf("Delete %s for good? Its disk %s stays. [y/N] ", m.name.c_str(), m.config.disk.c_str());
            std::string answer;
            std::getline(std::cin, answer);
            if (answer != "y" && answer != "yes") return 1;
        } else if (a.size() != 1 || a[0] != "--yes") return complain("Not understood: " + a[0]);
        return s.remove(m, err) ? 0 : complain(err);
    }
    if (op == "log") return logCommand(s, m, a);
    if (op == "rebuild") return rebuildCommand(s, m, a);
    if (op == "gdb") return gdbCommand(m, a);
    if (op == "stats") return statsCommand(m, a);
    if (op == "develop") { o.develop = m.id; return -3; }
    // Everything else goes to the running machine as it is.
    if (op == "screenshot") {
        if (a.size() != 1) return complain("quinvm screenshot NAME FILE.png");
        if (!absolute(a[0])) a[0] = fullPath(".") + "/" + a[0];
    }
    std::string line = op, reply;
    for (auto &x : a) line += " " + x;
    if (!ControlServer::ask(ControlServer::pathFor(m.id), line, reply)) return complain(m.name + " is not running");
    if (reply.rfind("error: ", 0) == 0) return complain(reply.substr(7));
    if (reply.size() > 3) puts(reply.substr(3).c_str());
    return 0;
}

// ── running ─────────────────────────────────────────────────────────────────

int fail(const Options &o, const std::string &why)
{
    if (o.problem.empty()) return complain(why);
    std::ofstream(o.problem) << why;
    return 1;
}

void writeLog(FILE *f, bool too, const char *s, size_t n)
{
    fwrite(s, 1, n, f);
    fflush(f);
#ifdef _WIN32
    if (too && f != stdout) { fwrite(s, 1, n, stdout); fflush(stdout); }
#else
    (void)too;                                         // openLog() sees to it
#endif
}

FILE *openLog(const Options &o)
{
    FILE *f = o.log.empty() ? stdout : openFile(o.log, 'w');
    // Nobody reads the terminal of a machine in the background: what the libraries say belongs in its log.
    if (f && !o.problem.empty()) { setvbuf(f, nullptr, _IOLBF, 0); dup2(fileno(f), 2); }
#ifndef _WIN32                                          // there the terminal is served by Machine::onLog alone, see below
    if (f && o.logToo) {
        cookie_io_functions_t io{};
        io.write = [](void *file, const char *s, size_t n) {
            fwrite(s, 1, n, static_cast<FILE *>(file));
            fflush(static_cast<FILE *>(file));
            fwrite(s, 1, n, stdout);
            fflush(stdout);
            return static_cast<ssize_t>(n);
        };
        if (FILE *both = fopencookie(f, "w", io)) f = both;
    }
#endif
    return f;
}

#ifdef _WIN32
// Ctrl+C, a closed terminal, and the user signing out.
static std::mutex g_stopM;
static std::condition_variable g_stopCv;
static int g_stops = 0;
static std::atomic<bool> g_stopping{false};
static BOOL WINAPI consoleEvent(DWORD what)
{
    if (!g_stopping) return FALSE;                     // nobody listens yet: end at once
    { std::lock_guard g(g_stopM); g_stops++; }
    g_stopCv.notify_all();
    if (what != CTRL_C_EVENT && what != CTRL_BREAK_EVENT) Sleep(INFINITE);     // the program ends when this returns; Windows gives it a few seconds
    return TRUE;
}

void blockSignals() {}
void unblockSignals() { g_stopping = false; }

void onStopSignal(std::function<bool()> ask, std::function<void()> stop)
{
    g_stopping = true;
    SetConsoleCtrlHandler(consoleEvent, TRUE);
    std::thread([ask = std::move(ask), stop = std::move(stop)] {
        std::unique_lock g(g_stopM);
        g_stopCv.wait(g, [] { return g_stops > 0; });
        g.unlock();
        bool asked = ask();
        g.lock();
        if (asked) g_stopCv.wait_for(g, std::chrono::seconds(20), [] { return g_stops > 1; });
        g.unlock();
        stop();
    }).detach();
}
#else
static sigset_t stopSignals()
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    return set;
}

void blockSignals() { sigset_t set = stopSignals(); pthread_sigmask(SIG_BLOCK, &set, nullptr); }
void unblockSignals() { sigset_t set = stopSignals(); pthread_sigmask(SIG_UNBLOCK, &set, nullptr); }

void onStopSignal(std::function<bool()> ask, std::function<void()> stop)
{
    blockSignals();
    std::thread([set = stopSignals(), ask = std::move(ask), stop = std::move(stop)] {
        int s;
        sigwait(&set, &s);
        timespec t{20, 0};
        if (ask()) sigtimedwait(&set, nullptr, &t);
        stop();
    }).detach();
}
#endif

// The library's picture of a machine that is off. Not often: it copies a whole screen from the graphics card.
void keepPreview(Machine &vm, const std::string &path, std::atomic<bool> &end)
{
    std::string err;
    for (int tenths = 0; !end; tenths++) {
        if (tenths == 80 || (tenths > 80 && tenths % 1200 == 0)) vm.screen.savePng(path, err, 1120);
        usleep(100000);
    }
}

// QEMU knows nothing of the snapshots, and whatever it writes makes them useless.
bool qemuMay(const Options &o, std::string &err)
{
    const std::string &at = o.machine.snapshots;
    if (at.empty()) return true;
    if (o.machine.snapshot) err = "Snapshots need QuinVM's own engine";
    else if (SnapDisk::isSuspended(at) && !o.machine.fresh) err = o.title + " was put away while it ran, and only QuinVM's own engine can go on from there. With --fresh Quin starts anew";
    else if (!SnapDisk::read(at).empty()) err = o.title + " has snapshots, and with QEMU they would become useless. Delete them first, or use QuinVM's own engine";
    else { if (o.machine.fresh) SnapDisk::dropSuspended(at); return true; }
    return false;
}

int runPlain(Options &o)
{
    std::string err;
    if (o.engine == SavedMachine::Engine::Qemu) {
        if (!qemuMay(o, err)) return fail(o, err);
        static std::atomic<int> quit{0};
        onStopSignal([] { quit = 1; return true; }, [] { quit = 2; });
        // QEMU writes the log itself, and wants a file.
        QemuRun r{o.machine, o.title, o.log.empty() || o.logToo ? "/dev/stdout" : o.log, o.fullScreen, o.headless};
        return runQemu(r, [] { return quit.load(); }, err) ? 0 : fail(o, err);
    }
    FILE *out = openLog(o);
    if (!out) return fail(o, o.log + ": " + strerror(errno));
    blockSignals();
    Machine vm(o.machine);
    vm.onLog = [out, too = o.logToo](const char *s, size_t n) { writeLog(out, too, s, n); };
    onStopSignal([&vm] { return vm.link.shutdown(false); }, [&vm] { vm.stop(); });
    ControlServer control(vm, ControlServer::pathFor(o.machine.name));
    if (!control.start(err)) return fail(o, err);
    std::atomic<bool> end{false};
    std::thread preview;
    if (!o.preview.empty()) preview = std::thread([&] { keepPreview(vm, o.preview, end); });
    bool ok = vm.run();
    end = true;
    if (preview.joinable()) preview.join();
    return ok ? 0 : fail(o, vm.error());
}

} // namespace qv
