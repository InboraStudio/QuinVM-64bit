#include "control.h"
#include "keys.h"
#include "os.h"
#include "pc.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace qv {
namespace {
bool address(const std::string &path, sockaddr_un &a)
{
    a = {};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path) return false;
    memcpy(a.sun_path, path.c_str(), path.size() + 1);
    return true;
}

struct MachineRemote final : Remote {
    explicit MachineRemote(Machine &m) : vm(m) {}
    Machine &vm;
    std::string status() override
    {
        auto st = vm.stats();
        std::ostringstream o;
        { std::lock_guard g(vm.screen.m); o << (vm.paused() ? "paused" : "running") << " screen=" << vm.screen.width << "x" << vm.screen.height; }
        if (vm.link.connected()) o << " link=yes";
        if (int d = vm.debugger()) o << (d == 2 ? " gdb=waiting" : " gdb=yes");
        o << " frames=" << st.frames << " exits=" << st.exits << " read=" << st.diskRead << " written=" << st.diskWritten << " received=" << st.netIn
          << " sent=" << st.netOut << " keys=" << st.keys << " up=" << static_cast<long>(st.seconds) << " engine=quinvm";
        return o.str();
    }
    bool size(int &w, int &h) override { std::lock_guard g(vm.screen.m); w = vm.screen.width; h = vm.screen.height; return true; }
    bool picture(const std::string &path, uint32_t atMost, std::string &err) override { return vm.screen.savePng(path, err, atMost); }
    void key(int k, bool down) override { vm.key(k, down); }
    void pointer(double x, double y) override { vm.pointer(x, y); }
    void button(int c, bool down) override { vm.button(c, down); }
    void wheel(int n) override { vm.wheel(n); }
    void pause(bool on) override { vm.pause(on); }
    void restart() override { vm.restart(); }
    void stop() override { vm.stop(); }
    Link *link() override { return &vm.link; }
    Machine *machine() override { return &vm; }
};

void nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
}

std::string ControlServer::pathFor(const std::string &name)
{
    std::string file;
    for (char c : name) file += isalnum(static_cast<unsigned char>(c)) || c == '-' ? c : '_';
    return runFolder() + "/" + file + ".sock";
}

ControlServer::ControlServer(Machine &vm, std::string path) : ControlServer(std::make_unique<MachineRemote>(vm), std::move(path)) {}

ControlServer::~ControlServer()
{
    if (thread_.joinable()) {
        if (write(wake_[1], "x", 1) < 0) {}
        thread_.join();
    }
    if (work_.joinable()) work_.join();
    for (int f : {fd_, wake_[0], wake_[1]}) if (f >= 0) close(f);
    if (fd_ >= 0) unlink(path_.c_str());
}

bool ControlServer::start(std::string &err)
{
    sockaddr_un a;
    std::string r;
    if (!address(path_, a)) { err = "The machine's name is too long"; return false; }
    if (ask(path_, "status", r)) { err = "This machine is already running"; return false; }
    unlink(path_.c_str());                             // left over from a crash: nobody answers there
    fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd_ < 0 || bind(fd_, reinterpret_cast<sockaddr *>(&a), sizeof a) < 0 || chmod(path_.c_str(), 0600) < 0 || listen(fd_, 4) < 0 || pipe(wake_) < 0) {
        err = path_ + ": " + strerror(errno);
        return false;
    }
    thread_ = std::thread([this] { serve(); });
    return true;
}

bool ControlServer::ask(const std::string &path, const std::string &line, std::string &reply, int waitMs)
{
    sockaddr_un a;
    if (!address(path, a)) return false;
    int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (s < 0) return false;
    if (waitMs) { timeval t{waitMs / 1000, waitMs % 1000 * 1000}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t); setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &t, sizeof t); }
    bool ok = connect(s, reinterpret_cast<sockaddr *>(&a), sizeof a) == 0;
    std::string l = line + "\n";
    ok = ok && send(s, l.data(), l.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(l.size());
    reply.clear();
    char b[4096];
    for (ssize_t n; ok && (n = recv(s, b, sizeof b, 0)) > 0;) {
        reply.append(b, static_cast<size_t>(n));
        if (reply.back() == '\n') break;
    }
    close(s);
    if (!reply.empty() && reply.back() == '\n') reply.pop_back();
    return ok && !reply.empty();
}

