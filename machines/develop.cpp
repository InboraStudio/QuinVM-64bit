#include "develop.h"
#include "../engine/control.h"
#include "../engine/pc.h"
#include "launch.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#ifndef _WIN32
#include <spawn.h>
#include <sys/file.h>
#include <sys/wait.h>
#endif

namespace qv {

namespace {
int complain(const std::string &why) { fprintf(stderr, "%s\n", why.c_str()); return 1; }
std::string lower(std::string s) { for (char &c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c))); return s; }

std::string shellWord(const std::string &s)
{
    std::string o = "'";
    for (char c : s) if (c == '\'') o += "'\\''"; else o += c;
    return o + "'";
}
}

// ── building ────────────────────────────────────────────────────────────────

bool buildPlan(const SavedMachine &m, BuildPlan &p, std::string &err)
{
    const std::string &from = m.config.kernel.empty() ? m.config.iso : m.config.kernel;
    p = {};
    for (size_t i = from.rfind('/'); i != std::string::npos && i; i = from.rfind('/', i - 1))
        if (std::string d = from.substr(0, i); !access((d + "/Makefile").c_str(), R_OK) && !access((d + "/kernel").c_str(), X_OK)) { p.folder = d; break; }
    p.command = m.build;
    if (p.folder.empty() && p.command.empty()) { err = m.name + " does not use a Quin that is built on this PC. Tell QuinVM how: quinvm set " + m.id + " build=\"cd FOLDER && make iso\""; return false; }
    if (p.folder.empty()) p.folder = "/";
    // Neither touches Quin's disk.
    if (p.command.empty()) p.command = "make -j" + std::to_string(std::max(1u, std::thread::hardware_concurrency())) + " " + (m.config.kernel.empty() ? "iso" : shellWord(from.substr(p.folder.size() + 1)));
    return true;
}

std::string buildLog(const Store &s, const SavedMachine &m) { return s.folder(m.id) + "/build.txt"; }

