// check.cpp -- `quinvm check`: does QuinVM work on this PC? It starts Quin several times without a window, each time with
// more of it, and writes what happened to a file. Quin's own disk is not touched: each start has an empty one or none.
#include "launch.h"
#include "../engine/control.h"
#include "../engine/disk/disk.h"
#include "../engine/disk/snapshots.h"
#include "../engine/os.h"
#include "../engine/pc.h"
#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cpuid.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace qv {
namespace {

struct Check {
    std::string folder, iso;
    FILE *report = nullptr;
    int good = 0, bad = 0;

    void say(const char *f, ...) __attribute__((format(printf, 2, 3)))
    {
        char b[2000];
        va_list v;
        va_start(v, f);
        vsnprintf(b, sizeof b, f, v);
        va_end(v);
        printf("%s\n", b);
        fflush(stdout);
        if (report) { fprintf(report, "%s\n", b); fflush(report); }
    }
    bool result(bool ok, const std::string &what, const std::string &more = {})
    {
        (ok ? good : bad)++;
        say("%s  %s%s%s", ok ? "ok    " : "FAILED", what.c_str(), more.empty() ? "" : ": ", more.c_str());
        return ok;
    }
};

std::string slurp(const std::string &p) { std::ifstream f(p, std::ios::binary); return {std::istreambuf_iterator<char>(f), {}}; }
bool exists(const std::string &p) { return access(p.c_str(), F_OK) == 0; }
void removeTree(const std::string &p) { std::error_code e; std::filesystem::remove_all(p, e); }

std::string processorName()
{
    unsigned r[13] = {};
    for (unsigned i = 0; i < 3; i++) __get_cpuid(0x80000002 + i, &r[i * 4], &r[i * 4 + 1], &r[i * 4 + 2], &r[i * 4 + 3]);
    std::string s = reinterpret_cast<char *>(r);
    return s.substr(0, s.find_last_not_of(' ') + 1);
}
void nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// This program as one that can run a machine without a window.
std::string self()
{
    std::string s = selfPath();
#ifdef _WIN32
    if (s.size() > 11 && s.substr(s.size() - 11) == "/quinvm.exe") s.replace(s.size() - 3, 3, "com");
#endif
    return s;
}

// How many processors Quin counts the time on: "[WD] alive 10 s, desktop 123, cores 1000 980".
int coresAlive(const std::string &log)
{
    size_t i = log.rfind(", cores ");
    if (i == std::string::npos) return 0;
    std::istringstream s(log.substr(i + 8, log.find('\n', i) - i - 8));
    int n = 0;
    for (long t; s >> t;) n += t > 100;
    return n;
}

struct Run {
    Check &c;
    std::string name, log;
    Process p;
    std::chrono::steady_clock::time_point began;
    Run(Check &check, std::string n) : c(check), name("check-" + n), log(check.folder + "/" + n + ".log") {}
    ~Run() { finish(); }

    bool start(std::vector<std::string> more, std::vector<std::pair<std::string, std::string>> env = {})
    {
        std::vector<std::string> a{self(), "--iso", c.iso, "--name", name, "--log", log, "--headless", "--no-drives", "--no-clipboard"};
        a.insert(a.end(), more.begin(), more.end());
        std::string err;
        unlink(log.c_str());
        began = std::chrono::steady_clock::now();
        if (!p.start({.args = a, .with = true, .output = Process::How::Nowhere, .errors = Process::How::Heard, .seconds = 120, .environment = std::move(env)}, err)) { c.result(false, "starting QuinVM", err); return false; }
        return true;
    }
    double seconds() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); }
    bool ask(const std::string &what, std::string &reply) { return ControlServer::ask(ControlServer::pathFor(name), what, reply, 15000) && reply.rfind("ok", 0) == 0; }
    // Until Quin says `what`, or it ends, or the time is over.
    bool until(const std::string &what, double most)
    {
        while (seconds() < most) {
            if (slurp(log).find(what) != std::string::npos) return true;
            if (p.ended()) return false;
            nap(100);
        }
        return false;
    }
    uint64_t number(const std::string &key)
    {
        std::string r;
        if (!ask("status", r)) return 0;
        size_t i = r.find(" " + key + "=");
        return i == std::string::npos ? 0 : strtoull(r.c_str() + i + key.size() + 2, nullptr, 10);
    }
    std::string said()                                 // the program itself, after it has ended
    {
        std::string all;
        char b[4096];
        for (int64_t n; (n = p.hear(b, sizeof b, false)) > 0;) all.append(b, static_cast<size_t>(n));
        while (!all.empty() && isspace(static_cast<unsigned char>(all.back()))) all.pop_back();
        return all;
    }
    void finish()
    {
        std::string r;
        if (p.ended()) return;
        ask("kill", r);
        for (int i = 0; i < 50 && !p.ended(); i++) nap(100);
        if (!p.ended()) p.stop();
    }
    // What went wrong, with the end of Quin's log.
    void why()
    {
        finish();
        std::string own = said();
        if (!p.crash().empty()) c.say("        QuinVM crashed: %s", p.crash().c_str());
        if (!own.empty()) c.say("        QuinVM said: %s", own.substr(own.size() > 1500 ? own.size() - 1500 : 0).c_str());
        std::string l = slurp(log);
        std::vector<std::string> last;
        std::istringstream s(l);
        for (std::string x; std::getline(s, x);) { last.push_back(x.substr(0, 180)); if (last.size() > 14) last.erase(last.begin()); }
        c.say("        The end of Quin's log (%zu bytes):", l.size());
        for (auto &x : last) c.say("        | %s", x.c_str());
    }
};

