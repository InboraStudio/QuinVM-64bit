#include "net.h"
#include "../pc.h"
#include <cstring>
#include <libslirp.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

namespace qv {
namespace {
constexpr uint8_t kMac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
constexpr size_t kHeader = 10;                         // in front of every packet; all zero, no offloads
constexpr size_t kMaxFrame = 1514, kMaxPending = 4096;
constexpr int64_t kLinger = 50000;                     // ns
constexpr uint32_t kHasMac = 1u << 5;

in_addr ip(const char *s) { in_addr a; inet_pton(AF_INET, s, &a); return a; }
}

#ifdef _WIN32
using Socket = slirp_os_socket;
static int number(Socket s) { return fromSocket(s); }
constexpr uint32_t kSlirp = 6;                         // the first version that knows Windows's sockets
const auto fillPolls = slirp_pollfds_fill_socket;
#else
using Socket = int;
static int number(Socket s) { return s; }
constexpr uint32_t kSlirp = 1;
const auto fillPolls = slirp_pollfds_fill;
#endif

struct Net::Callbacks {
    static ssize_t send(const void *buf, size_t len, void *self)
    {
        if (len <= kMaxFrame) static_cast<Net *>(self)->receive(static_cast<const uint8_t *>(buf), len);
        return static_cast<ssize_t>(len);              // a lost packet is sent again by TCP
    }
    static void error(const char *msg, void *self) { static_cast<Net *>(self)->say_(std::string("network: ") + msg); }
    static int64_t now(void *)
    {
        timespec t;
        clock_gettime(CLOCK_MONOTONIC, &t);
        return t.tv_sec * 1000000000ll + t.tv_nsec;
    }
    // Timers are only used to announce an IPv6 router, which is off.
    static void *timerNew(SlirpTimerCb, void *, void *) { return new char; }
    static void timerFree(void *t, void *) { delete static_cast<char *>(t); }
    static void timerMod(void *, int64_t, void *) {}
    static void fd(Socket, void *) {}
    static void kick(void *self) { static_cast<Net *>(self)->wake(); }
    static int addPoll(Socket s, int ev, void *v)
    {
        auto &fds = *static_cast<std::vector<pollfd> *>(v);
        short e = 0;
        if (ev & SLIRP_POLL_IN) e |= POLLIN;
        if (ev & SLIRP_POLL_OUT) e |= POLLOUT;
        if (ev & SLIRP_POLL_PRI) e |= POLLPRI;
        fds.push_back({number(s), e, 0});
        return static_cast<int>(fds.size()) - 1;
    }
    static int events(int i, void *v)
    {
        short e = (*static_cast<std::vector<pollfd> *>(v))[static_cast<size_t>(i)].revents;
        return (e & POLLIN ? SLIRP_POLL_IN : 0) | (e & POLLOUT ? SLIRP_POLL_OUT : 0) | (e & POLLPRI ? SLIRP_POLL_PRI : 0) |
               (e & POLLERR ? SLIRP_POLL_ERR : 0) | (e & POLLHUP ? SLIRP_POLL_HUP : 0);
    }
};

Net::Net(GuestMemory &mem, std::vector<PortForward> forwards, std::function<void(const std::string &)> say)
    : PciDevice(0x1AF4, 0x1000, 0x02, 0x00, 0x00), mem_(mem), forwards_(std::move(forwards)), say_(std::move(say))
{
    set16(0x2C, 0x1AF4);
    set16(0x2E, 1);                                    // an older style device says its kind here: network
    setBar(0, 64, true);
    reset();
}

Net::~Net()
{
    quit_ = true;
    if (thread_.joinable()) { wake(); thread_.join(); }
    if (slirp_) slirp_cleanup(slirp_);
    if (event_ >= 0) close(event_);
}

bool Net::start(std::string &err)
{
    static const SlirpCb cb = [] {
        SlirpCb c{};
        c.send_packet = Callbacks::send;
        c.guest_error = Callbacks::error;
        c.clock_get_ns = Callbacks::now;
        c.timer_new = Callbacks::timerNew;
        c.timer_free = Callbacks::timerFree;
        c.timer_mod = Callbacks::timerMod;
#ifdef _WIN32
        c.register_poll_socket = Callbacks::fd;
        c.unregister_poll_socket = Callbacks::fd;
#else
        c.register_poll_fd = Callbacks::fd;
        c.unregister_poll_fd = Callbacks::fd;
#endif
        c.notify = Callbacks::kick;
        return c;
    }();
    SlirpConfig c{};
    c.version = kSlirp;
    c.in_enabled = true;
    c.vnetwork = ip("10.0.2.0");
    c.vnetmask = ip("255.255.255.0");
    c.vhost = ip("10.0.2.2");
    c.vdhcp_start = ip("10.0.2.15");
    c.vnameserver = ip("10.0.2.3");
    event_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    slirp_ = event_ >= 0 ? slirp_new(&c, &cb, this) : nullptr;
    if (!slirp_) { err = "The network could not be started"; return false; }
    for (auto &f : forwards_)
        if (slirp_add_hostfwd(slirp_, 0, ip("0.0.0.0"), f.host, ip("10.0.2.15"), f.guest) < 0)
            say_("port " + std::to_string(f.host) + " of this PC is already in use, so Quin's port " + std::to_string(f.guest) + " cannot be reached through it");
    thread_ = std::thread([this] { nameThread("quin-net"); loop(); });
    return true;
}

void Net::wake()
{
    uint64_t one = 1;
    if (event_ >= 0 && write(event_, &one, sizeof one) < 0) {}         // full: it is awake already
}

// ── registers, on the CPUs' threads ─────────────────────────────────────────

void Net::reset()
{
    for (auto &q : q_) q.reset(kSize);
    pfn_[0] = pfn_[1] = 0;
    features_ = 0;
    sel_ = 0;
    status_ = 0;
}

uint64_t Net::barRead(int, uint64_t off, int size)
{
    if (off >= 0x14) {
        uint64_t v = 0;
        for (int i = 0; i < size; i++) {
            uint64_t k = off - 0x14 + static_cast<uint64_t>(i);
            uint8_t b = k < 6 ? kMac[k] : k == 6 ? 1 : 0;              // then: the cable is in
            v |= static_cast<uint64_t>(b) << (8 * i);
        }
        return v;
    }
    std::lock_guard g(m_);
    switch (off) {
    case 0x00: return kHasMac;
    case 0x04: return features_;
    case 0x08: return sel_ < 2 ? pfn_[sel_] : 0;
    case 0x0C: return sel_ < 2 ? kSize : 0;
    case 0x0E: return sel_;
    case 0x12: return status_;
    }
    return 0;
}

void Net::barWrite(int, uint64_t off, int, uint64_t v)
{
    if (off == 0x10) { wake(); return; }
    std::lock_guard g(m_);
    switch (off) {
    case 0x04: features_ = static_cast<uint32_t>(v) & kHasMac; break;
    case 0x08:
        if (sel_ < 2) {
            auto &q = q_[sel_];
            q.reset(kSize);
            pfn_[sel_] = static_cast<uint32_t>(v);
            if (!v) break;
            q.desc = (v & 0xFFFFFFFF) << 12;
            q.avail = q.desc + 16u * kSize;
            q.used = (q.avail + 6 + 2u * kSize + 4095) & ~4095ull;
            q.enabled = true;
        }
        break;
    case 0x0E: sel_ = static_cast<uint16_t>(v); break;
    case 0x12: status_ = static_cast<uint8_t>(v); if (!status_) reset(); break;
    }
}

// ── the network's own thread ────────────────────────────────────────────────

void Net::transmit()
{
    uint8_t f[kMaxFrame];
    for (int k = 0; k < 512; k++) {                    // then the answers get their turn
        size_t n = 0;
        {
            std::lock_guard g(m_);
            Chain c;
            if (!(status_ & 4) || !q_[1].pop(mem_, c)) return;
            for (auto &i : c.out) n += i.iov_len;
            n = n > kHeader && n - kHeader <= kMaxFrame ? copyOut(c.out, f, n - kHeader, kHeader) : 0;
            q_[1].push(mem_, c.head, 0);
        }
        if (n) { sent += n; slirp_input(slirp_, f, static_cast<int>(n)); }
    }
    wake();
}

bool Net::give(const uint8_t *f, size_t len)
{
    static const uint8_t zero[kHeader] = {};
    Chain c;
    if (!q_[0].pop(mem_, c)) return false;
    size_t n = copyIn(c.in, zero, kHeader);
    n += copyIn(c.in, f, len, kHeader);
    q_[0].push(mem_, c.head, static_cast<uint32_t>(n));
    received += len;
    return true;
}

// From libslirp, for each packet: straight into Quin's memory, or kept when it has no room.
void Net::receive(const uint8_t *f, size_t len)
{
    std::lock_guard g(m_);
    if (!(status_ & 4) || (pending_.empty() && give(f, len))) return;
    if (pending_.size() < kMaxPending) pending_.emplace_back(f, f + len);
}

void Net::deliver()
{
    std::lock_guard g(m_);
    if (!(status_ & 4)) pending_.clear();
    while (!pending_.empty() && give(pending_.front().data(), pending_.front().size())) pending_.pop_front();
}

void Net::loop()
{
    std::vector<pollfd> fds;
    auto asked = [this] { std::lock_guard g(m_); return q_[1].waiting(mem_) || (!pending_.empty() && q_[0].waiting(mem_)); };
    auto quiet = [this](bool on) { std::lock_guard g(m_); q_[1].quiet(mem_, on); };
    uint64_t seen = 0;
    int64_t busy = 0;
    while (!quit_) {
        // While this thread is busy it looks at the queue by itself, and Quin need not leave the processor to say so.
        quiet(true);
        transmit();
        deliver();
        // The next packet usually follows within moments: worth watching both sides for, because falling asleep takes longer.
        uint64_t moved = received + sent;
        int64_t now = Callbacks::now(nullptr);
        if (moved != seen) { seen = moved; busy = now; }
        bool more = now - busy < kLinger;
        if (!more) { quiet(false); more = asked(); }
        fds.assign(1, {event_, POLLIN, 0});
        uint32_t ms = 1000;
        fillPolls(slirp_, &ms, Callbacks::addPoll, &fds);
        int r = poll(fds.data(), fds.size(), more ? 0 : static_cast<int>(ms));
        if (fds[0].revents) { uint64_t n; while (read(event_, &n, sizeof n) > 0) {} }
        slirp_pollfds_poll(slirp_, r < 0, Callbacks::events, &fds);
    }
}

void Net::state(Archive &a)
{
    PciDevice::state(a);
    a & pfn_ & features_ & sel_ & status_;
    for (auto &q : q_) { q.state(a); a.check(q.size == kSize); }
    if (a.bad) reset();
    size_t n = a.count(pending_.size(), 8);
    if (a.loading) pending_.resize(std::min<size_t>(n, kMaxPending));
    for (auto &p : pending_) a & p;
}

} // namespace qv
