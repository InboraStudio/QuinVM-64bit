// sound.cpp -- the PC's sound, through its PulseAudio interface (PipeWire has the same one).
#include "../engine/sound.h"
#include <cstdint>
#include <ctime>
#include <dlfcn.h>
#include <type_traits>
#include <utility>

namespace qv {
namespace {

// Found while running, so QuinVM needs no sound packages to be built or to start. These declarations are libpulse's.

struct PaSpec { int format; uint32_t rate; uint8_t channels; };
struct PaMap { uint8_t channels; int map[32]; };
struct PaVolume { uint8_t channels; uint32_t values[32]; };
struct PaBuffer { uint32_t maxlength, tlength, prebuf, minreq, fragsize; };
struct PaDevice {                                      // the common start of pa_sink_info and pa_source_info
    const char *name; uint32_t index; const char *description; PaSpec spec; PaMap map; uint32_t owner; PaVolume volume; int mute;
    uint32_t monitorOf; const char *monitorName; uint64_t latency; const char *driver; int flags; void *props;
};
using ListCallback = void (*)(void *context, const PaDevice *, int end, void *self);

struct Pulse {
    void *simple = nullptr, *full = nullptr;
    void *(*open)(const char *, const char *, int, const char *, const char *, const PaSpec *, const PaMap *, const PaBuffer *, int *) = nullptr;
    int (*write)(void *, const void *, size_t, int *) = nullptr;
    int (*read)(void *, void *, size_t, int *) = nullptr;
    void (*free)(void *) = nullptr;
    void *(*loopNew)() = nullptr;
    void *(*loopApi)(void *) = nullptr;
    int (*loopPrepare)(void *, int) = nullptr;
    int (*loopPoll)(void *) = nullptr;
    int (*loopDispatch)(void *) = nullptr;
    void (*loopFree)(void *) = nullptr;
    void *(*contextNew)(void *, const char *) = nullptr;
    int (*connect)(void *, const char *, int, const void *) = nullptr;
    int (*state)(void *) = nullptr;
    void (*disconnect)(void *) = nullptr;
    void (*unref)(void *) = nullptr;
    void *(*sinks)(void *, ListCallback, void *) = nullptr;
    void *(*sources)(void *, ListCallback, void *) = nullptr;
    void (*operationUnref)(void *) = nullptr;
    const char *(*prop)(void *, const char *) = nullptr;

    static const Pulse *get()
    {
        static Pulse p;
        static bool ok = p.load();
        return ok ? &p : nullptr;
    }
private:
    bool load()
    {
        simple = dlopen("libpulse-simple.so.0", RTLD_NOW);
        full = dlopen("libpulse.so.0", RTLD_NOW);
        if (!simple || !full) return false;
        bool ok = true;
        auto f = [&](void *lib, const char *name, auto &to) { to = reinterpret_cast<std::remove_reference_t<decltype(to)>>(dlsym(lib, name)); ok &= to != nullptr; };
        f(simple, "pa_simple_new", open); f(simple, "pa_simple_write", write); f(simple, "pa_simple_read", read); f(simple, "pa_simple_free", free);
        f(full, "pa_mainloop_new", loopNew); f(full, "pa_mainloop_get_api", loopApi); f(full, "pa_mainloop_free", loopFree);
        f(full, "pa_mainloop_prepare", loopPrepare); f(full, "pa_mainloop_poll", loopPoll); f(full, "pa_mainloop_dispatch", loopDispatch);
        f(full, "pa_context_new", contextNew); f(full, "pa_context_connect", connect); f(full, "pa_context_get_state", state);
        f(full, "pa_context_disconnect", disconnect); f(full, "pa_context_unref", unref);
        f(full, "pa_context_get_sink_info_list", sinks); f(full, "pa_context_get_source_info_list", sources);
        f(full, "pa_operation_unref", operationUnref); f(full, "pa_proplist_gets", prop);
        return ok;
    }
};

class PulseStream final : public SoundStream {
public:
    PulseStream(const Pulse &p, void *s) : p_(p), s_(s) {}
    ~PulseStream() override { p_.free(s_); }
    bool write(const int16_t *f, size_t n) override { return p_.write(s_, f, n * 4, nullptr) >= 0; }
    bool read(int16_t *f, size_t n) override { return p_.read(s_, f, n * 4, nullptr) >= 0; }
private:
    const Pulse &p_;
    void *s_;
};

class Pc final : public SoundSystem {
public:
    Pc(const Pulse &p, std::string app) : p_(p), app_(std::move(app)) {}