void ControlServer::serve()
{
    for (;;) {
        pollfd p[2] = {{fd_, POLLIN, 0}, {wake_[0], POLLIN, 0}};
        if (poll(p, 2, -1) < 0 && errno != EINTR) return;
        if (p[1].revents) return;
        if (!(p[0].revents & POLLIN)) continue;
        int c = accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (c < 0) continue;
        std::string in;
        char b[4096];
        for (;;) {                                     // one client at a time; each may send many lines
            pollfd q[2] = {{c, POLLIN, 0}, {wake_[0], POLLIN, 0}};
            if (poll(q, 2, -1) < 0 && errno != EINTR) break;
            if (q[1].revents) { close(c); return; }
            ssize_t n = recv(c, b, sizeof b, 0);
            if (n <= 0 || in.size() > 65536) break;
            in.append(b, static_cast<size_t>(n));
            for (size_t e; (e = in.find('\n')) != std::string::npos;) {
                std::string r = handle(in.substr(0, e)) + "\n";
                in.erase(0, e + 1);
                if (send(c, r.data(), r.size(), MSG_NOSIGNAL) < 0) break;
            }
        }
        close(c);
    }
}

std::string ControlServer::task(std::function<bool(std::string &)> f)
{
    { std::lock_guard g(m_); if (working_) return "error: it is busy with another snapshot"; working_ = true; }
    if (work_.joinable()) work_.join();
    work_ = std::thread([this, f = std::move(f)] {
        std::string err;
        bool ok = f(err);
        std::lock_guard g(m_);
        result_ = ok ? "ok done" : "error: " + err;
        working_ = false;
    });
    return "ok";
}

