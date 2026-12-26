#include "gdb.h"
#include "../os.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <cstddef>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace qv {

namespace {

constexpr size_t kPacket = 0x8000;
constexpr uint8_t kInt3 = 0xCC;

std::string hex(const void *p, size_t n)
{
    static const char d[] = "0123456789abcdef";
    auto *b = static_cast<const uint8_t *>(p);
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; i++) { s += d[b[i] >> 4]; s += d[b[i] & 15]; }
    return s;
}

bool unhex(const std::string &s, std::string &out)
{
    if (s.size() % 2) return false;
    auto v = [](char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
    out.clear();
    for (size_t i = 0; i < s.size(); i += 2) {
        int a = v(s[i]), b = v(s[i + 1]);
        if (a < 0 || b < 0) return false;
        out += static_cast<char>(a << 4 | b);
    }
    return true;
}

bool starts(const std::string &s, const char *with) { return s.rfind(with, 0) == 0; }

// "ADDRESS,LENGTH", in hex
bool pair(const char *s, uint64_t &a, uint64_t &n, char **rest = nullptr)
{
    char *e;
    errno = 0;
    a = strtoull(s, &e, 16);
    if (e == s || *e != ',') return false;
    const char *b = e + 1;
    n = strtoull(b, &e, 16);
    if (rest) *rest = e;
    return e != b && !errno;
}

// The registers in the order they are named to gdb below.
struct Reg { const char *name, *type; uint8_t bytes; uint16_t at; bool writable; };
#define R(n, t, field, w) {n, t, sizeof(Registers::field), offsetof(Registers, field), w}
const std::vector<Reg> &regs()
{
    static const std::vector<Reg> all = [] {
        std::vector<Reg> r;
        static const char *g[] = {"rax", "rbx", "rcx", "rdx", "rsi", "rdi", "rbp", "rsp", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
        for (uint16_t i = 0; i < 16; i++) r.push_back({g[i], i == 6 || i == 7 ? "data_ptr" : "int64", 8, static_cast<uint16_t>(offsetof(Registers, r) + i * 8), true});
        r.push_back(R("rip", "code_ptr", rip, true));
        r.push_back(R("eflags", "int32", flags, true));
        static const char *s[] = {"cs", "ss", "ds", "es", "fs", "gs"};
        for (uint16_t i = 0; i < 6; i++) r.push_back({s[i], "int32", 4, static_cast<uint16_t>(offsetof(Registers, seg) + i * 4), false});
        static const char *st[] = {"st0", "st1", "st2", "st3", "st4", "st5", "st6", "st7"};
        for (uint16_t i = 0; i < 8; i++) r.push_back({st[i], "i387_ext", 10, static_cast<uint16_t>(offsetof(Registers, st) + i * 10), false});
        static const char *f[] = {"fctrl", "fstat", "ftag", "fiseg", "fioff", "foseg", "fooff", "fop"};
        for (uint16_t i = 0; i < 8; i++) r.push_back({f[i], "int", 4, static_cast<uint16_t>(offsetof(Registers, fpu) + i * 4), false});
        static const char *x[] = {"xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15"};
        for (uint16_t i = 0; i < 16; i++) r.push_back({x[i], "vec128", 16, static_cast<uint16_t>(offsetof(Registers, xmm) + i * 16), false});
        r.push_back(R("mxcsr", "int32", mxcsr, false));
        r.push_back(R("fs_base", "int64", fsBase, false));
        r.push_back(R("gs_base", "int64", gsBase, false));
        r.push_back(R("cr0", "int64", cr0, false));
        r.push_back(R("cr2", "data_ptr", cr2, false));
        r.push_back(R("cr3", "int64", cr3, false));
        r.push_back(R("cr4", "int64", cr4, false));
        r.push_back(R("efer", "int64", efer, false));
        return r;
    }();
    return all;
}
#undef R

const std::string &description()
{
    static const std::string xml = [] {
        std::string s = "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\"><target version=\"1.0\"><architecture>i386:x86-64</architecture>";
        auto &r = regs();
        auto part = [&](const char *name, const char *from, const char *to, const std::string &types = {}) {
            s += std::string("<feature name=\"") + name + "\">" + types;
            bool on = false;
            for (auto &x : r) {
                on = on || !strcmp(x.name, from);
                if (on) s += std::string("<reg name=\"") + x.name + "\" bitsize=\"" + std::to_string(x.bytes * 8) + "\" type=\"" + x.type + "\"/>";
                if (!strcmp(x.name, to)) break;
            }
            s += "</feature>";
        };
        part("org.gnu.gdb.i386.core", "rax", "fop");
        part("org.gnu.gdb.i386.sse", "xmm0", "mxcsr",
             "<vector id=\"v4f\" type=\"ieee_single\" count=\"4\"/><vector id=\"v2d\" type=\"ieee_double\" count=\"2\"/><vector id=\"v16i8\" type=\"int8\" count=\"16\"/>"
             "<vector id=\"v8i16\" type=\"int16\" count=\"8\"/><vector id=\"v4i32\" type=\"int32\" count=\"4\"/><vector id=\"v2i64\" type=\"int64\" count=\"2\"/>"
             "<union id=\"vec128\"><field name=\"v4_float\" type=\"v4f\"/><field name=\"v2_double\" type=\"v2d\"/><field name=\"v16_int8\" type=\"v16i8\"/>"
             "<field name=\"v8_int16\" type=\"v8i16\"/><field name=\"v4_int32\" type=\"v4i32\"/><field name=\"v2_int64\" type=\"v2i64\"/><field name=\"uint128\" type=\"uint128\"/></union>");
        part("org.gnu.gdb.i386.segments", "fs_base", "gs_base");
        part("org.quinvm.control", "cr0", "efer");
        return s + "</target>";
    }();
    return xml;
}

} // namespace

// ── the connection ──────────────────────────────────────────────────────────

GdbServer::~GdbServer()
{
    end();
    if (thread_.joinable()) thread_.join();
    for (int f : {fd_, c_, wake_[0], wake_[1]}) if (f >= 0) close(f);
    if (fd_ >= 0) unlink(path_.c_str());
}

bool GdbServer::start(const std::string &path, bool waits, std::string &err)
{
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path) { err = "The machine's name is too long"; return false; }
    memcpy(a.sun_path, path.c_str(), path.size() + 1);
    path_ = path;
    unlink(path.c_str());
    fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd_ < 0 || bind(fd_, reinterpret_cast<sockaddr *>(&a), sizeof a) < 0 || chmod(path.c_str(), 0600) < 0 || listen(fd_, 1) < 0 || pipe2(wake_, O_CLOEXEC) < 0) {
        err = path + ": " + strerror(errno);
        return false;
    }
    waits_ = waits;
    thread_ = std::thread([this] { serve(); });
    return true;
}

