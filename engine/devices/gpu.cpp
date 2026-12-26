#include "gpu.h"
#include <cstring>
extern "C" {
#include <virgl/virglrenderer.h>
}

struct virgl_box { uint32_t x, y, z, w, h, d; };        // virglrenderer only names it

namespace qv {
namespace {

struct Hdr { uint32_t type, flags; uint64_t fence; uint32_t ctx, ring; };
struct Box { uint32_t x, y, w, h; };
enum : uint32_t {
    kDisplayInfo = 0x100, kCreate2d, kUnref, kSetScanout, kFlush, kTransfer2d, kAttach, kDetach, kCapsetInfo, kCapset,
    kCtxCreate = 0x200, kCtxDestroy, kCtxAttach, kCtxDetach, kCreate3d, kTo3d, kFrom3d, kSubmit3d,
    kUpdateCursor = 0x300, kMoveCursor,
    kOkNoData = 0x1100, kOkDisplayInfo = 0x1101, kOkCapsetInfo, kOkCapset, kErr = 0x1200, kErrMemory, kErrScanout, kErrResource, kErrContext, kErrParameter,
};
constexpr size_t kMaxBytes = 512u << 20;               // of pictures; a guest cannot take more of the PC's memory than this

template <class T> bool read(const IoVec &v, T &t, size_t at = 0) { return copyOut(v, &t, sizeof t, at) == sizeof t; }

} // namespace

Gpu::Gpu(GuestMemory &mem, Screen &screen, uint32_t width, uint32_t height, Virgl *virgl, std::function<void(const std::string &)> log)
    : VirtioDevice(16, 0x03, 0x80, {256, 16}, mem), screen_(screen), width_(width), height_(height), virgl_(virgl), log_(std::move(log))
{
    if (virgl_) virgl_->run([this] { virgl_->work = [this] { return work(); }; virgl_->fenced = [this](uint32_t f) { drawn(f); }; });
}

Gpu::~Gpu()
{
    if (virgl_) virgl_->run([this] { end3d(); virgl_->work = nullptr; virgl_->fenced = nullptr; });
    release();
}

bool Gpu::three() const
{
    if (int t = three_; t >= 0) return t;
    std::string why;
    bool ok = virgl_ && virgl_->ready(&why);
    if (three_.exchange(ok) < 0 && virgl_ && log_) log_(ok ? "graphics: " + virgl_->card() : "Quin draws with the processor: " + why);
    return ok;
}

void Gpu::release()
{
    std::lock_guard g(screen_.m);
    if (scanout_ || (!last_.empty() && screen_.pixels == last_.data())) { screen_.pixels = nullptr; screen_.width = screen_.height = 0; }
    screen_.cursor.argb.clear();
    screen_.cursor.serial++;
    scanout_ = 0;
}

void Gpu::onReset()
{
    if (three_ == 1) virgl_->run([this] { end3d(); });
    std::lock_guard g(m_);
    release();
    res_.clear();
    bytes_ = 0;
}

uint8_t Gpu::configRead(uint32_t off) { return off == 8 ? 1 : off == 12 && three() ? 2 : 0; }        // one screen, two sets of 3D abilities

void Gpu::notify(int queue)
{
    if (queue == 0 && three_ == 1) { rung_ = true; virgl_->wake(); return; }
    std::lock_guard g(m_);
    auto &q = queues_[static_cast<size_t>(queue)];
    Chain c;
    while (q.pop(mem_, c)) {
        uint32_t written = 0;
        if (queue == 0) control(c, written);
        else cursor(c);
        q.push(mem_, c.head, written);
    }
}

uint32_t Gpu::transfer(const IoVec &cmd)
{
    struct { Box b; uint64_t off; uint32_t id, pad; } a;
    if (!read(cmd, a, sizeof(Hdr))) return kErrParameter;
    auto it = res_.find(a.id);
    if (it == res_.end()) return kErrResource;
    auto &r = it->second;
    if (a.b.x > r.w || a.b.y > r.h || a.b.w > r.w - a.b.x || a.b.h > r.h - a.b.y) return kErrParameter;
    if (!a.b.w || !a.b.h) return kOkNoData;
    size_t stride = static_cast<size_t>(r.w) * 4, row = static_cast<size_t>(a.b.w) * 4;
    size_t last = static_cast<size_t>(a.b.h - 1) * stride + row;
    if (a.off > r.backingLen || last > r.backingLen - a.off) return kErrParameter;
    // The window may be reading this picture.
    std::unique_lock lk(screen_.m, std::defer_lock);
    if (a.id == scanout_) lk.lock();
    auto *to = reinterpret_cast<char *>(r.pixels.data()) + static_cast<size_t>(a.b.y) * stride + static_cast<size_t>(a.b.x) * 4;
    if (r.backing.size() == 1) {
        auto *from = static_cast<const char *>(r.backing[0].iov_base) + a.off;
        if (row == stride) memcpy(to, from, last);
        else for (uint32_t y = 0; y < a.b.h; y++) memcpy(to + y * stride, from + y * stride, row);
    } else for (uint32_t y = 0; y < a.b.h; y++) copyOut(r.backing, to + y * stride, row, a.off + y * stride);
    return kOkNoData;
}

void Gpu::control(Chain &c, uint32_t &written)
{
    Hdr h{};
    if (!read(c.out, h)) return;
    Hdr reply{};
    reply.type = kOkNoData;
    if (h.flags & 1) { reply.flags = 1; reply.fence = h.fence; reply.ctx = h.ctx; }
    constexpr size_t H = sizeof(Hdr);
    switch (h.type) {
    case kDisplayInfo: {
        struct { Hdr h; struct { Box b; uint32_t enabled, flags; } mode[16]; } r{};
        r.h = reply;
        r.h.type = kOkDisplayInfo;
        r.mode[0] = {{0, 0, width_, height_}, 1, 0};
        written = static_cast<uint32_t>(copyIn(c.in, &r, sizeof r));
        return;
    }
    case kCreate2d: {
        struct { uint32_t id, format, w, h; } a;
        if (!read(c.out, a, H) || !a.id || res_.count(a.id) || res3d_.count(a.id) || !a.w || !a.h || a.w > 16384 || a.h > 16384) { reply.type = kErrParameter; break; }
        size_t n = static_cast<size_t>(a.w) * a.h;
        if (n * 4 > kMaxBytes - bytes_) { reply.type = kErrMemory; break; }
        auto &r = res_[a.id];
        r.format = a.format; r.w = a.w; r.h = a.h;
        r.pixels.resize(n);
        bytes_ += n * 4;
        break;
    }
    case kUnref: {
        uint32_t id;
        if (!read(c.out, id, H) || !res_.count(id)) { reply.type = kErrResource; break; }
        if (id == scanout_) release();
        bytes_ -= res_[id].pixels.size() * 4;
        res_.erase(id);
        break;
    }
    case kAttach: {
        struct { uint32_t id, n; } a;
        if (!read(c.out, a, H) || !res_.count(a.id)) { reply.type = kErrResource; break; }
        IoVec v;
        size_t len = 0;
        if (!backing(c, a.n, v, len)) { reply.type = kErrParameter; break; }
        res_[a.id].backing = std::move(v);
        res_[a.id].backingLen = len;
        break;
    }
    case kDetach: {
        uint32_t id;
        if (!read(c.out, id, H) || !res_.count(id)) { reply.type = kErrResource; break; }
        res_[id].backing.clear();
        res_[id].backingLen = 0;
        break;
    }
    case kTransfer2d: reply.type = transfer(c.out); break;
    case kSetScanout: {
        struct { Box b; uint32_t scanout, id; } a;
        if (!read(c.out, a, H)) { reply.type = kErrParameter; break; }
        if (a.scanout) { reply.type = kErrScanout; break; }
        if (!a.id) { release(); break; }
        auto it = res_.find(a.id);
        if (it == res_.end()) { reply.type = kErrResource; break; }
        {
            std::lock_guard g(screen_.m);
            auto &r = it->second;
            screen_.pixels = r.pixels.data();
            screen_.width = static_cast<int>(r.w);
            screen_.height = static_cast<int>(r.h);
            screen_.raw = screen_.glShown = screen_.glFresh = false;
            screen_.dirty = {0, 0, screen_.width, screen_.height};
            screen_.countFrame();
            scanout_ = a.id;
        }
        screen_.notify();
        break;
    }
    case kFlush: {
        struct { Box b; uint32_t id, pad; } a;
        if (!read(c.out, a, H) || !res_.count(a.id)) { reply.type = kErrResource; break; }
        if (a.id != scanout_) break;
        auto &r = res_[a.id];
        if (a.b.x > r.w || a.b.y > r.h || a.b.w > r.w - a.b.x || a.b.h > r.h - a.b.y) { reply.type = kErrParameter; break; }
        {
            std::lock_guard g(screen_.m);
            screen_.dirty.add({static_cast<int>(a.b.x), static_cast<int>(a.b.y), static_cast<int>(a.b.w), static_cast<int>(a.b.h)});
            screen_.countFrame();
        }
        screen_.notify();
        break;
    }
    default: reply.type = kErr; break;
    }
    written = static_cast<uint32_t>(copyIn(c.in, &reply, sizeof reply));
}

bool Gpu::backing(const Chain &c, uint32_t n, IoVec &v, size_t &len)
{
    std::vector<uint64_t> list(static_cast<size_t>(std::min(n, 65536u)) * 2);          // address, then length
    if (n > 65536 || copyOut(c.out, list.data(), list.size() * 8, sizeof(Hdr) + 8) != list.size() * 8) return false;
    for (size_t i = 0; i < list.size(); i += 2) {
        auto k = static_cast<uint32_t>(list[i + 1]);
        void *p = mem_.at(list[i], k);
        if (!p) return false;
        v.push_back({p, k});
        len += k;
    }
    return true;
}

// ── 3D: everything here runs on the graphics thread ─────────────────────────

bool Gpu::work()
{
    if (!rung_.exchange(false)) return false;
    auto &q = queues_[0];
    Chain c;
    while (ready() && q.pop(mem_, c)) {
        Hdr h{};
        read(c.out, h);
        uint32_t written = 0;
        uint32_t reply = 0;
        if (h.type == kCapsetInfo || h.type == kCapset) capset(h.type, c, &h, written);
        else {
            control3d(h.type, h.ctx, c, reply);
            if (!reply) { std::lock_guard g(m_); control(c, written); }        // a picture of the processor's, or nothing to do with 3D
            else {
                Hdr r{reply, h.flags & 1, h.flags & 1 ? h.fence : 0, h.flags & 1 ? h.ctx : 0, 0};
                written = static_cast<uint32_t>(copyIn(c.in, &r, sizeof r));
            }
        }
        // A fenced command is answered when the card has carried it out, any other as soon as the card has it.
        if (h.flags & 1) { waiting_.push_back({++fence_, c.head, written}); virgl_->fence(fence_); }
        else q.push(mem_, c.head, written);
    }
    return true;
}

void Gpu::drawn(uint32_t fence)
{
    size_t n = 0;
    while (n < waiting_.size() && static_cast<int32_t>(fence - waiting_[n].fence) >= 0) { if (ready()) queues_[0].push(mem_, waiting_[n].head, waiting_[n].written); n++; }
    waiting_.erase(waiting_.begin(), waiting_.begin() + static_cast<ptrdiff_t>(n));
}

void Gpu::end3d()
{
    waiting_.clear();
    virgl_->reset();                                   // before the memory it was lent goes away
    res3d_.clear();
    contexts_.clear();
    scanout3d_ = 0;
}

bool Gpu::show(uint32_t id)
{
    virgl_renderer_resource_info i{};
    if (virgl_renderer_resource_get_info(static_cast<int>(id), &i) || !i.tex_id || !i.width || !i.height) return false;
    virgl_->show(i.tex_id, static_cast<int>(i.width), static_cast<int>(i.height), i.flags & 1);
    return true;
}

bool Gpu::capset(uint32_t type, Chain &c, void *head, uint32_t &written)
{
    Hdr r = *static_cast<Hdr *>(head);
    r.type = kErrParameter;
    struct { uint32_t id, version; } a{};
    read(c.out, a, sizeof(Hdr));
    uint32_t version = 0, size = 0;
    if (type == kCapsetInfo) {
        struct { Hdr h; uint32_t id, version, size, pad; } o{};
        o.h = r;
        o.h.type = kOkCapsetInfo;
        if (a.id < 2) { o.id = a.id + 1; virgl_renderer_get_cap_set(o.id, &o.version, &o.size); }
        written = static_cast<uint32_t>(copyIn(c.in, &o, sizeof o));
        return true;
    }
    if (a.id == 1 || a.id == 2) virgl_renderer_get_cap_set(a.id, &version, &size);
    if (!size || a.version > version) { written = static_cast<uint32_t>(copyIn(c.in, &r, sizeof r)); return false; }
    std::vector<uint8_t> o(sizeof r + size);
    virgl_renderer_fill_caps(a.id, a.version, o.data() + sizeof r);
    r.type = kOkCapset;
    memcpy(o.data(), &r, sizeof r);
    written = static_cast<uint32_t>(copyIn(c.in, o.data(), o.size()));
    return true;
}

// Leaves `reply` at 0 for what is not a 3D matter.
void Gpu::control3d(uint32_t type, uint32_t ctx, const Chain &c, uint32_t &reply)
{
    constexpr size_t H = sizeof(Hdr);
    auto done = [&](bool ok, uint32_t err = kErrParameter) { reply = ok ? kOkNoData : err; };
    uint32_t id = 0;
    switch (type) {
    case kCtxCreate: {
        struct { uint32_t n, init; char name[64]; } a{};
        if (!read(c.out, a, H) || !ctx || contexts_.count(ctx) || contexts_.size() >= 1024) return done(false, kErrContext);
        bool ok = !virgl_renderer_context_create(ctx, std::min(a.n, 63u), a.name);
        if (ok) contexts_[ctx] = true;
        return done(ok, kErrContext);
    }
    case kCtxDestroy:
        if (!contexts_.erase(ctx)) return done(false, kErrContext);
        virgl_renderer_context_destroy(ctx);
        return done(true);
    case kCtxAttach: case kCtxDetach:
        if (!read(c.out, id, H) || !res3d_.count(id)) return done(false, kErrResource);
        if (!contexts_.count(ctx)) return done(false, kErrContext);
        (type == kCtxAttach ? virgl_renderer_ctx_attach_resource : virgl_renderer_ctx_detach_resource)(static_cast<int>(ctx), static_cast<int>(id));
        return done(true);
    case kCreate3d: {
        virgl_renderer_resource_create_args a{};
        static_assert(sizeof a == 44);
        if (!read(c.out, a, H) || !a.handle || res3d_.count(a.handle)) return done(false, kErrResource);
        { std::lock_guard g(m_); if (res_.count(a.handle)) return done(false, kErrResource); }
        bool ok = !virgl_renderer_resource_create(&a, nullptr, 0);
        if (ok) res3d_[a.handle];
        return done(ok, kErrMemory);
    }
    case kUnref: case kAttach: case kDetach: case kFlush: {
        if (!read(c.out, id, H + (type == kFlush ? sizeof(Box) : 0))) return;
        auto it = res3d_.find(id);
        if (it == res3d_.end()) return;
        if (type == kFlush) { if (id == scanout3d_) show(id); return done(true); }
        if (it->second.attached) { iovec *v; int n; virgl_renderer_resource_detach_iov(static_cast<int>(id), &v, &n); it->second = {}; }
        if (type == kAttach) {
            uint32_t n = 0;
            size_t len = 0;
            IoVec v;
            if (!read(c.out, n, H + 4) || !backing(c, n, v, len)) return done(false);
            it->second.backing = std::move(v);
            it->second.attached = !virgl_renderer_resource_attach_iov(static_cast<int>(id), it->second.backing.data(), static_cast<int>(it->second.backing.size()));
            return done(it->second.attached);
        }
        if (type == kUnref) {
            if (id == scanout3d_) { scanout3d_ = 0; virgl_->hide(); }
            virgl_renderer_resource_unref(id);
            res3d_.erase(it);
        }
        return done(true);
    }
    case kSetScanout: {
        struct { Box b; uint32_t scanout, id; } a;
        if (!read(c.out, a, H) || a.scanout) return;
        if (!res3d_.count(a.id)) { if (scanout3d_) { scanout3d_ = 0; if (!a.id) virgl_->hide(); } return; }
        { std::lock_guard g(m_); scanout_ = 0; }
        scanout3d_ = a.id;
        return done(show(a.id));
    }
    case kTo3d: case kFrom3d: {
        struct { virgl_box b; uint64_t off; uint32_t id, level, stride, layer; } a;
        static_assert(sizeof a == 48);
        if (!read(c.out, a, H) || !res3d_.count(a.id)) return done(false, kErrResource);
        auto f = type == kTo3d ? virgl_renderer_transfer_write_iov(a.id, ctx, static_cast<int>(a.level), a.stride, a.layer, &a.b, a.off, nullptr, 0)
                               : virgl_renderer_transfer_read_iov(a.id, ctx, a.level, a.stride, a.layer, &a.b, a.off, nullptr, 0);
        return done(!f);
    }
    case kSubmit3d: {
        uint32_t n = 0;
        if (!read(c.out, n, H) || (n & 3) || n > 16u << 20) return done(false);
        if (!contexts_.count(ctx)) return done(false, kErrContext);
        stream_.resize(n / 4);
        if (copyOut(c.out, stream_.data(), n, H + 8) != n) return done(false);
        return done(!n || !virgl_renderer_submit_cmd(stream_.data(), static_cast<int>(ctx), static_cast<int>(n / 4)));
    }
    }
}

void Gpu::cursor(const Chain &c)
{
    struct { Hdr h; uint32_t scanout, x, y, pad, id, hotX, hotY, pad2; } a;
    if (!read(c.out, a)) return;
    {
        std::lock_guard g(screen_.m);
        auto &k = screen_.cursor;
        k.x = static_cast<int>(a.x);
        k.y = static_cast<int>(a.y);
        if (a.h.type == kUpdateCursor) {
            auto it = res_.find(a.id);
            bool ok = it != res_.end() && it->second.w == 64 && it->second.h == 64;
            std::vector<uint32_t> now;
            if (ok) now = it->second.pixels;
            // Quin sends the same image again after every flip; only a different one is news for the window.
            if (now != k.argb || k.hotX != static_cast<int>(a.hotX) || k.hotY != static_cast<int>(a.hotY)) {
                k.argb = std::move(now);
                k.hotX = static_cast<int>(a.hotX);
                k.hotY = static_cast<int>(a.hotY);
                k.serial++;
            }
        }
    }
    screen_.notify();
}

// ── saving ──────────────────────────────────────────────────────────────────

void Gpu::settle()
{
    for (bool done = three_ != 1; !done;) {
        virgl_->run([&] { work(); done = waiting_.empty() && !rung_; });
        if (!done) std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

bool Gpu::lost()
{
    bool any = false;
    if (three_ == 1) virgl_->run([&] { any = !contexts_.empty(); });
    return any;
}

void Gpu::state(Archive &a)
{
    VirtioDevice::state(a);
    if (a.loading) three();                            // Quin does not ask again whether there is a card
    std::vector<uint32_t> px;
    int w = 0, h = 0;
    if (!a.loading) {
        decltype(screen_.grab) grab;
        { std::lock_guard g(screen_.m); if (screen_.glShown) grab = screen_.grab; else if (!last_.empty() && screen_.pixels == last_.data()) { px = last_; w = screen_.width; h = screen_.height; } }
        if (grab && !grab(px, w, h)) px.clear();
    }
    std::lock_guard g(m_);
    a.mark("graphics");
    a & width_ & height_ & scanout_ & w & h;
    a.packed(px);
    std::vector<uint32_t> ids;
    for (auto &r : res_) ids.push_back(r.first);
    a & ids;
    for (uint32_t id : ids) {
        if (a.bad) break;
        auto &r = res_[id];
        a & r.format & r.w & r.h;
        a.packed(r.pixels);
        a.check(r.w && r.h && r.w <= 16384 && r.h <= 16384 && r.pixels.size() == static_cast<size_t>(r.w) * r.h);
        std::vector<std::pair<uint64_t, uint64_t>> list;
        for (auto &i : r.backing) list.emplace_back(mem_.address(i.iov_base), i.iov_len);
        list.resize(a.count(list.size(), 16));
        for (auto &l : list) a & l.first & l.second;
        if (!a.loading) continue;
        for (auto &l : list) {
            void *p = mem_.at(l.first, l.second);
            a.check(p);
            if (!p) break;
            r.backing.push_back({p, l.second});
            r.backingLen += l.second;
        }
        bytes_ += r.pixels.size() * 4;
    }
    a.check(!scanout_ || res_.count(scanout_));
    {
        std::lock_guard k(screen_.m);
        auto &c = screen_.cursor;
        a & c.argb & c.hotX & c.hotY & c.x & c.y;
        a.check(c.argb.empty() || c.argb.size() == 64 * 64);
        a.check(px.empty() || (w > 0 && h > 0 && px.size() == static_cast<size_t>(w) * static_cast<size_t>(h)));
        if (!a.loading) return;
        if (a.bad) { c.argb.clear(); scanout_ = 0; res_.clear(); bytes_ = 0; return; }
        c.serial++;
        last_ = std::move(px);
        if (scanout_) { auto &r = res_[scanout_]; screen_.pixels = r.pixels.data(); screen_.width = static_cast<int>(r.w); screen_.height = static_cast<int>(r.h); }
        else if (!last_.empty()) { screen_.pixels = last_.data(); screen_.width = w; screen_.height = h; }
        else return;
        screen_.raw = screen_.glShown = screen_.glFresh = false;
        screen_.dirty = {0, 0, screen_.width, screen_.height};
        screen_.countFrame();
    }
    screen_.notify();
}

} // namespace qv
