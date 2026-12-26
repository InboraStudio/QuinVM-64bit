#include "virgl.h"
#include "context.h"
#include "../pc.h"
#include "../wait.h"
#include <chrono>
#include <cstring>
#include <epoxy/gl.h>
extern "C" {
#include <virgl/virglrenderer.h>
}

namespace qv {

struct Virgl::Gl {
    GlContexts contexts;
    void *own = nullptr;                               // the context pictures are copied with
    bool renderer = false;
    GLuint from = 0, to = 0;
    bool current() { return contexts.use(own); }
};

Virgl::Virgl(Screen &screen, GlShare share) : screen_(screen), gl_(std::make_unique<Gl>())
{
    thread_ = std::thread([this, share] { nameThread("quin-graphics"); loop(share); });
}

Virgl::~Virgl()
{
    quit_ = true;
    wake();
    thread_.join();
}

bool Virgl::ready(std::string *why)
{
    std::unique_lock g(m_);
    cv_.wait(g, [this] { return state_ != Starting; });
    if (why) *why = error_;
    return state_ == Ready;
}

void Virgl::wake()
{
    poke_.store(true, std::memory_order_seq_cst);
    if (asleep_.load(std::memory_order_seq_cst)) { std::lock_guard g(m_); cv_.notify_all(); }
}

void Virgl::run(const std::function<void()> &f)
{
    if (std::this_thread::get_id() == thread_.get_id()) { f(); return; }
    std::lock_guard one(callers_);
    std::unique_lock g(m_);
    if (state_ == Failed) return;
    call_ = &f;
    cv_.notify_all();
    poke_ = true;
    cv_.wait(g, [this] { return !call_ || state_ == Failed; });
    call_ = nullptr;
}

// ── the thread ──────────────────────────────────────────────────────────────

void Virgl::loop(GlShare share)
{
    using Clock = std::chrono::steady_clock;
    PreciseWait nap;
    bool ok = begin(share);
    { std::lock_guard g(m_); state_ = ok ? Ready : Failed; }
    cv_.notify_all();
    if (!ok) { end(); return; }
    auto idle = Clock::now();
    while (!quit_) {
        bool did = false;
        if (poke_.exchange(false)) {
            const std::function<void()> *f;
            { std::lock_guard g(m_); f = call_; }
            if (f) {
                (*f)();
                { std::lock_guard g(m_); call_ = nullptr; }
                cv_.notify_all();
            }
            did = true;
        }
        if (work && work()) did = true;
        if (waiting_ != reached_) {
            virgl_renderer_poll();
            if (waiting_ == reached_) did = true;
        }
        // Quin waits for each answer before it sends the next command, so the next one is usually a moment away.
        auto now = Clock::now();
        if (did) idle = now;
        auto quiet = now - idle;
        if (quiet < std::chrono::microseconds(60)) { __builtin_ia32_pause(); continue; }
        if (waiting_ != reached_) { nap.sleep(30000); continue; }
        std::unique_lock g(m_);
        asleep_.store(true, std::memory_order_seq_cst);
        cv_.wait(g, [this] { return poke_.load(std::memory_order_seq_cst) || quit_; });
        asleep_ = false;
    }
    { std::lock_guard g(m_); state_ = Failed; }        // nobody waits for this thread any more
    cv_.notify_all();
    end();
}

bool Virgl::begin(GlShare share)
{
    auto &g = *gl_;
    auto fail = [this](const char *what) { error_ = what; return false; };
    if (const char *why = g.contexts.open(share)) return fail(why);
    if (!(g.own = g.contexts.make(3, 3)) || !g.current()) return fail("the graphics driver is too old: OpenGL 3.3 is needed");
    card_ = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
    if (card_.find("llvmpipe") != std::string::npos || card_.find("softpipe") != std::string::npos || card_.find("GDI Generic") != std::string::npos) return fail("OpenGL here runs on the processor, which is slower than Quin's own drawing");
    glGenFramebuffers(1, &g.from);
    glGenFramebuffers(1, &g.to);
    {
        std::lock_guard k(screen_.m);
        for (auto &f : screen_.gl) glGenTextures(1, &f.texture);
    }
    static virgl_renderer_callbacks cb = [] {
        virgl_renderer_callbacks c{};
        c.version = 1;
        c.write_fence = [](void *self, uint32_t id) {
            auto *v = static_cast<Virgl *>(self);
            v->reached_ = id;
            if (v->fenced) v->fenced(id);
        };
        c.create_gl_context = [](void *self, int, virgl_renderer_gl_ctx_param *p) -> void * {
            return static_cast<Virgl *>(self)->gl_->contexts.make(p->major_ver, p->minor_ver);
        };
        c.destroy_gl_context = [](void *self, void *ctx) { static_cast<Virgl *>(self)->gl_->contexts.destroy(ctx); };
        c.make_current = [](void *self, int, void *ctx) {
            return static_cast<Virgl *>(self)->gl_->contexts.use(ctx) ? 0 : -1;
        };
        return c;
    }();
    if (virgl_renderer_init(this, 0, &cb)) return fail("virglrenderer does not work with this graphics driver");
    g.renderer = true;
    std::lock_guard k(screen_.m);
    screen_.grab = [this](std::vector<uint32_t> &px, int &w, int &h) { bool r = false; run([&] { r = grab(px, w, h); }); return r; };
    return true;
}

void Virgl::end()
{
    auto &g = *gl_;
    if (g.renderer) virgl_renderer_cleanup(this);
    if (g.own && g.current()) {
        std::lock_guard k(screen_.m);
        screen_.grab = nullptr;
        for (auto &f : screen_.gl) {
            if (f.texture) glDeleteTextures(1, &f.texture);
            for (void **s : {&f.drawn, &f.released}) if (*s) glDeleteSync(static_cast<GLsync>(*s));
            f = {};
        }
        glDeleteFramebuffers(1, &g.from);
        glDeleteFramebuffers(1, &g.to);
    }
    g.contexts.use(nullptr);
    if (g.own) g.contexts.destroy(g.own);
    gl_ = std::make_unique<Gl>();                      // the old one goes on this thread, where it was made
}

void Virgl::fence(uint32_t id)
{
    waiting_ = id;
    if (virgl_renderer_create_fence(static_cast<int>(id), 0)) { reached_ = id; if (fenced) fenced(id); }
}

void Virgl::reset()
{
    hide();
    virgl_renderer_force_ctx_0();
    virgl_renderer_reset();
    waiting_ = reached_;
}

// ── the picture ─────────────────────────────────────────────────────────────

// Quin goes on drawing in the same texture at once, so what the window gets is a copy, made on the graphics card.
// There are three: one being copied to, the newest finished one, and the one the window is showing.
void Virgl::show(uint32_t texture, int w, int h, bool upsideDown)
{
    auto &g = *gl_;
    // What Quin drew has to be finished before it is copied: the mark is left in the context that drew it.
    GLsync before = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    if (!g.current()) { glDeleteSync(before); return; }
    glWaitSync(before, 0, GL_TIMEOUT_IGNORED);
    glDeleteSync(before);
    GlPicture *p;
    { std::lock_guard k(screen_.m); p = &screen_.gl[screen_.glBack]; }         // nobody else touches this one
    if (p->released) { glWaitSync(static_cast<GLsync>(p->released), 0, GL_TIMEOUT_IGNORED); glDeleteSync(static_cast<GLsync>(p->released)); p->released = nullptr; }
    // Two frames may wait for the graphics card, not more: otherwise it falls behind the hand.
    if (p->drawn) { glClientWaitSync(static_cast<GLsync>(p->drawn), GL_SYNC_FLUSH_COMMANDS_BIT, 100000000); glDeleteSync(static_cast<GLsync>(p->drawn)); p->drawn = nullptr; }
    glBindTexture(GL_TEXTURE_2D, p->texture);
    if (p->w != w || p->h != h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_BGRA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        p->w = w;
        p->h = h;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g.from);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g.to);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, p->texture, 0);
    if (upsideDown) glBlitFramebuffer(0, h, w, 0, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    else glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);       // Quin may delete its texture
    p->drawn = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    virgl_renderer_force_ctx_0();                      // it does not know that another context was in use
    {
        std::lock_guard k(screen_.m);
        std::swap(screen_.glBack, screen_.glReady);
        screen_.glFresh = screen_.glShown = true;
        screen_.width = w;
        screen_.height = h;
        screen_.pixels = nullptr;
        screen_.raw = false;
        screen_.countFrame();
    }
    screen_.notify();
}

void Virgl::hide()
{
    std::lock_guard k(screen_.m);
    if (!screen_.glShown) return;
    screen_.glShown = screen_.glFresh = false;
    screen_.width = screen_.height = 0;
}

bool Virgl::grab(std::vector<uint32_t> &px, int &w, int &h)
{
    auto &g = *gl_;
    GlPicture p;
    {
        std::lock_guard k(screen_.m);
        if (!screen_.glShown) return false;
        p = screen_.gl[screen_.glFresh ? screen_.glReady : screen_.glFront];
    }
    if (!p.w || !g.current()) return false;
    w = p.w;
    h = p.h;
    px.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g.from);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, p.texture, 0);
    glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, px.data());
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    virgl_renderer_force_ctx_0();
    return true;
}

} // namespace qv