void GdbServer::end()
{
    over_ = true;
    if (wake_[1] >= 0 && write(wake_[1], "x", 1) < 0) {}
}

void GdbServer::serve()
{
    while (!over_) {
        pollfd p[2] = {{fd_, POLLIN, 0}, {wake_[0], POLLIN, 0}};
        if (poll(p, 2, -1) < 0 && errno != EINTR) return;
        if (p[1].revents) { char b[16]; if (read(wake_[0], b, sizeof b) < 0) {} continue; }
        if (!(p[0].revents & POLLIN) || (c_ = accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC)) < 0) continue;
        attached_ = true;
        ack_ = true;
        running_ = false;
        g_ = now_ = 0;
        t_.holdAll();
        last_ = "T02thread:1;";
        talk();
        leave();
        attached_ = false;
        close(c_);
        c_ = -1;
    }
}

// Everything as if gdb had never been there.
void GdbServer::leave()
{
    if (over_) return;
    t_.holdAll();
    std::lock_guard g(m_);
    for (auto &[a, p] : points_)
        if (auto *b = t_.memory().ptr<uint8_t>(p.gpa); b && *b == kInt3) *b = p.was;
    points_.clear();
    hard_.clear();
    hitCpu_ = -1;
    for (int i = 0; i < t_.cpuCount(); i++) t_.cpu(i).debug(false, false, {});
    waits_ = false;
    t_.letGo(std::vector<bool>(static_cast<size_t>(t_.cpuCount()), true));
}