std::string one(const char *f, double a) { char b[100]; snprintf(b, sizeof b, f, a); return b; }

// Quin with this many processors, as far as its desktop. How many of them it uses, 0 when it does not get there.
int processors(Check &c, int n, bool byHand)
{
    Run r(c, std::to_string(n) + (byHand ? "-processors-by-hand" : n == 1 ? "-processor" : "-processors"));
    std::string what = "Quin with " + std::to_string(n) + (n == 1 ? " processor" : " processors") + (byHand ? ", started by QuinVM" : "");
    if (!r.start({"--cpus", std::to_string(n), "--memory", "2048", "--no-gpu", "--no-network", "--no-sound"}, {{"QUINVM_WHP", byHand ? "sipi" : "windows"}})) return 0;
    if (!r.until("[QWM] Thread started", 40)) { c.result(false, what, "it did not get to its desktop"); r.why(); return 0; }
    double t = r.seconds();
    r.until("[WD] alive", 60);
    int alive = coresAlive(slurp(r.log));
    std::string reply;
    r.ask("screenshot " + c.folder + "/" + std::to_string(n) + "-processors.png", reply);
    if (!c.result(alive == n, what, one("desktop after %.1f seconds, ", t) + std::to_string(alive) + " of " + std::to_string(n) + " at work, " + std::to_string(r.number("frames")) + " pictures, " + std::to_string(r.number("exits")) + " exits")) r.why();
    return alive;
}

void everything(Check &c, int cpus)
{
    Run r(c, "everything");
    std::vector<std::string> how{"--cpus", std::to_string(cpus), "--memory", "4096"};
    if (getenv("QUINVM_QUIET")) how.push_back("--silent");     // for checks that nobody sits in front of
    if (!r.start(how)) return;
    if (!r.until("[QWM] Thread started", 40)) { c.result(false, "Quin with everything on", "it did not get to its desktop"); r.why(); return; }
    r.until("[WD] alive", 60);
    std::string log = slurp(r.log), reply;
    size_t i = log.find("[QuinVM] graphics: "), j = log.find("[QuinVM] Quin draws with the processor");
    if (i != std::string::npos) c.result(true, "graphics card", log.substr(i + 19, log.find('\n', i) - i - 19));
    else c.result(false, "graphics card", j != std::string::npos ? log.substr(j + 9, log.find('\n', j) - j - 9) : "nothing was said about it");
    r.ask("screenshot " + c.folder + "/everything.png", reply);
    uint64_t in = r.number("received");
    c.result(in > 1000, "network", std::to_string(in) + " bytes came in");
    c.result(r.number("frames") > 30, "picture", std::to_string(r.number("frames")) + " pictures");
    size_t s = log.find("[QuinVM] sound");
    c.say("        sound: %s", s == std::string::npos ? "no complaint" : log.substr(s + 9, log.find('\n', s) - s - 9).c_str());
    r.finish();
    if (r.p.code()) c.result(false, "switching it off", "it ended with " + std::to_string(r.p.code()) + " " + r.p.crash());
}