bool building(const Store &s, const SavedMachine &m)
{
    int fd = open(buildLog(s, m).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    bool busy = flock(fd, LOCK_SH | LOCK_NB) < 0;
    close(fd);
    return busy;
}

#ifdef _WIN32
bool rebuild(const Store &, const SavedMachine &, bool, std::string &err) { err = "Quin is built on Linux. Build it there and start the machine with the new disc"; return false; }
#else
static volatile pid_t g_build = 0;

bool rebuild(const Store &s, const SavedMachine &m, bool quiet, std::string &err)
{
    BuildPlan p;
    if (m.isTemplate) { err = m.name + " is a template. Make a machine from it: quinvm clone"; return false; }
    if (!buildPlan(m, p, err)) return false;
    // A new file each time, for who reads along. The old one stays locked too, for who has it open.
    std::string path = buildLog(s, m), fresh = path + ".new";
    struct Close { int fd; ~Close() { if (fd >= 0) close(fd); } } old{open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644)};
    if (old.fd < 0) { err = path + ": " + strerror(errno); return false; }
    struct stat had{}, now{};
    if (flock(old.fd, LOCK_EX | LOCK_NB) < 0 || fstat(old.fd, &had) || stat(path.c_str(), &now) || had.st_ino != now.st_ino) { err = "It is being built already"; return false; }
    Close made{open(fresh.c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)};
    int log = made.fd;
    if (log < 0 || flock(log, LOCK_EX | LOCK_NB) < 0 || rename(fresh.c_str(), path.c_str()) < 0) { err = path + ": " + strerror(errno); return false; }
    auto say = [&](const std::string &t) { if (write(log, t.data(), t.size()) < 0) {} if (!quiet && write(1, t.data(), t.size()) < 0) {} };
    say("[QuinVM] In " + p.folder + ": " + p.command + "\n");
    auto began = std::chrono::steady_clock::now();
    int pipes[2];
    if (pipe2(pipes, O_CLOEXEC) < 0) { err = strerror(errno); return false; }
    std::string run = "cd " + shellWord(p.folder) + " && " + p.command;
    const char *argv[] = {"/bin/sh", "-c", run.c_str(), nullptr};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, pipes[1], 1);
    posix_spawn_file_actions_adddup2(&fa, pipes[1], 2);
    posix_spawn_file_actions_addclosefrom_np(&fa, 3);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
    posix_spawnattr_setpgroup(&at, 0);                 // so that stopping it stops everything it started
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETPGROUP);
    pid_t pid = -1;
    int e = posix_spawn(&pid, argv[0], &fa, &at, const_cast<char **>(argv), environ);
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&at);
    close(pipes[1]);
    if (e) { close(pipes[0]); err = std::string("The build could not be started: ") + strerror(e); return false; }
    g_build = pid;
    struct sigaction stop{}, oldInt{}, oldTerm{};
    stop.sa_handler = [](int) { if (g_build > 0) kill(-g_build, SIGTERM); };
    sigaction(SIGINT, &stop, &oldInt);
    sigaction(SIGTERM, &stop, &oldTerm);
    char b[8192];
    for (ssize_t n; (n = read(pipes[0], b, sizeof b)) > 0 || (n < 0 && errno == EINTR);) if (n > 0) say(std::string(b, static_cast<size_t>(n)));
    close(pipes[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    g_build = 0;
    sigaction(SIGINT, &oldInt, nullptr);
    sigaction(SIGTERM, &oldTerm, nullptr);
    auto seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - began).count();
    bool ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
    if (!ok) {
        err = WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM ? "The build was stopped" : "The build failed";
        say("[QuinVM] " + err + ". " + m.name + (isRunning(m.id) ? " runs on as before\n" : " was not started\n"));
        return false;
    }
    say("[QuinVM] Built in " + (seconds ? std::to_string(seconds) + " s\n" : "less than a second\n"));

    std::string r, sock = ControlServer::pathFor(m.id);
    std::vector<std::string> disc;
    if (m.config.kernel.empty()) disc.push_back("--disc");             // the new one, although an update may be installed on the disk
    bool started = false;
    if (!ControlServer::ask(sock, "status", r)) {
        if (SnapDisk::isSuspended(s.snapshots(m.id))) err = m.name + " was put away while it ran, and would go on with the old version. To give that up and use the new one: quinvm start " + m.id + " --fresh";
        else started = startMachine(s, m, disc, err);
    } else if (r.find("engine=qemu") != std::string::npos) {
        started = stopMachine(m.id, false, err) && startMachine(s, m, {"--engine", "qemu"}, err);
    } else {
        if (!disc.empty()) ControlServer::ask(sock, "disc", r);
        started = stopMachine(m.id, false, err, true);
    }
    say("[QuinVM] " + (started ? m.name + " starts with it" : "Not restarted. " + err) + "\n");
    return started;
}

#endif

int rebuildCommand(const Store &s, const SavedMachine &m, const std::vector<std::string> &a)
{
    std::string err;
    bool quiet = a.size() == 1 && a[0] == "--quiet";
    if (!a.empty() && !quiet) return complain("Not understood: " + a[0]);
    if (rebuild(s, m, quiet, err)) return 0;
    return complain(err);
}

// ── gdb ─────────────────────────────────────────────────────────────────────

bool gdbArguments(const SavedMachine &m, std::vector<std::string> &args, std::string &err)
{
    std::string r;
    if (!ControlServer::ask(ControlServer::pathFor(m.id), "gdb", r, 15000)) { err = m.name + " is not running. To follow it from its first instruction: quinvm start " + m.id + " --gdb"; return false; }
    if (r.rfind("ok ", 0)) { err = r.rfind("error: ", 0) == 0 ? r.substr(7) : r; return false; }
    size_t t = r.find('\t');
    std::string socket = r.substr(3, t - 3), kernel = t == std::string::npos ? "" : r.substr(t + 1);
    args = {"gdb", "-q"};
    if (!kernel.empty()) args.push_back(kernel);
    BuildPlan p;
    std::string none;
    if (buildPlan(m, p, none) && p.folder != "/") { args.push_back("-ex"); args.push_back("directory " + p.folder); }
    args.push_back("-ex");
    args.push_back("target remote " + socket);
    return true;
}