bool GdbServer::raw(const std::string &s)
{
    for (size_t at = 0; at < s.size();) {
        ssize_t n = qv::send(c_, s.data() + at, s.size() - at, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += static_cast<size_t>(n);
    }
    return true;
}

void GdbServer::send(const std::string &body)
{
    uint8_t sum = 0;
    for (char c : body) sum = static_cast<uint8_t>(sum + static_cast<uint8_t>(c));
    raw("$" + body + "#" + hex(&sum, 1));
}

void GdbServer::talk()
{
    std::string in;
    char b[4096];
    for (;;) {
        pollfd p[2] = {{c_, POLLIN, 0}, {wake_[0], POLLIN, 0}};
        if (poll(p, 2, -1) < 0 && errno != EINTR) return;
        if (p[1].revents) {
            if (read(wake_[0], b, sizeof b) < 0) {}
            if (over_) { if (running_) send("W00"); return; }
            int cpu;
            DebugStop s;
            { std::lock_guard g(m_); cpu = hitCpu_; s = hit_; }
            if (cpu >= 0 && running_) {
                t_.holdAll();
                char at[64] = "";
                std::lock_guard g(m_);
                if (s.kind == DebugStop::Software) snprintf(at, sizeof at, "swbreak:;");
                else if (s.kind == DebugStop::Hardware) {
                    const HardwarePoint *h = s.which >= 0 && s.which < static_cast<int>(hard_.size()) ? &hard_[static_cast<size_t>(s.which)] : nullptr;
                    if (h && h->kind != HardwarePoint::Run)
                        snprintf(at, sizeof at, "%s:%llx;", h->kind == HardwarePoint::Write ? "watch" : "awatch", static_cast<unsigned long long>(h->address));
                    else snprintf(at, sizeof at, "hwbreak:;");
                }
                hitCpu_ = -1;
                stopped(std::string("T05") + at, cpu);
            }
        }
        if (!p[0].revents) continue;
        ssize_t n = recv(c_, b, sizeof b, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0 || in.size() > 4 * kPacket) return;
        in.append(b, static_cast<size_t>(n));
        for (;;) {
            size_t i = 0;
            while (i < in.size() && in[i] != '$' && in[i] != 3) i++;       // acknowledgements: the socket loses nothing
            in.erase(0, i);
            if (in.empty()) break;
            if (in[0] == 3) {                          // Ctrl+C in gdb
                in.erase(0, 1);
                if (!running_) continue;
                t_.holdAll();
                { std::lock_guard g(m_); hitCpu_ = -1; }
                stopped("T02", now_);
                continue;
            }
            size_t e = in.find('#');
            if (e == std::string::npos || in.size() < e + 3) break;
            std::string body = in.substr(1, e - 1);
            in.erase(0, e + 3);
            if (ack_ && !raw("+")) return;
            if (!packet(body)) return;
        }
    }
}

void GdbServer::stopped(const std::string &why, int cpu)
{
    running_ = false;
    g_ = now_ = cpu;
    last_ = why + "thread:" + std::to_string(cpu + 1) + ";";
    send(last_);
}

bool GdbServer::hit(int cpu, const DebugStop &s)
{
    {
        std::lock_guard g(m_);
        if (!attached_) return false;
        if (s.kind == DebugStop::Software) {
            auto p = points_.find(s.pc);
            if (p == points_.end() || t_.cpu(cpu).physical(s.pc) != p->second.gpa) return false;
        }
        if (hitCpu_ < 0) { hitCpu_ = cpu; hit_ = s; }  // another one that comes at the same moment meets its breakpoint again later
    }
    if (write(wake_[1], "h", 1) < 0) {}
    return true;
}

// ── what gdb asks ───────────────────────────────────────────────────────────

bool GdbServer::packet(const std::string &p)
{
    if (p.empty()) { send(""); return true; }
    auto thread = [&](const std::string &s) { long n = strtol(s.c_str(), nullptr, 16); return n > 0 && n <= t_.cpuCount() ? static_cast<int>(n) - 1 : -1; };
    uint64_t a = 0, n = 0;
    char *rest = nullptr;
    switch (p[0]) {
    case '?': send(last_); return true;
    case 'g': send(registers(-1)); return true;
    case 'G': send(setRegisters(p.substr(1), -1) ? "OK" : "E01"); return true;
    case 'p': { auto i = strtoul(p.c_str() + 1, nullptr, 16); send(i < regs().size() ? registers(static_cast<int>(i)) : "E01"); return true; }
    case 'P': {
        auto i = strtoul(p.c_str() + 1, nullptr, 16);
        size_t q = p.find('=');
        send(q != std::string::npos && i < regs().size() && setRegisters(p.substr(q + 1), static_cast<int>(i)) ? "OK" : "E01");
        return true;
    }
    case 'm': {
        std::string b = pair(p.c_str() + 1, a, n) ? readMemory(a, std::min<uint64_t>(n, kPacket / 2 - 16)) : "";
        send(b.empty() && n ? "E14" : hex(b.data(), b.size()));
        return true;
    }
    case 'M': {
        std::string b;
        bool ok = pair(p.c_str() + 1, a, n, &rest) && *rest == ':' && unhex(rest + 1, b) && b.size() == n && writeMemory(a, b);
        send(ok ? "OK" : "E14");
        return true;
    }
    case 'Z': case 'z': send(point(p)); return true;
    case 'H': if (p.size() > 1 && p[1] == 'g') { if (int t = thread(p.substr(2)); t >= 0) g_ = t; else g_ = now_; } send("OK"); return true;
    case 'T': send(thread(p.substr(1)) >= 0 ? "OK" : "E01"); return true;
    case 'c': go(";c"); return true;
    case 's': go(";s:" + std::to_string(now_ + 1) + ";c"); return true;
    case 'D': send("OK"); return false;
    case 'k': return false;                            // gdb goes; Quin stays
    case 'v':
        if (p == "vCont?") send("vCont;c;C;s;S");
        else if (starts(p, "vCont;")) go(p.substr(5));
        else send("");
        return true;
    case 'Q': if (p == "QStartNoAckMode") { send("OK"); ack_ = false; } else send(""); return true;
    case 'q': break;
    default: send(""); return true;
    }
    if (starts(p, "qSupported")) send("PacketSize=8000;QStartNoAckMode+;qXfer:features:read+;swbreak+;hwbreak+;vContSupported+");
    else if (starts(p, "qXfer:features:read:target.xml:") && pair(p.c_str() + 31, a, n)) {
        auto &x = description();
        n = std::min<uint64_t>(n, kPacket - 16);
        send(a >= x.size() ? "l" : (a + n >= x.size() ? "l" : "m") + x.substr(a, n));
    }
    else if (p == "qfThreadInfo") { std::string s = "m"; for (int i = 1; i <= t_.cpuCount(); i++) { char b[16]; snprintf(b, sizeof b, i > 1 ? ",%x" : "%x", i); s += b; } send(s); }
    else if (p == "qsThreadInfo") send("l");
    else if (starts(p, "qThreadExtraInfo,")) {
        int i = thread(p.substr(17));
        Registers r;
        if (i < 0 || !t_.cpu(i).registers(r, false)) { send("E01"); return true; }
        std::string s = "processor " + std::to_string(i) + ((r.seg[0] & 3) ? ", in a program" : ", in the kernel");
        send(hex(s.data(), s.size()));
    }
    else if (p == "qC") send("QC" + std::to_string(now_ + 1));
    else if (starts(p, "qAttached")) send("1");        // so that leaving gdb leaves the machine running
    else send("");
    return true;
}

// ";s:1;c": what each CPU does. One that is not named stays where it is, as gdb wants when it steps over a breakpoint.
void GdbServer::go(const std::string &actions)
{
    int n = t_.cpuCount();
    std::vector<char> how(static_cast<size_t>(n), 0);
    for (size_t i = 0; i < actions.size();) {
        size_t e = std::min(actions.find(';', i + 1), actions.size());
        std::string a = actions.substr(i + 1, e - i - 1);
        i = e;
        if (a.empty()) continue;
        char what = a[0] == 's' || a[0] == 'S' ? 's' : a[0] == 'c' || a[0] == 'C' ? 'c' : 0;
        size_t c = a.find(':');
        long t = c == std::string::npos ? -1 : a.compare(c + 1, 2, "-1") == 0 ? -1 : strtol(a.c_str() + c + 1, nullptr, 16);
        for (int k = 0; k < n; k++) if (!how[static_cast<size_t>(k)] && (t <= 0 || t == k + 1)) how[static_cast<size_t>(k)] = what;
    }
    std::vector<bool> on(static_cast<size_t>(n));
    std::vector<HardwarePoint> hard;
    { std::lock_guard g(m_); hard = hard_; hitCpu_ = -1; }
    for (int k = 0; k < n; k++) { auto i = static_cast<size_t>(k); on[i] = how[i]; t_.cpu(k).debug(true, how[i] == 's', hard); }
    running_ = true;
    waits_ = false;
    t_.letGo(on);
}

std::string GdbServer::registers(int only)
{
    Registers r;
    if (!t_.cpu(g_).registers(r, false)) return "E01";
    auto *b = reinterpret_cast<const uint8_t *>(&r);
    if (only >= 0) { auto &x = regs()[static_cast<size_t>(only)]; return hex(b + x.at, x.bytes); }
    std::string s;
    for (auto &x : regs()) s += hex(b + x.at, x.bytes);
    return s;
}

bool GdbServer::setRegisters(const std::string &h, int only)
{
    Registers r;
    std::string v;
    if (!unhex(h, v) || !t_.cpu(g_).registers(r, false)) return false;
    auto *b = reinterpret_cast<uint8_t *>(&r);
    size_t at = 0;
    for (size_t i = 0; i < regs().size(); i++) {
        auto &x = regs()[i];
        if (only >= 0 && static_cast<size_t>(only) != i) continue;
        if (at + x.bytes > v.size()) break;
        if (x.writable) memcpy(b + x.at, v.data() + at, x.bytes);
        else if (only >= 0) return false;
        at += x.bytes;
    }
    return t_.cpu(g_).registers(r, true);
}

std::string GdbServer::readMemory(uint64_t a, uint64_t n)
{
    std::string out;
    while (n) {
        uint64_t k = std::min<uint64_t>(n, 4096 - (a & 4095)), g = t_.cpu(g_).physical(a);
        auto *p = g == ~0ull ? nullptr : static_cast<const char *>(t_.memory().at(g, k));
        if (!p) break;
        size_t from = out.size();
        out.append(p, k);
        std::lock_guard l(m_);                         // what the program says, not the breakpoints in it
        for (auto &[v, x] : points_) if (x.gpa >= g && x.gpa < g + k) out[from + (x.gpa - g)] = static_cast<char>(x.was);
        a += k;
        n -= k;
    }
    return out;
}

bool GdbServer::writeMemory(uint64_t a, const std::string &b)
{
    for (size_t at = 0; at < b.size();) {
        uint64_t k = std::min<uint64_t>(b.size() - at, 4096 - (a & 4095)), g = t_.cpu(g_).physical(a);
        auto *p = g == ~0ull ? nullptr : static_cast<char *>(t_.memory().at(g, k));
        if (!p) return false;
        std::lock_guard l(m_);
        memcpy(p, b.data() + at, k);
        for (auto &[v, x] : points_) if (x.gpa >= g && x.gpa < g + k) { x.was = static_cast<uint8_t>(p[x.gpa - g]); p[x.gpa - g] = static_cast<char>(kInt3); }
        a += k;
        at += k;
    }
    return true;
}

std::string GdbServer::point(const std::string &p)
{
    uint64_t a = 0, n = 0;
    if (p.size() < 4 || p[2] != ',' || !pair(p.c_str() + 3, a, n)) return "E01";
    bool on = p[0] == 'Z';
    std::lock_guard g(m_);
    if (p[1] == '0') {
        auto i = points_.find(a);
        if (!on) {
            if (i == points_.end()) return "OK";
            if (auto *b = t_.memory().ptr<uint8_t>(i->second.gpa); b && *b == kInt3) *b = i->second.was;
            points_.erase(i);
            return "OK";
        }
        if (i != points_.end()) return "OK";
        uint64_t gpa = t_.cpu(g_).physical(a);
        auto *b = gpa == ~0ull ? nullptr : t_.memory().ptr<uint8_t>(gpa);
        if (!b) return "E14";                          // not in memory now: gdb says so
        points_[a] = {gpa, *b};
        *b = kInt3;
        return "OK";
    }
    if (p[1] < '1' || p[1] > '4') return "";
    // Watching for reads alone is something the processor cannot do.
    HardwarePoint h{a, p[1] == '1' ? 1 : static_cast<int>(n), p[1] == '1' ? HardwarePoint::Run : p[1] == '2' ? HardwarePoint::Write : HardwarePoint::Any};
    if (p[1] == '3') return "";
    if (h.size != 1 && h.size != 2 && h.size != 4 && h.size != 8) return "E22";
    auto i = std::find(hard_.begin(), hard_.end(), h);
    if (!on) { if (i != hard_.end()) hard_.erase(i); return "OK"; }
    if (i == hard_.end()) { if (hard_.size() >= 4 || a % static_cast<uint64_t>(h.size)) return "E28"; hard_.push_back(h); }
    return "OK";
}

} // namespace qv
