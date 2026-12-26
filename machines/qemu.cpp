#include "qemu.h"
#include "../engine/control.h"
#include "../engine/os.h"
#include "../engine/pc.h"
#include "launch.h"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <unistd.h>

namespace qv {
namespace {

// Where QEMU is; empty when it is not installed.
std::string qemuPath()
{
#ifdef _WIN32
    constexpr char kBetween = ';';
    const std::string name = "/qemu-system-x86_64.exe";
    const char *files = getenv("ProgramFiles");
    std::string extra = std::string(files ? files : "C:/Program Files") + "/qemu";     // its installer does not put it on the PATH
#else
    constexpr char kBetween = ':';
    const std::string name = "/qemu-system-x86_64", extra = "/usr/bin";
#endif
    const char *path = getenv("PATH");
    std::string p = (path ? path : "") + std::string(1, kBetween) + extra;
    for (size_t i = 0; i <= p.size();) {
        size_t e = std::min(p.find(kBetween, i), p.size());
        std::string f = p.substr(i, e - i) + name;
        if (!access(f.c_str(), X_OK)) return f;
        i = e + 1;
    }
    return "";
}

// What a short run prints, and whether it ended well. Nothing here comes from outside but the arguments below.
bool ask(const std::vector<std::string> &args, std::string &out)
{
    Process p;
    std::string err;
    if (!p.start({.args = args, .with = true, .output = Process::How::Heard, .errors = Process::How::Heard, .seconds = 5, .environment = {}}, err)) return false;
    char b[4096];
    for (int64_t n; (n = p.hear(b, sizeof b, true)) > 0;) out.append(b, static_cast<size_t>(n));
    return !p.wait();
}

std::string comma(const std::string &s)                // in QEMU's options a comma is written twice
{
    std::string o;
    for (char c : s) { o += c; if (c == ',') o += c; }
    return o;
}

std::string quotedArg(const std::string &s)
{
    std::string o = "\"";
    for (char c : s) { if (c == '"' || c == '\\') o += '\\'; o += c; }
    return o + "\"";
}

std::string drivesFolder()                             // QEMU for Windows cannot share one
{
#ifndef _WIN32
    const char *me = getenv("USER");
    for (std::string base : {"/run/media/", "/media/"})
        if (me && *me && !access((base + me).c_str(), R_OK | X_OK)) return base + me;
#endif
    return "";
}

// QEMU's own control connection: JSON, one object a line.
class Qmp {
public:
    ~Qmp() { if (fd_ >= 0) close(fd_); }
    bool connect(const std::string &path)
    {
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        if (path.size() >= sizeof a.sun_path) return false;
        memcpy(a.sun_path, path.c_str(), path.size() + 1);
        int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (qv::connect(s, reinterpret_cast<sockaddr *>(&a), sizeof a)) { close(s); return false; }
        fd_ = s;
        std::string r;
        return line(r) && command("qmp_capabilities", "", r);
    }
    bool command(const std::string &what, const std::string &args, std::string &reply)
    {
        std::lock_guard g(m_);
        std::string l = "{\"execute\":\"" + what + "\"" + (args.empty() ? "" : ",\"arguments\":" + args) + "}\n";
        if (fd_ < 0 || send(fd_, l.data(), l.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(l.size())) return false;
        while (line(reply)) {
            if (reply.rfind("{\"return\"", 0) == 0) return true;
            if (reply.rfind("{\"error\"", 0) == 0) return false;
        }                                              // the rest are events
        return false;
    }
private:
    bool line(std::string &out)
    {
        for (;;) {
            if (size_t e = in_.find('\n'); e != std::string::npos) {
                out = in_.substr(0, e);
                in_.erase(0, e + 1);
                if (!out.empty() && out.back() == '\r') out.pop_back();
                return true;
            }
            pollfd p{fd_, POLLIN, 0};
            char b[4096];
            ssize_t n = poll(&p, 1, 10000) > 0 ? recv(fd_, b, sizeof b, 0) : 0;
            if (n <= 0) return false;
            in_.append(b, static_cast<size_t>(n));
        }
    }
    int fd_ = -1;
    std::string in_;
    std::mutex m_;
};

// Carries the link: QEMU's virtio console ends in a socket, and this thread moves what goes through it.
class LinkPump {
public:
    LinkPump(Link &l, const std::string &path) : link_(l), wake_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK))
    {
        sockaddr_un a{};
        a.sun_family = AF_UNIX;
        fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (path.size() >= sizeof a.sun_path) return;
        memcpy(a.sun_path, path.c_str(), path.size() + 1);
        if (qv::connect(fd_, reinterpret_cast<sockaddr *>(&a), sizeof a)) return;
        link_.attach([this] { ring(); });
        thread_ = std::thread([this] { run(); });
    }
    ~LinkPump()
    {
        link_.attach({});
        end_ = true;
        ring();
        if (thread_.joinable()) thread_.join();
        close(fd_);
        close(wake_);
        link_.reset();
    }
private:
    void ring() { uint64_t one = 1; if (write(wake_, &one, sizeof one) < 0) {} }
    void run()
    {
        std::vector<char> in(65536), out(65536);
        size_t at = 0, n = 0;
        while (!end_) {
            if (at == n) { at = 0; n = link_.take(out.data(), out.size()); }
            pollfd p[2] = {{fd_, static_cast<short>(POLLIN | (at < n ? POLLOUT : 0)), 0}, {wake_, POLLIN, 0}};
            if (poll(p, 2, -1) < 0 && errno != EINTR) return;
            uint64_t x;
            if (p[1].revents) while (read(wake_, &x, sizeof x) > 0) {}
            if (p[0].revents & POLLOUT) { ssize_t k = send(fd_, out.data() + at, n - at, MSG_NOSIGNAL | MSG_DONTWAIT); if (k > 0) at += static_cast<size_t>(k); }
            if (!(p[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            ssize_t k = recv(fd_, in.data(), in.size(), MSG_DONTWAIT);
            if (!k || (k < 0 && errno != EAGAIN && errno != EINTR)) return;      // QEMU has ended
            if (k > 0) link_.feed(in.data(), static_cast<size_t>(k));
        }
    }
    Link &link_;
    int fd_ = -1, wake_;
    std::atomic<bool> end_{false};
    std::thread thread_;
};

class QemuRemote final : public Remote {
public:
    QemuRemote(Qmp &q, Link &l, std::string dump, uint32_t w, uint32_t h) : q_(q), link_(l), dump_(std::move(dump)), w_(static_cast<int>(w)), h_(static_cast<int>(h)) {}
    std::string status() override
    {
        std::string r;
        bool paused = q_.command("query-status", "", r) && r.find("\"running\": false") != std::string::npos;
        auto up = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - began_).count();
        return std::string(paused ? "paused" : "running") + " screen=" + std::to_string(w_) + "x" + std::to_string(h_) + (link_.connected() ? " link=yes" : "") + " up=" + std::to_string(up) + " engine=qemu";
    }
    bool size(int &w, int &h) override
    {
        std::string err;
        std::vector<uint32_t> px;
        grab(px, err);                                 // the card's picture cannot be had; then it is the size Quin was set to
        w = w_; h = h_;
        return true;
    }
    bool picture(const std::string &path, uint32_t atMost, std::string &err) override
    {
        std::vector<uint32_t> px;
        if (!grab(px, err)) return false;
        Screen s;
        s.pixels = px.data();
        s.width = w_;
        s.height = h_;
        return s.savePng(path, err, atMost);
    }
    void key(int k, bool down) override
    {
        int c = scancode(k);
        if (c) event("{\"type\":\"key\",\"data\":{\"down\":" + flag(down) + ",\"key\":{\"type\":\"number\",\"data\":" + std::to_string(c > 0xFF ? (c & 0x7F) | 0x80 : c) + "}}}");
    }
    void pointer(double x, double y) override
    {
        auto axis = [](const char *n, double v) {
            return std::string("{\"type\":\"abs\",\"data\":{\"axis\":\"") + n + "\",\"value\":" + std::to_string(static_cast<int>(std::clamp(v, 0.0, 1.0) * 32767)) + "}}";
        };
        event(axis("x", x) + "," + axis("y", y));
    }
    void button(int code, bool down) override
    {
        const char *n = code == Tablet::Left ? "left" : code == Tablet::Right ? "right" : code == Tablet::Middle ? "middle" : nullptr;
        if (n) event(std::string("{\"type\":\"btn\",\"data\":{\"down\":") + flag(down) + ",\"button\":\"" + n + "\"}}");
    }
    void wheel(int steps) override
    {
        for (int i = 0; i < std::min(std::abs(steps), 100); i++)
            for (bool down : {true, false}) event(std::string("{\"type\":\"btn\",\"data\":{\"down\":") + flag(down) + ",\"button\":\"" + (steps > 0 ? "wheel-up" : "wheel-down") + "\"}}");
    }
    void pause(bool on) override { std::string r; q_.command(on ? "stop" : "cont", "", r); }
    void restart() override { std::string r; q_.command("system_reset", "", r); }
    void stop() override { std::string r; q_.command("quit", "", r); }
    Link *link() override { return &link_; }

private:
    static std::string flag(bool b) { return b ? "true" : "false"; }
    void event(const std::string &e) { std::string r; q_.command("input-send-event", "{\"events\":[" + e + "]}", r); }
    bool grab(std::vector<uint32_t> &px, std::string &err)
    {
        std::string r;
        if (!q_.command("screendump", "{\"filename\":" + quotedArg(dump_) + "}", r)) {
            size_t a = r.find("\"desc\": \""), e = a == std::string::npos ? a : r.find('"', a + 9);
            if (r.find("no surface") != std::string::npos) err = "QEMU cannot take pictures while the graphics card draws. Set graphics=processor, or use QuinVM's own engine";
            else err = "QEMU has no picture" + (e == std::string::npos ? std::string() : ": " + r.substr(a + 9, e - a - 9));
            return false;
        }
        FILE *f = fopen(dump_.c_str(), "rb");
        int w = 0, h = 0;
        bool ok = f && fscanf(f, "P6 %d %d 255", &w, &h) == 2 && fgetc(f) != EOF && w > 0 && h > 0 && w <= 8192 && h <= 8192;
        if (ok) {
            std::vector<uint8_t> b(static_cast<size_t>(w) * static_cast<size_t>(h) * 3);
            ok = fread(b.data(), 1, b.size(), f) == b.size();
            px.resize(b.size() / 3);
            for (size_t i = 0; i < px.size(); i++) px[i] = static_cast<uint32_t>(b[i * 3] << 16 | b[i * 3 + 1] << 8 | b[i * 3 + 2]);
            w_ = w;
            h_ = h;
        }
        if (f) fclose(f);
        unlink(dump_.c_str());
        if (!ok) err = "QEMU has no picture";
        return ok;
    }
    Qmp &q_;
    Link &link_;
    std::string dump_;
    std::atomic<int> w_, h_;
    std::chrono::steady_clock::time_point began_ = std::chrono::steady_clock::now();
};

} // namespace

bool qemuInstalled() { return !qemuPath().empty(); }

std::vector<std::string> qemuArgs(const QemuRun &r, const std::string &qmp, std::string &err)
{
    const MachineConfig &c = r.config;
    if (!(err = c.check()).empty()) return {};
    if (c.iso.empty()) { err = "QEMU can only start Quin from a disc (quin.iso)"; return {}; }
    const std::string qemu = qemuPath();
    std::string help;
    ask({qemu, "-device", "help"}, help);
    bool share = help.find("\"virtio-9p-pci\"") != std::string::npos, card = false;
    if (c.gpu && help.find("\"virtio-vga-gl\"") != std::string::npos) {
#ifdef _WIN32
        card = !r.headless;
#else
        std::string x;                                 // can it open OpenGL here? An empty machine that never starts tells
        card = ask({"sh", "-c", std::string("echo quit | \"$0\" -M none -nodefaults -display egl-headless -monitor stdio"), qemu}, x);
#endif
    }
    std::vector<std::string> a{qemu, "-name", comma(r.title), "-cdrom", c.iso, "-boot", "d",
        "-m", std::to_string(c.memoryMb), "-smp", std::to_string(c.cpus), "-serial", "file:" + r.serial, "-vga", "none",
        "-qmp", "unix:" + comma(qmp) + ",server=on,wait=off",
        "-chardev", "socket,id=link,path=" + comma(qmp) + ".link,server=on,wait=off", "-device", "virtio-serial-pci,max_ports=2", "-device", "virtserialport,chardev=link,nr=1,name=quinvm"};
    auto add = [&](std::initializer_list<std::string> l) { a.insert(a.end(), l); };
#ifdef _WIN32
    // Without the timer inside the hypervisor, which it cannot have there. A processor given by its real name does not start.
    if (engineProblem().empty()) add({"-accel", "whpx,kernel-irqchip=off", "-accel", "tcg", "-cpu", "max"});
#else
    if (!access("/dev/kvm", R_OK | W_OK)) add({"-enable-kvm", "-cpu", "host", "-rtc", "clock=vm,driftfix=slew", "-global", "kvm-pit.lost_tick_policy=discard"});
#endif
    else add({"-cpu", "max"});
    if (!c.disk.empty()) {
        char m[4] = {};
        if (int fd = open(c.disk.c_str(), O_RDONLY | O_CLOEXEC); fd >= 0) { if (read(fd, m, 4) != 4) m[0] = 0; close(fd); }
        add({"-device", "ahci,id=ahci", "-drive", "file=" + comma(c.disk) + ",format=" + (memcmp(m, "QFI\xfb", 4) ? "raw" : "qcow2") + ",if=none,id=disk", "-device", "ide-hd,bus=ahci.0,drive=disk"});
    }
    add({"-device", card ? "virtio-vga-gl" : "virtio-vga", "-device", "virtio-tablet-pci"});
    add({"-display", r.headless ? (card ? "egl-headless" : "none") : card ? "sdl,gl=on,grab-mod=rctrl" : "sdl,grab-mod=rctrl"});
    if (r.fullScreen && !r.headless) add({"-full-screen"});
    if (c.network) {
        std::string n = "user,id=net0";
        for (auto &f : c.forwards) {                   // QEMU would not start at all with a port that is taken
            int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1;
            sockaddr_in in{};
            in.sin_family = AF_INET;
            in.sin_port = htons(f.host);
            setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
            if (!bind(s, reinterpret_cast<sockaddr *>(&in), sizeof in)) n += ",hostfwd=tcp::" + std::to_string(f.host) + "-:" + std::to_string(f.guest);
            else fprintf(stderr, "[QuinVM] port %u of this PC is already in use\n", f.host);
            close(s);
        }
        add({"-netdev", n, "-device", "virtio-net-pci,netdev=net0"});
    } else add({"-nic", "none"});
    if (c.sound != MachineConfig::Sound::Off) {
        std::string drivers;
        ask({qemu, "-audiodev", "help"}, drivers);
        std::string d = c.sound != MachineConfig::Sound::Pc ? "none" : drivers.find("\npipewire") != std::string::npos ? "pipewire" : drivers.find("\npa") != std::string::npos ? "pa" : drivers.find("\ndsound") != std::string::npos ? "dsound" : "alsa";
        add({"-audiodev", d + ",id=audio0", "-device", "AC97,audiodev=audio0"});
    }
    if (std::string d = c.drives && share ? drivesFolder() : ""; !d.empty())
        add({"-fsdev", "local,id=usbfs,path=" + comma(d) + ",security_model=none,multidevs=remap", "-device", "virtio-9p-pci,fsdev=usbfs,mount_tag=usb"});
    if (!c.folders.empty()) fputs("[QuinVM] shared folders are not available with QEMU\n", stderr);
    return a;
}

bool runQemu(const QemuRun &r, const std::function<int()> &quit, std::string &err)
{
    if (!qemuInstalled()) { err = 
#ifdef _WIN32
        "QEMU is not installed. It is at https://www.qemu.org/download/#windows"
#else
        "QEMU is not installed. Run: sudo apt install qemu-system-x86"
#endif
        ; return false; }
    std::string sock = ControlServer::pathFor(r.config.name), base = sock.substr(0, sock.size() - 5), qmp = base + ".qmp", reply;
    if (ControlServer::ask(sock, "status", reply)) { err = "This machine is already running"; return false; }
    uint32_t w = 2560, h = 1440;                       // what Quin takes when nothing is saved
    if (!r.config.disk.empty()) {
        auto d = Disk::open(r.config.disk, r.config.forceScreen, err);
        if (!d) return false;
        if (r.config.forceScreen) setQuinScreen(*d, r.config.width, r.config.height);
        quinScreen(*d, w, h);
    }
    auto args = qemuArgs(r, qmp, err);
    if (args.empty()) return false;
    unlink(qmp.c_str());
    unlink((qmp + ".link").c_str());
    Process qemu;                                      // QuinVM gone: QEMU goes too
    // As `make launch` does: Quin gets the shortcuts, and QEMU does not wait for the monitor.
    if (!qemu.start({.args = args, .with = true, .output = Process::How::Here, .errors = Process::How::Heard, .seconds = 0, .environment = {
            {"SDL_HINT_GRAB_KEYBOARD", "1"}, {"SDL_GRAB_KEYBOARD", "1"}, {"__GL_SYNC_TO_VBLANK", "0"}, {"vblank_mode", "0"}}}, err)) return false;
    Qmp q;
    Link link;
    link.setClipboard(false);                          // the window is QEMU's own
    std::unique_ptr<LinkPump> pump;
    std::unique_ptr<ControlServer> control;
    std::string heard;
    bool told = false, asked = false;
    for (;;) {
        char b[4096];
        for (int64_t n; (n = qemu.hear(b, sizeof b, false)) > 0;) {
            fwrite(b, 1, static_cast<size_t>(n), stderr);
            heard.append(b, static_cast<size_t>(n));
            if (heard.size() > 2000) heard.erase(0, heard.size() - 2000);
        }
        if (qemu.ended()) break;
        if (!control && !access(qmp.c_str(), F_OK) && q.connect(qmp)) {
            pump = std::make_unique<LinkPump>(link, qmp + ".link");
            control = std::make_unique<ControlServer>(std::make_unique<QemuRemote>(q, link, base + ".ppm", w, h), sock);
            if (!control->start(err)) fprintf(stderr, "[QuinVM] %s\n", err.c_str());
        }
        if (int how = asked ? 0 : quit(); how && (how > 1 || !told)) {
            told = true;
            if (how > 1 || !link.shutdown(false)) { asked = true; if (!q.command("quit", "", reply)) qemu.stop(); }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    control.reset();
    pump.reset();
    unlink(qmp.c_str());
    unlink((qmp + ".link").c_str());
    if (asked || !qemu.code()) return true;
    while (!heard.empty() && heard.back() == '\n') heard.pop_back();
    err = "QEMU stopped" + (heard.empty() ? std::string(".") : ": " + heard.substr(heard.rfind('\n') + 1));
    return false;
}

} // namespace qv