int gdbCommand(const SavedMachine &m, std::vector<std::string> extra)
{
    std::string err;
    std::vector<std::string> a;
    if (!gdbArguments(m, a, err)) return complain(err);
    if (a[2][0] == '-') fprintf(stderr, "The file of the kernel that runs was not found, so gdb knows no names and no lines.\n");
    a.insert(a.end(), extra.begin(), extra.end());
    std::vector<char *> argv;
#ifdef _WIN32
    for (auto &x : a) if (x.find_first_of(" \t") != std::string::npos) x = "\"" + x + "\"";       // it joins them without looking
    for (auto &x : a) argv.push_back(x.data());
    argv.push_back(nullptr);
    intptr_t r = _spawnvp(_P_WAIT, "gdb", argv.data());
    if (r >= 0) return static_cast<int>(r);
    return complain(errno == ENOENT ? "gdb was not found. It comes with MSYS2, for example" : std::string("gdb: ") + strerror(errno));
#else
    for (auto &x : a) argv.push_back(x.data());
    argv.push_back(nullptr);
    execvp("gdb", argv.data());
    return complain(errno == ENOENT ? "gdb is not installed. Install it with: sudo apt install gdb" : std::string("gdb: ") + strerror(errno));
#endif
}

// ── the log ─────────────────────────────────────────────────────────────────

LogKind logKind(const std::string &l)
{
    bool ours = l.rfind("[QuinVM]", 0) == 0;
    if (ours) for (const char *w : {"crash in ", "  called by ", "  on the stack: ", "  built into "}) if (l.compare(9, strlen(w), w) == 0) return LogKind::Problem;
    for (const char *w : {"PANIC", "*** KERNEL", "[EXC]", "[FAULT]", "[PF]", "[OOM]", "[WP]", "[CANARY] RIP", "  RIP    :", "  Trace  :", "  Vector :", "  CR2    :"})
        if (l.find(w) != std::string::npos) return LogKind::Problem;
    std::string s = lower(l);
    for (const char *w : {"error", "failed", "failure", "corrupt", "timed out", "timeout"})
        if (size_t i = s.find(w); i != std::string::npos && (!i || !isalnum(static_cast<unsigned char>(s[i - 1]))) && s.compare(0, i, "no ") && (i < 3 || s.compare(i - 3, 3, "no ")) && (i < 2 || s.compare(i - 2, 2, "0 "))) return LogKind::Problem;
    return ours ? LogKind::Ours : LogKind::Plain;
}

int logCommand(const Store &s, const SavedMachine &m, const std::vector<std::string> &args)
{
    bool follow = false, problems = false, build = false;
    std::vector<std::string> only;
    for (size_t i = 0; i < args.size(); i++) {
        if (args[i] == "-f") follow = true;
        else if (args[i] == "--problems") problems = true;
        else if (args[i] == "--build") build = true;
        else if (args[i] == "--only" && i + 1 < args.size()) only.push_back(lower(args[++i]));
        else return complain("Not understood: " + args[i]);
    }
    std::string path = build ? buildLog(s, m) : s.logFile(m.id), line;
    FILE *f = openFile(path, 'r');
    if (!f) return complain(m.name + (build ? " was not built with QuinVM yet" : " has not run yet"));
    auto show = [&] {
        bool yes = !problems || logKind(line) == LogKind::Problem;
        std::string l = only.empty() ? "" : lower(line);
        for (auto &o : only) yes = yes && l.find(o) != std::string::npos;
        if (yes) fwrite(line.data(), 1, line.size(), stdout);
        line.clear();
    };
    char b[8192];
    for (;;) {
        for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;)
            for (char *p = b, *e = b + n; p < e;) {
                auto *nl = static_cast<char *>(memchr(p, '\n', static_cast<size_t>(e - p)));
                line.append(p, nl ? nl + 1 : e);
                p = nl ? nl + 1 : e;
                if (nl) show();
            }
        if (!follow && !line.empty()) show();
        if (fflush(stdout)) return 1;
        if (!follow) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        clearerr(f);
        struct stat now{}, had{};                      // the next run and the next build begin a new file
        if (!stat(path.c_str(), &now) && !fstat(fileno(f), &had)) {
            if (now.st_ino != had.st_ino) { fclose(f); line.clear(); if (!(f = openFile(path, 'r'))) return 1; }
            else if (had.st_size < static_cast<int64_t>(ftell(f))) { rewind(f); line.clear(); }
        }
    }
    fclose(f);
    return 0;
}