// A saved machine with an empty disk: it is put away while it runs, goes on, and goes back to a snapshot.
void saving(Check &c)
{
    std::string home = c.folder + "/machines", disk = c.folder + "/empty.qcow2", err, r;
    if (!Disk::create(disk, 1ull << 30, err)) { c.result(false, "an empty disk", err); return; }
    auto run = [&](std::vector<std::string> a, int most, std::string &out) {
        Process p;
        a.insert(a.begin(), self());
        out.clear();
        if (!p.start({.args = a, .with = false, .output = Process::How::Heard, .errors = Process::How::Heard, .seconds = most, .environment = {{"QUINVM_HOME", home}}}, out)) return false;
        char b[2000];
        for (int64_t n; (n = p.hear(b, sizeof b, true)) > 0;) out.append(b, static_cast<size_t>(n));
        while (!out.empty() && isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
        return p.wait() == 0;
    };
    // The machine runs in this one, so that nothing stays behind.
    Run m(c, "saved");
    auto start = [&] {
        m.name = "saved";
        m.began = std::chrono::steady_clock::now();
        return m.p.start({.args = {self(), "run", "saved", "--headless"}, .with = true, .output = Process::How::Nowhere, .errors = Process::How::Heard, .seconds = 200, .environment = {{"QUINVM_HOME", home}}}, err);
    };
    if (!run({"new", "saved", "--disk", disk, "system=" + c.iso, "memory=2G", "cpus=2", "sound=off", "drives=no"}, 30, r)) { c.result(false, "a new machine", r); return; }
    m.log = home + "/saved/log.txt";
    if (!start() || !m.until("[WD] alive", 60)) { c.result(false, "a saved machine", err); m.why(); return; }
    bool snap = run({"snapshot", "saved", "check"}, 60, r);
    c.result(snap, "a snapshot while it runs", r);
    if (snap) { bool ok = run({"back", "saved", "1", "--yes"}, 60, r); c.result(ok, "going back to it", r); }
    if (!run({"save", "saved"}, 60, r)) { c.result(false, "putting it away", r); m.why(); return; }
    for (int i = 0; i < 100 && !m.p.ended(); i++) nap(100);
    // `back` may have started it as a process of its own, so what counts is whether it goes on.
    bool on = run({"start", "saved", "--headless"}, 60, r);
    nap(3000);
    std::string a, b;
    uint64_t f = 0;
    if (on) { on = m.ask("status", a); nap(2000); f = m.number("exits"); nap(1000); on = on && m.number("exits") > f; }
    c.result(on, "going on from where it was put away", on ? "" : r + " " + a);
    run({"stop", "saved", "--force"}, 40, r);
}

} // namespace

int checkPc(const std::string &disc)
{
    Check c;
    c.folder = dataFolder() + "/check";
    c.iso = disc.empty() ? findQuin().iso : fullPath(disc);
    mkdir(dataFolder().c_str(), 0700);
    if (mkdir(c.folder.c_str(), 0700) && errno != EEXIST) return fprintf(stderr, "%s: %s\n", c.folder.c_str(), strerror(errno)), 1;
    removeTree(c.folder + "/machines");
    std::string path = c.folder + "/report.txt";
    c.report = openFile(path, 'w');
    int threads = static_cast<int>(std::thread::hardware_concurrency());
    c.say("QuinVM checks this PC. It takes about two minutes, and nothing appears on the screen.\n");
    c.say("System     %s", pcName().c_str());
    c.say("Processor  %s, %d threads", processorName().c_str(), threads);
    c.say("Memory     %.1f GB, %.1f GB free", static_cast<double>(pcMemory(false)) / (1 << 30), static_cast<double>(pcMemory(true)) / (1 << 30));
    c.say("Quin       %s\n", c.iso.empty() ? "not found" : c.iso.c_str());
    std::string p = engineProblem();
    if (!c.result(p.empty(), "virtualization", p)) {}
    else if (!c.result(!c.iso.empty() && exists(c.iso), "the file quin.iso", c.iso.empty() ? "put it beside QuinVM, or say where it is: quinvm check FILE" : c.iso)) {}
    else {
        processors(c, 1, false);
        int many = std::clamp(threads / 2, 2, 8);
        bool two = processors(c, 2, false) == 2;
#ifdef _WIN32
        // Windows should start them itself. Where it does not, QuinVM can, and remembers that it has to.
        if (!two && processors(c, 2, true) == 2) { std::ofstream(startsByHand()) << "1\n"; two = true; c.say("        From now on QuinVM starts the processors itself on this PC."); }
        else if (two) unlink(startsByHand().c_str());
        if (two && many > 2) processors(c, many, exists(startsByHand()));
#else
        if (two && many > 2) processors(c, many, false);
#endif
        everything(c, two ? std::min(many, 4) : 1);
        saving(c);
    }
    c.say("\n%d good, %d failed.", c.good, c.bad);
    c.say("This report: %s", path.c_str());
    fclose(c.report);
    removeTree(c.folder + "/machines");
    unlink((c.folder + "/empty.qcow2").c_str());
#ifdef _WIN32
    if (!getenv("QUINVM_QUIET")) ShellExecuteW(nullptr, L"open", wide(c.folder).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#endif
    return c.bad ? 1 : 0;
}

} // namespace qv