    std::unique_ptr<SoundStream> open(const std::string &id, bool mic, uint32_t rate) override
    {
        PaSpec spec{3 /* 16 bit, little endian */, rate, 2};
        uint32_t ms = rate * 4 / 1000, any = ~0u;
        PaBuffer b{any, ms * 24, any, ms * 5, ms * 5};
        void *s = p_.open(nullptr, app_.c_str(), mic ? 2 : 1, id.empty() ? nullptr : id.c_str(), mic ? "Microphone" : "Sound", &spec, nullptr, &b, nullptr);
        if (!s) return nullptr;
        return std::make_unique<PulseStream>(p_, s);
    }

    // The same names tools/audio-devices.py gives them, because Quin's Settings remembers a device by its name.
    std::vector<SoundDevice> devices(bool mics) override
    {
        Found f{p_, mics, false, {}};
        void *loop = p_.loopNew();
        void *ctx = loop ? p_.contextNew(p_.loopApi(loop), app_.c_str()) : nullptr;
        if (ctx && p_.connect(ctx, nullptr, 1 /* do not start a server */, nullptr) >= 0) {
            timespec t;
            clock_gettime(CLOCK_MONOTONIC, &t);
            int64_t end = t.tv_sec * 1000 + t.tv_nsec / 1000000 + 1500;
            void *op = nullptr;
            while (!f.done) {
                int state = p_.state(ctx);
                if (state >= 5) break;                 // refused, or ended
                if (state == 4 && !op && !(op = (mics ? p_.sources : p_.sinks)(ctx, one, &f))) break;
                clock_gettime(CLOCK_MONOTONIC, &t);
                if (t.tv_sec * 1000 + t.tv_nsec / 1000000 > end) break;
                if (p_.loopPrepare(loop, 100000) < 0 || p_.loopPoll(loop) < 0 || p_.loopDispatch(loop) < 0) break;
            }
            if (op) p_.operationUnref(op);
            p_.disconnect(ctx);
        }
        if (ctx) p_.unref(ctx);
        if (loop) p_.loopFree(loop);
        return bestFirst(std::move(f.v));
    }

private:
    static void one(void *, const PaDevice *d, int end, void *self)
    {
        auto &f = *static_cast<Found *>(self);
        if (end || !d) { f.done = true; return; }
        std::string id = d->name ? d->name : "";
        if ((f.mics && d->monitorOf != ~0u) || (id.rfind("alsa_", 0) && id.rfind("bluez_", 0))) return;        // not a real device
        const char *nick = d->props ? f.p.prop(d->props, "node.nick") : nullptr;
        std::string name = deviceName(nick && *nick ? nick : d->description ? d->description : id);
        if (id.find(".hdmi-") != std::string::npos) name = deviceName(name + " (monitor)");
        else if (id.find(".pci-") != std::string::npos) name = deviceName("Built-in audio (" + name + ")");
        f.v.push_back({id, name});
    }
    struct Found { const Pulse &p; bool mics, done; std::vector<SoundDevice> v; };
    const Pulse &p_;
    std::string app_;
};

} // namespace

std::unique_ptr<SoundSystem> SoundSystem::pc(const std::string &app) { auto *p = Pulse::get(); return p ? std::make_unique<Pc>(*p, app) : nullptr; }

} // namespace qv