// ── figures ─────────────────────────────────────────────────────────────────

bool askFigures(const std::string &id, Figures &f, std::string &err)
{
    std::string r;
    if (!ControlServer::ask(ControlServer::pathFor(id), "stats", r, 3000)) { err = "It is not running"; return false; }
    if (r.rfind("ok ", 0)) { err = r.rfind("error: ", 0) == 0 ? r.substr(7) : r; return false; }
    auto get = [&](const char *key) { size_t i = r.find(std::string(" ") + key + "="); return i == std::string::npos ? 0.0 : strtod(r.c_str() + i + strlen(key) + 2, nullptr); };
    f = {get("up"), get("processor"), get("exits"), get("read"), get("written"), get("received"), get("sent"), get("frames"), {}};
    if (size_t i = r.find(" between="); i != std::string::npos)
        for (const char *p = r.c_str() + i + 9; *p;) { char *e; f.between.push_back(strtod(p, &e)); if (e == p) break; p = *e == ',' ? e + 1 : e; if (!*e || *e == ' ') break; }
    return true;
}

Rates between(const Figures &a, const Figures &b)
{
    Rates r;
    double s = b.up - a.up;
    if (s <= 0 || b.exits < a.exits || b.processor < a.processor || b.read < a.read || b.received < a.received) return r;
    r.seconds = s;
    auto rate = [&](double x, double y) { return std::max(0.0, (y - x) / s); };
    r.processor = rate(a.processor, b.processor);
    r.exits = rate(a.exits, b.exits);
    r.read = rate(a.read, b.read);
    r.written = rate(a.written, b.written);
    r.received = rate(a.received, b.received);
    r.sent = rate(a.sent, b.sent);
    r.frames = rate(a.frames, b.frames);
    double all = 0, seen = 0;
    size_t n = std::min(a.between.size(), b.between.size());
    for (size_t i = 0; i < n; i++) all += b.between[i] - a.between[i];
    for (size_t i = 0; i < n; i++) {
        double k = b.between[i] - a.between[i];
        if (k <= 0) continue;
        if (seen < all / 2 && seen + k >= all / 2) r.usual = static_cast<double>(i) + 0.5;
        seen += k;
        r.longest = static_cast<double>(i + 1);
    }
    return r;
}

std::string perSecond(double b)
{
    char t[32];
    if (b < 1000) snprintf(t, sizeof t, "%.0f B/s", b);
    else if (b < 1e6) snprintf(t, sizeof t, "%.0f kB/s", b / 1e3);
    else if (b < 1e9) snprintf(t, sizeof t, "%.1f MB/s", b / 1e6);
    else snprintf(t, sizeof t, "%.2f GB/s", b / 1e9);
    return t;
}

int statsCommand(const SavedMachine &m, const std::vector<std::string> &args)
{
    bool follow = args.size() == 1 && args[0] == "-f";
    if (!args.empty() && !follow) return complain("Not understood: " + args[0]);
    std::string err;
    Figures a, b;
    if (!askFigures(m.id, a, err)) return complain(m.name + ": " + err);
    printf("%8s %10s %8s %9s  %11s %11s  %11s %11s\n", "FRAMES/s", "LONGEST ms", "CPU %", "EXITS/s", "DISK READ", "WRITTEN", "RECEIVED", "SENT");
    do {
        fflush(stdout);
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (!askFigures(m.id, b, err)) return follow ? 0 : complain(m.name + ": " + err);
        Rates r = between(a, b);
        printf("%8.0f %10.0f %8.0f %9.0f  %11s %11s  %11s %11s\n", r.frames, r.longest, r.processor * 100, r.exits, perSecond(r.read).c_str(), perSecond(r.written).c_str(), perSecond(r.received).c_str(), perSecond(r.sent).c_str());
        a = b;
    } while (follow && !ferror(stdout));
    return 0;
}

} // namespace qv