std::string ControlServer::handle(const std::string &line)
{
    std::istringstream s(line);
    std::string op;
    s >> op;
    auto rest = [&] { std::string r; std::getline(s >> std::ws, r); return r; };
    if (op == "status") return "ok " + vm_->status();
    if (op == "screenshot") {
        std::string err, path = rest();
        if (!absolute(path)) return "error: a full path is needed";
        return vm_->picture(path, 0, err) ? "ok" : "error: " + err;
    }
    if (op == "thumbnail") {
        std::string err;
        unsigned w = 0;
        s >> w;
        std::string path = rest();
        if (w < 16 || !absolute(path)) return "error: thumbnail WIDTH /FULL/PATH.png";
        return vm_->picture(path, w, err) ? "ok" : "error: " + err;
    }
    if (op == "key") {
        auto k = parseChord(rest());
        if (k.empty()) return "error: unknown key";
        for (int c : k) { vm_->key(c, true); nap(15); }
        nap(30);
        for (auto i = k.rbegin(); i != k.rend(); ++i) { vm_->key(*i, false); nap(5); }
        return "ok";
    }
    if (op == "type") {
        for (char c : rest()) {
            auto [k, shift] = keyForChar(c);
            if (!k) continue;
            if (shift) vm_->key(42, true);
            vm_->key(k, true); nap(8); vm_->key(k, false);
            if (shift) vm_->key(42, false);
            nap(8);
        }
        return "ok";
    }
    if (op == "move" || op == "click" || op == "dclick" || op == "rclick" || op == "down" || op == "up") {
        double x, y;
        int w, h;
        bool on = vm_->size(w, h);
        if (!(s >> x >> y) || !on || w < 2 || h < 2) return "error: move X Y, in pixels";
        vm_->pointer(x / (w - 1), y / (h - 1));
        nap(30);
        int code = op == "rclick" ? Tablet::Right : Tablet::Left;
        if (op == "down" || op == "up") vm_->button(code, op == "down");
        for (int i = op == "dclick" ? 2 : op == "click" || op == "rclick" ? 1 : 0; i; i--) { vm_->button(code, true); nap(50); vm_->button(code, false); nap(50); }
        return "ok";
    }
    if (op == "wheel") { int n = 0; s >> n; vm_->wheel(n); return "ok"; }
    if (op == "pause") { vm_->pause(true); return "ok"; }
    if (op == "resume") { vm_->pause(false); return "ok"; }
    if (op == "restart") { vm_->restart(); return "ok"; }
    if (op == "kill") { vm_->stop(); return "ok"; }

    if (op == "stats" || op == "gdb" || op == "where" || op == "disc") {
        Machine *m = vm_->machine();
        if (!m) return "error: it runs with QEMU, which cannot do this";
        std::ostringstream o;
        if (op == "disc") { m->useDiscNext(); return "ok"; }
        if (op == "gdb") {
            std::string kernel, err, socket = path_.substr(0, path_.rfind('.')) + ".gdb";
            return m->gdb(socket, kernel, err) ? "ok " + socket + "\t" + kernel : "error: " + err;
        }
        if (op == "where") {
            auto w = m->where(strtoull(rest().c_str(), nullptr, 16));
            for (auto &x : w) o << (&x == &w[0] ? "" : "\t") << x;
            return w.empty() ? "error: there is no code of Quin's kernel at this address, or its symbols were not found" : "ok " + o.str();
        }
        auto st = m->stats();                          // everything counts up from the start; the reader takes differences
        o << "ok up=" << st.seconds << " processor=" << st.processor << " exits=" << st.exits << " read=" << st.diskRead << " written=" << st.diskWritten
          << " received=" << st.netIn << " sent=" << st.netOut << " frames=" << st.frames << " between=";
        for (size_t i = 0; i < st.between.size(); i++) o << (i ? "," : "") << st.between[i];
        return o.str();
    }

    if (op == "snapshot" || op == "save" || op == "back" || op == "forget") {
        Machine *m = vm_->machine();
        if (!m) return "error: it runs with QEMU, which cannot do this";
        if (op == "save") return task([m](std::string &e) { return m->suspend(e); });
        if (op == "snapshot") {                        // snapshot all|disk NAME
            std::string what, name;
            s >> what;
            name = rest();
            return task([=](std::string &e) { return m->snapshot(name, what != "disk", e); });
        }
        int id = 0;
        s >> id;
        return task([=](std::string &e) { return op == "back" ? m->goBack(id, e) : m->removeSnapshot(id, e); });
    }
    if (op == "work") { std::lock_guard g(m_); return working_ ? "ok running" : result_.empty() ? "ok done" : result_; }

    // The rest is for the part of Quin that works with QuinVM.
    static const std::string kLinked[] = {"shutdown", "answer", "resize", "put", "get", "job", "copy", "paste"};
    if (std::find(std::begin(kLinked), std::end(kLinked), op) == std::end(kLinked)) return "error: unknown command";
    Link *l = vm_->link();
    if (!l || !l->connected()) return "error: this Quin does not listen to QuinVM, or is still starting";
    std::string err;
    if (op == "shutdown") return l->shutdown(rest() == "restart") ? "ok" : "error: Quin does not listen";
    if (op == "answer") return "ok " + l->answer();
    if (op == "resize") {
        unsigned w = 0, h = 0;
        if (!(s >> w >> h) || w < 64 || h < 64 || w > 16384 || h > 16384) return "error: resize WIDTH HEIGHT";
        l->setScreen(w, h);
        return "ok";
    }
    if (op == "copy") { l->sendClip(Link::Text, rest()); return "ok"; }
    if (op == "paste") return "ok " + l->lastText();
    if (op == "job") {
        int id = 0;
        Link::Progress p;
        s >> id;
        if (!l->progress(id, p)) return "error: no such job";
        if (p.done) return p.error.empty() ? "ok done " + p.note : "error: " + p.error;
        return "ok running " + std::to_string(p.bytes) + " " + std::to_string(p.total);
    }
    // put FOLDER-IN-QUIN<tab>FILE<tab>FILE..., get PATH-IN-QUIN<tab>FOLDER
    std::vector<std::string> a;
    std::string all = rest();
    for (size_t i = 0; i <= all.size();) { size_t e = std::min(all.find('\t', i), all.size()); a.push_back(all.substr(i, e - i)); i = e + 1; }
    if (a.size() < 2 || a[0].empty() || a[0][0] != '/' || !absolute(a[1])) return "error: full paths are needed";
    int id = op == "put" ? l->put({a.begin() + 1, a.end()}, 0, 0, a[0], err) : l->get(a[0], a[1], err);
    return id ? "ok " + std::to_string(id) : "error: " + err;
}

} // namespace qv
