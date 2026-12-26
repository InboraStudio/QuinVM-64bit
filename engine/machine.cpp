#include "machine.h"
#include "debug/gdb.h"
#include "debug/symbols.h"
#include "devices/console.h"
#include "devices/gpu.h"
#include "devices/nvme.h"
#include "disk/fresh.h"
#include <chrono>
#include <cstring>
#include "pc.h"
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace qv {

namespace {
constexpr uint64_t kBootScreen = 0xD0000000;
const char *kDebugged = "gdb works with this machine, and its breakpoints would be saved too. Leave gdb first";
}

std::string MachineConfig::check() const
{
    if (cpus < 1 || cpus > kMaxCpus) return "Quin runs on 1 to " + std::to_string(kMaxCpus) + " processors";
    if (memoryMb < 1024) return "Quin needs at least 1 GB of memory";
    if (width < 640 || height < 480 || width > 7680 || height > 4320) return "The screen size must be between 640x480 and 7680x4320";
    if (kernel.empty() != initrd.empty()) return "A kernel file needs its initrd file";
    for (auto &f : folders)
        if (f.path.empty() || access(f.path.c_str(), R_OK | X_OK)) return "The shared folder " + f.path + " cannot be opened";
    if (kernel.empty() && iso.empty()) return "Choose a Quin disc (quin.iso)";
    return {};
}

// What a machine is made of. A saved one is put together again like this, whatever its settings say by then.
struct Shape {
    uint32_t version = 1, memoryMb = 0, width = 0, height = 0;
    int cpus = 0;
    bool network = false, share = false;
    uint64_t disk = 0;
    std::string processor, booted;
    std::vector<std::pair<std::string, std::string>> sound;            // for each card: the PC's output and microphone

    void state(Archive &a)
    {
        a.mark("shape");
        a & version & memoryMb & width & height & cpus & network & share & disk & processor & booted;
        sound.resize(a.count(sound.size(), 16));
        for (auto &c : sound) a & c.first & c.second;
        a.check(version == 1 && memoryMb >= 1024 && memoryMb <= 1048576 && cpus >= 1 && cpus <= MachineConfig::kMaxCpus && width >= 640 && width <= 7680 && height >= 480 && height <= 4320 && sound.size() <= 12);
    }
};

struct Machine::Session final : ExitHandler, DebugTarget {
    Machine &vm;
    std::string load;                                  // the saved state it goes on from; empty: it starts
    Shape shape;
    SavedState saved;
    std::unique_ptr<Disk> iso, disk;
    SnapDisk *snap = nullptr;                          // the same disk, when it can go back
    GuestMemory mem;
    std::unique_ptr<Hypervisor> hv;
    Serial serial;
    Keyboard keyboard;
    Rtc rtc;
    FwCfg fw;
    PciBus pci;
    PciDevice bridge{0x8086, 0x1237, 0x06, 0x00, 0x00};
    std::unique_ptr<Nvme> nvme;
    std::unique_ptr<Gpu> gpu;
    std::unique_ptr<Tablet> tablet;
    std::unique_ptr<Net> net;
    std::unique_ptr<Share> share;
    std::unique_ptr<Console> console;
    std::vector<std::unique_ptr<Ac97>> sound;
    std::vector<std::unique_ptr<Vcpu>> cpus;
    std::vector<std::thread> threads;
    void *bootScreen = nullptr;
    size_t bootScreenSize = 0;

    std::mutex m;
    std::condition_variable cv;
    End end = End::None;
    bool quit = false, hold = false;
    int parked = 0;
    std::atomic<bool> attention{false};
    std::atomic<uint64_t> exits{0};
    std::vector<bool> held;                            // CPUs that a debugger keeps where they are; guarded by m
    std::string error;

    std::unique_ptr<GdbServer> gdb;                    // made and taken away with m_ of the machine held, or by its owner
    std::unique_ptr<CrashLines> crashes;
    std::thread finder;                                // looks for the kernel's symbols, which nobody waits for
    std::mutex symbolsM;
    std::condition_variable symbolsCv;
    bool looked = false;
    std::shared_ptr<Symbols> symbols;

    explicit Session(Machine &v) : vm(v) {}

    ~Session() override
    {
        halt();
        gdb.reset();
        if (finder.joinable()) finder.join();
        crashes.reset();                               // says what it still has to
        console.reset();
        net.reset();
        share.reset();
        sound.clear();
        tablet.reset();
        gpu.reset();
        nvme.reset();                                  // waits for its workers, so the disk below is quiet
        {
            std::lock_guard g(vm.screen.m);
            if (vm.screen.raw) { vm.screen.pixels = nullptr; vm.screen.raw = false; }
        }
        if (disk) disk->flush();
        cpus.clear();
        hv.reset();
        freePages(bootScreen, bootScreenSize);
    }

    void halt()
    {
        { std::lock_guard g(m); quit = true; attention = true; }
        cv.notify_all();
        for (auto &c : cpus) c->kick();
        for (auto &t : threads) if (t.joinable()) t.join();
        threads.clear();
    }

    bool prepare()
    {
        auto &c = vm.cfg_;
        if (!(error = c.check()).empty()) return false;
        uint64_t have = pcMemory(false);
        if ((static_cast<uint64_t>(c.memoryMb) << 20) > have) { error = "This PC has less memory than the machine asks for"; return false; }
        if (!c.iso.empty() && !(iso = Disk::open(c.iso, false, error))) return false;
        if (!(hv = Hypervisor::create(error)) || !openDisk()) return false;
        if (load.empty()) shape = {1, c.memoryMb, c.width, c.height, c.cpus, c.network, c.drives || !c.folders.empty(), disk ? disk->size() : 0, hv->processor(), {}, {}};
        else if (!fits(load, shape, error)) { refused = true; return false; }
        if (load.empty() && disk && lacksPrograms(*disk)) say("this disk has only the part that starts Quin: no wallpapers, no music and not all of its programs. A new machine from a complete disc has them");
        if (load.empty() && disk && c.forceScreen) setQuinScreen(*disk, c.width, c.height);
        if (!mem.allocate(static_cast<uint64_t>(shape.memoryMb) << 20, error)) return false;
        bootScreenSize = (static_cast<size_t>(shape.width) * shape.height * 4 + 4095) & ~size_t{4095};
        bootScreen = newPages(bootScreenSize);
        if (!bootScreen || !hv->addRam(0, mem.lowPtr(), mem.lowSize()) ||
            (mem.highSize() && !hv->addRam(GuestMemory::kHighBase, mem.highPtr(), mem.highSize())) ||
            !hv->addRam(kBootScreen, bootScreen, bootScreenSize)) {
            error = "The guest's memory could not be set up";
            return false;
        }

        crashes = std::make_unique<CrashLines>([this](const std::string &s) { say(s); }, [this] { return kernel(); },
                                               [this](const std::string &name) { return disk ? findProgram(*disk, name) : nullptr; });
        serial.onOutput = [this](const char *s, size_t n) { if (vm.onLog) vm.onLog(s, n); crashes->line(s, n); };
        keyboard.irq = [this](int n, bool level) { hv->irq(n, level); };
        keyboard.reset = [this] { finish(End::Reset); };
        pci.add(0, &bridge);
        if (disk) { nvme = std::make_unique<Nvme>(*disk, mem, *hv); pci.add(2, nvme.get()); }
        gpu = std::make_unique<Gpu>(mem, vm.screen, shape.width, shape.height, vm.virgl_.get(), [this](const std::string &s) { say(s); });
        pci.add(3, gpu.get());
        tablet = std::make_unique<Tablet>(mem);
        pci.add(4, tablet.get());
        if (shape.network) {
            net = std::make_unique<Net>(mem, c.forwards, [this](const std::string &s) { say(s); });
            if (!net->start(error)) return false;
            pci.add(5, net.get());
        }
        if (shape.share) { share = std::make_unique<Share>(mem, c.folders, c.drives, [this](const std::string &s) { say(s); }); pci.add(6, share.get()); }
        console = std::make_unique<Console>(mem, vm.link);
        pci.add(7, console.get());
        if (c.sound != MachineConfig::Sound::Off || !shape.sound.empty()) addSound();
        for (int i = 0; i < shape.cpus; i++) {
            auto v = hv->createVcpu(i, shape.cpus, error);
            if (!v) return false;
            cpus.push_back(std::move(v));
        }
        held.assign(cpus.size(), false);
        if (!(load.empty() ? boot() : goOn())) return false;
        finder = std::thread([this] {
            BootSource s;
            s.iso = iso.get();
            s.system = disk.get();
            s.kernelFile = vm.cfg_.kernel;
            auto k = findKernel(s, mem);
            { std::lock_guard g(symbolsM); symbols = std::move(k); looked = true; }
            symbolsCv.notify_all();
        });
        if (vm.cfg_.gdb.empty()) return true;
        held.assign(cpus.size(), true);
        attention = true;
        gdb = std::make_unique<GdbServer>(*this);
        return gdb->start(std::exchange(vm.cfg_.gdb, ""), true, error);
    }

    // The symbols of the kernel that runs, or nullptr when it is none of those that can be found.
    std::shared_ptr<Symbols> kernel()
    {
        std::unique_lock g(symbolsM);
        symbolsCv.wait(g, [this] { return looked; });
        return symbols;
    }

    // ── for the debugger ──
    int cpuCount() override { return static_cast<int>(cpus.size()); }
    Vcpu &cpu(int i) override { return *cpus[static_cast<size_t>(i)]; }
    GuestMemory &memory() override { return mem; }
    void holdAll() override
    {
        std::unique_lock g(m);
        holdLocked();
        cv.wait(g, [this] { return quit || parked == static_cast<int>(cpus.size()); });
    }
    void holdLocked()
    {
        held.assign(cpus.size(), true);
        attention = true;
        for (auto &c : cpus) c->kick();
    }
    void letGo(const std::vector<bool> &which) override
    {
        std::lock_guard g(m);
        for (size_t i = 0; i < held.size(); i++) held[i] = !which[i];
        attend();
        cv.notify_all();
    }
    void attend() { attention = quit || hold || std::find(held.begin(), held.end(), true) != held.end(); }

    bool boot()
    {
        auto &c = vm.cfg_;
        BootSource s;
        s.iso = iso.get();
        s.system = disk.get();
        s.kernelFile = c.kernel;
        s.initrdFile = c.initrd;
        s.pick = c.pick;
        EntryPoint e;
        if (!loadQuin(s, {kBootScreen, c.width, c.height}, c.cpus, mem, e, error)) return false;
        shape.booted = vm.booted_ = e.what;
        if (!cpus[0]->enter32(e.eip, e.eax, e.ebx)) { error = "The first processor could not be started"; return false; }
        showBootScreen();
        return true;
    }

    bool openDisk()
    {
        auto &c = vm.cfg_;
        if (c.disk.empty()) return true;
        if (c.snapshots.empty()) return static_cast<bool>(disk = Disk::open(c.disk, true, error));
        if (c.fresh) SnapDisk::dropSuspended(c.snapshots);
        auto d = SnapDisk::open(c.disk, c.snapshots, error);
        if (!d) return false;
        snap = d.get();
        snap->say = [this](const std::string &s) { say(s); };
        disk = std::move(d);
        if (vm.back_) {
            int id = std::exchange(vm.back_, 0);
            bool memory = false;
            for (auto &s : snap->list()) if (s.id == id) memory = s.memory;
            Shape x;                                   // looked at before the disk is changed for it
            if (memory && !fits(SnapDisk::stateFile(c.snapshots, id), x, error)) { refused = true; return false; }
            if (!snap->revert(id, error)) { refused = true; return false; }
            if (memory) load = SnapDisk::stateFile(c.snapshots, id);
        } else if (snap->suspended()) load = SnapDisk::suspendedFile(c.snapshots);
        return true;
    }
    bool refused = false;                              // the snapshot is at fault, not the machine

    // Can a machine go on here from this file? What it was made of is in `of`.
    bool fits(const std::string &file, Shape &of, std::string &err)
    {
        std::string head;
        if (!readHead(file, head, err)) return false;
        Archive a(std::move(head));
        of.state(a);
        if (a.bad || !a.ended()) err = "The saved state is damaged";
        else if (of.processor != hv->processor()) err = "This was saved on another processor, or before the PC's processor changed what it can do. Quin cannot go on with this one";
        else if (of.disk != disk->size()) err = "The saved state belongs to another disk";
        else return true;
        return false;
    }

    // Everything there is, in the order it can be put back.
    void state(Archive &a)
    {
        a.mark("machine");
        std::string picture;
        if (!a.loading) picture.assign(static_cast<char *>(bootScreen), bootScreenSize);
        a & picture;
        a.check(picture.size() == bootScreenSize);
        if (a.loading && !a.bad) memcpy(bootScreen, picture.data(), bootScreenSize);
        bool booting;
        { std::lock_guard g(vm.screen.m); booting = vm.screen.raw; }
        a & booting;
        if (a.loading && !a.bad && booting) showBootScreen();
        serial.state(a);
        rtc.state(a);
        fw.state(a);
        pci.state(a);
        keyboard.state(a);
        hv->state(a);
        for (auto &c : cpus) c->state(a);
        a.mark("end");
    }

    bool goOn()
    {
        auto net1 = net ? net->hold() : std::unique_lock<std::mutex>();
        std::vector<std::unique_lock<std::mutex>> quiet;
        for (auto &s : sound) quiet.push_back(s->hold());
        refused = true;
        if (!readState(load, saved, mem, error)) return false;
        Archive a(std::move(saved.devices));
        console->hold(true);
        state(a);
        if (a.bad || !a.ended()) { error = "The saved state does not fit this version of QuinVM or this PC"; return false; }
        refused = false;
        vm.booted_ = shape.booted;
        if (load == SnapDisk::suspendedFile(vm.cfg_.snapshots) && !snap->wake(error)) return false;    // from here on it is used up
        saved = {};
        console->hold(false);
        vm.link.resumed();
        say("goes on from where it was saved");
        return true;
    }

    // With the machine standing still and nothing under way. The disk is dealt with by the caller.
    bool keep(const std::string &file, std::string &err)
    {
        if (gpu) gpu->settle();
        if (gpu && gpu->lost() && !vm.link.canResume()) { err = vm.link.connected() ? "This Quin is too old to be saved while it runs. A snapshot of its disk is possible" : "Quin is still starting. Try again in a moment"; return false; }
        if (share) share->idle();
        auto net1 = net ? net->hold() : std::unique_lock<std::mutex>();
        std::vector<std::unique_lock<std::mutex>> quiet;
        for (auto &s : sound) quiet.push_back(s->hold());
        console->hold(true);
        Archive head, devices;
        shape.state(head);
        state(devices);
        bool ok = !devices.bad;
        if (!ok) err = "The processor's state could not be read";
        ok = ok && writeState(file, {std::move(head.b), std::move(devices.b)}, mem, 1ull << 30, err);
        console->hold(false);
        return ok;
    }

    void showBootScreen()
    {
        {
            std::lock_guard g(vm.screen.m);
            vm.screen.pixels = static_cast<uint32_t *>(bootScreen);
            vm.screen.width = static_cast<int>(shape.width);
            vm.screen.height = static_cast<int>(shape.height);
            vm.screen.raw = true;
            vm.screen.dirty = {0, 0, vm.screen.width, vm.screen.height};
        }
        vm.screen.notify();
    }

    // A sound card for the PC's own choice of devices, and one for each device by name (Settings > Sound in Quin).
    void addSound()
    {
        using S = MachineConfig::Sound;
        auto &c = vm.cfg_;
        if (!vm.sound_ && c.sound == S::Pc) vm.sound_ = SoundSystem::pc(c.name);
        if (!vm.sound_ && c.sound == S::Files) vm.sound_ = SoundSystem::files(c.soundOut, c.soundIn);
        if (!vm.sound_) { if (c.sound == S::Pc) say("no sound server found on this PC: Quin stays silent"); vm.sound_ = SoundSystem::silent(); }
        constexpr int kSlot = 0x14;
        std::string names;
        auto add = [&](const SoundDevice &out, const SoundDevice &mic) {
            int slot = kSlot + static_cast<int>(sound.size());
            sound.push_back(std::make_unique<Ac97>(mem, *vm.sound_, out.id, mic.id));
            pci.add(slot, sound.back().get());
            if (load.empty()) shape.sound.emplace_back(out.id, mic.id);
            names += std::to_string(slot) + "|" + out.name + "|" + mic.name + "\n";
        };
        if (!load.empty()) { for (auto &s : shape.sound) add({s.first, ""}, {s.second, ""}); return; }     // the names are in the saved state
        add({"", "Default (chosen on the PC)"}, {"", "Default (chosen on the PC)"});
        auto outs = vm.sound_->devices(false), mics = vm.sound_->devices(true);
        for (size_t i = 0; i < std::min<size_t>(std::max(outs.size(), mics.size()), 7); i++) add(i < outs.size() ? outs[i] : SoundDevice{}, i < mics.size() ? mics[i] : SoundDevice{});
        fw.add("opt/quin/audio", names);
    }

    // A line of ours among Quin's own in the log.
    void say(const std::string &what) { if (vm.onLog) { std::string l = "[QuinVM] " + what + "\n"; vm.onLog(l.data(), l.size()); } }

    void start()
    {
        for (size_t i = 0; i < cpus.size(); i++) threads.emplace_back([this, i] {
            nameThread("quin-cpu" + std::to_string(i));
            turn(*cpus[i], i);
        });
    }

    void turn(Vcpu &v, size_t me)
    {
        uint64_t n = 0;
        for (;;) {
            v.clearKick();
            if (attention.load()) {
                bool on;
                { std::lock_guard g(m); on = !quit && end == End::None; }
                if (on) v.settle(*this);               // so that its registers can be saved
                std::unique_lock g(m);
                parked++;
                cv.notify_all();
                cv.wait(g, [&] { return quit || !(hold || held[me]); });
                parked--;
                if (quit) return;
            }
            switch (v.run(*this)) {
            case RunResult::Again: if ((++n & 63) == 0) exits.fetch_add(64, std::memory_order_relaxed); break;
            case RunResult::Interrupted: break;
            case RunResult::Shutdown: finish(End::Reset); break;
            case RunResult::Debug: {
                auto why = v.stop();
                if (gdb && gdb->hit(static_cast<int>(me), why)) { std::lock_guard g(m); holdLocked(); }
                else if (why.kind == DebugStop::Software) v.giveBreakpoint();
                break;
            }
            case RunResult::Error: finish(End::Failed, v.describe()); break;
            }
        }
    }

    // Called on a CPU's thread: it stops there, and run() below takes the machine apart.
    void finish(End why, const std::string &what = {})
    {
        std::lock_guard g(m);
        if (end == End::None) { end = why; error = what; }
        hold = true;
        attention = true;
        cv.notify_all();
    }

    void pio(uint16_t port, int size, bool write, void *data) override
    {
        auto *b = static_cast<uint8_t *>(data);
        if (port >= 0x3F8 && port <= 0x3FF) { if (write) serial.write(port - 0x3F8, *b); else fill(data, size, serial.read(port - 0x3F8)); return; }
        if (port == 0xCF9) { if (!write) *b = 0; else if (*b & 4) finish(End::Reset); return; }
        if (port >= 0xC000 || (port >= 0xCF8 && port <= 0xCFF)) { if (pci.pio(port, size, write, data)) return; }
        switch (port) {
        case 0x60: case 0x64: if (write) keyboard.write(port, *b); else fill(data, size, keyboard.read(port)); return;
        case 0x70: if (write) rtc.select(*b); else fill(data, size, 0xFF); return;
        case 0x71: if (write) rtc.write(*b); else fill(data, size, rtc.read()); return;
        case 0x92: if (write) { if (*b & 1) finish(End::Reset); } else fill(data, size, 2); return;
        case 0x510: if (write) { uint16_t k = 0; memcpy(&k, data, static_cast<size_t>(size < 2 ? 1 : 2)); fw.select(k); } else fill(data, size, 0xFF); return;
        case 0x511: if (!write) fill(data, size, fw.read()); return;
        case kPm1aControl: {
            uint16_t v = 1;                            // SCI_EN: already in ACPI mode
            if (!write) { memset(data, 0, static_cast<size_t>(size)); memcpy(data, &v, static_cast<size_t>(size < 2 ? 1 : 2)); return; }
            memcpy(&v, data, static_cast<size_t>(size < 2 ? 1 : 2));
            if (v & 0x2000) finish(End::Off);
            return;
        }
        }
        // An IDE controller without drives reads 0; Quin's driver waits ten million reads on anything that looks busy.
        bool ide = (port >= 0x1F0 && port <= 0x1F7) || port == 0x3F6 || (port >= 0x170 && port <= 0x177) || port == 0x376;
        if (!write) memset(data, ide ? 0 : 0xFF, static_cast<size_t>(size));     // otherwise as on a bus with nothing there
    }

    static void fill(void *data, int size, uint8_t v) { memset(data, 0xFF, static_cast<size_t>(size)); *static_cast<uint8_t *>(data) = v; }

    void mmio(uint64_t addr, int size, bool write, void *data) override
    {
        if (addr >= PciBus::kMmioBase && addr < 0xFEC00000 && pci.mmio(addr, size, write, data)) return;
        if (!write) memset(data, 0xFF, static_cast<size_t>(size));
    }

    End wait()
    {
        uint64_t flushed = 0;
        std::unique_lock g(m);
        while (end == End::None && !vm.stop_) {
            cv.wait_for(g, std::chrono::seconds(5));
            uint64_t w = nvme ? nvme->stats.writtenBytes.load() : 0;
            if (w != flushed && end == End::None && !vm.stop_) {       // a crash of this program loses little
                flushed = w;
                g.unlock();
                if (snap) snap->tick(); else disk->flush();
                g.lock();
            }
        }
        return end == End::None ? End::Off : end;
    }

    void pause(bool on)
    {
        std::unique_lock g(m);
        if (end != End::None || quit) return;
        hold = on;
        attend();
        if (!on) { cv.notify_all(); return; }
        g.unlock();
        for (auto &c : cpus) c->kick();
        g.lock();
        cv.wait(g, [this] { return quit || !hold || parked == static_cast<int>(cpus.size()); });
    }
};

Machine::Machine(MachineConfig c) : cfg_(std::move(c)), back_(cfg_.snapshot) { link.setClipboard(cfg_.clipboard); }
Machine::~Machine() = default;

bool Machine::run()
{
    if (cfg_.gpu && !virgl_ && cfg_.check().empty()) virgl_ = std::make_unique<Virgl>(screen, glShare);    // gets ready while Quin is loaded
    bool first = true;
    for (;;) {
        auto s = std::make_unique<Session>(*this);
        bool back = back_ && !first;
        first = false;
        if (!s->prepare()) {
            error_ = s->error;
            bool again = back && s->refused;           // the snapshot is no good: say so, and start Quin from its disk
            s.reset();
            if (!again) return false;
            if (onRefused) onRefused(error_);
            continue;
        }
        Session *p = s.get();
        { std::lock_guard g(m_); session_ = std::move(s); }
        p->start();
        if (paused_) p->pause(true);
        End e = p->wait();
        std::string why = p->error;
        {
            std::lock_guard u(use_);                   // a snapshot under way is finished first
            std::lock_guard g(m_);
            s = std::move(session_);
            late_.clear();
        }
        s.reset();
        cfg_.fresh = false;
        if (e == End::Away) { put_ = true; return true; }
        if (e == End::Back && !stop_) continue;
        if (e == End::Failed) { error_ = why; return false; }
        if (e != End::Reset || stop_) return true;
        cfg_.forceScreen = false;                      // a size chosen in Quin's Settings meanwhile counts
        cfg_.pick = disc_.exchange(false) ? BootSource::Pick::Disc : BootSource::Pick::Normal;     // "go back" is for one start; Quin keeps its own record of it
    }
}

void Machine::stop()
{
    stop_ = true;
    std::lock_guard g(m_);
    if (session_) { std::lock_guard k(session_->m); session_->cv.notify_all(); }
}

void Machine::restart()
{
    std::lock_guard g(m_);
    if (session_) session_->finish(End::Reset);
}

void Machine::pause(bool on)
{
    paused_ = on;
    std::lock_guard g(m_);
    if (session_) session_->pause(on);
}

// While the machine is being saved nothing may reach it. What is pressed meanwhile arrives a moment later.
void Machine::input(std::function<void(Session &)> f)
{
    std::lock_guard g(m_);
    if (!session_) return;
    if (frozen_) { if (late_.size() < 4096) late_.push_back(std::move(f)); }
    else f(*session_);
}

void Machine::key(int evdev, bool down) { keys_++; input([=](Session &s) { s.keyboard.key(evdev, down); }); }
void Machine::pointer(double x, double y) { input([=](Session &s) { s.tablet->move(x, y); }); }
void Machine::button(int code, bool down) { input([=](Session &s) { s.tablet->button(code, down); }); }
void Machine::wheel(int steps) { input([=](Session &s) { s.tablet->wheel(steps); }); }
std::string Machine::booted() { std::lock_guard g(m_); return booted_; }

MachineStats Machine::stats()
{
    MachineStats s;
    s.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started_).count();
    s.keys = keys_;
    { std::lock_guard g(screen.m); s.frames = screen.frames; s.between.assign(std::begin(screen.between), std::end(screen.between)); }
    std::lock_guard g(m_);
    if (session_ && session_->net) { s.netIn = session_->net->received; s.netOut = session_->net->sent; }
    if (session_) {
        s.exits = session_->exits;
        for (auto &c : session_->cpus) s.processor += c->seconds();
        if (session_->nvme) { s.diskRead = session_->nvme->stats.readBytes; s.diskWritten = session_->nvme->stats.writtenBytes; }
    }
    return s;
}

// ── for developers ──────────────────────────────────────────────────────────

bool Machine::gdb(const std::string &socket, std::string &kernel, std::string &err)
{
    std::lock_guard u(use_);                           // the session stays while this waits for the symbols
    Session *s;
    { std::lock_guard g(m_); s = session_.get(); }
    if (!s) { err = "The machine does not run"; return false; }
    if (s->gdb && s->gdb->attached()) { err = "Another gdb works with this machine already"; return false; }
    if (auto k = s->kernel()) kernel = k->path();
    if (s->gdb) return true;
    auto d = std::make_unique<GdbServer>(*s);
    if (!d->start(socket, false, err)) return false;
    std::lock_guard g(m_);
    s->pause(true);                                    // no CPU looks at it while it is put there
    s->gdb = std::move(d);
    if (!paused_ && !frozen_) s->pause(false);
    return true;
}

int Machine::debugger()
{
    std::lock_guard g(m_);
    if (!session_ || !session_->gdb) return 0;
    return session_->gdb->waiting() ? 2 : session_->gdb->attached();
}

std::vector<std::string> Machine::where(uint64_t a)
{
    std::lock_guard u(use_);
    Session *s;
    { std::lock_guard g(m_); s = session_.get(); }
    auto k = s ? s->kernel() : nullptr;
    return k ? k->where(a) : std::vector<std::string>{};
}

// ── snapshots ───────────────────────────────────────────────────────────────

template <class F> bool Machine::still(std::string &err, F f)
{
    // Between two runs, after going back to a snapshot or a restart, there is no session for a moment.
    auto there = [this] { std::lock_guard g(m_); return session_ != nullptr; };
    for (int i = 0; i < 100 && !stop_ && !there(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::lock_guard u(use_);
    Session *s;
    { std::lock_guard g(m_); s = session_.get(); if (s) frozen_ = true; }
    bool ok = false;
    if (!s) err = "The machine does not run";
    else if (!s->snap) err = "This machine has no place for snapshots. Save it in the library first: quinvm new";
    else {
        s->pause(true);
        bool over;
        { std::lock_guard k(s->m); over = s->end != End::None || s->quit; }
        if (over) err = "The machine is just being switched off";
        else { if (s->nvme) s->nvme->drain(); ok = f(*s); }
        if (!paused_) s->pause(false);
    }
    std::lock_guard g(m_);
    frozen_ = false;
    if (session_) for (auto &x : late_) x(*session_);
    late_.clear();
    return ok;
}

bool Machine::snapshot(const std::string &name, bool keepMemory, std::string &err)
{
    Snapshot made;
    std::string file, picture;
    if (!still(err, [&](Session &s) {
        if (keepMemory && s.gdb && s.gdb->attached()) { err = kDebugged; return false; }
        if (!s.snap->begin(name, made, err)) return false;
        file = SnapDisk::stateFile(cfg_.snapshots, made.id);
        std::string why;
        screen.savePng(SnapDisk::picture(cfg_.snapshots, made.id), why, 1120);
        if (!keepMemory || s.keep(file, err)) return true;
        s.snap->remove(made.id, why);
        return false;
    })) return false;
    // Quin runs again. The file is put safely on the disk before the snapshot counts.
    bool kept = !keepMemory || keepState(file, err);
    std::lock_guard u(use_);
    SnapDisk *d;
    { std::lock_guard g(m_); d = session_ ? session_->snap : nullptr; }
    if (!d) { err = "The machine was switched off before the snapshot was complete"; return false; }       // the next start clears it away
    std::string why;
    if (kept && d->finish(made.id, keepMemory, err)) return true;
    d->remove(made.id, why);
    return false;
}

bool Machine::suspend(std::string &err)
{
    return still(err, [&](Session &s) {
        if (s.gdb && s.gdb->attached()) { err = kDebugged; return false; }
        std::string file = SnapDisk::suspendedFile(cfg_.snapshots);
        mkdir(cfg_.snapshots.c_str(), 0700);
        if (!s.keep(file, err) || !keepState(file, err) || !s.snap->suspend(err)) { dropState(file); return false; }
        s.finish(End::Away);
        return true;
    });
}

bool Machine::goBack(int id, std::string &err)
{
    bool found = false, lost = false, memory = false;
    for (auto &x : snapshots()) if (x.id == id) { found = true; lost = x.lost; memory = x.memory; }
    if (!found || lost) { err = found ? "The disk was changed outside QuinVM after this snapshot, so it does not fit any more" : "There is no such snapshot"; return false; }
    return still(err, [&](Session &s) {
        Shape x;
        if (memory && !s.fits(SnapDisk::stateFile(cfg_.snapshots, id), x, err)) return false;
        back_ = id;
        s.finish(End::Back);
        return true;
    });
}

std::vector<Snapshot> Machine::snapshots()
{
    std::lock_guard u(use_);
    SnapDisk *d;
    { std::lock_guard g(m_); d = session_ ? session_->snap : nullptr; }
    if (!d) return {};
    auto all = d->list();
    std::erase_if(all, [](auto &x) { return x.stage != Snapshot::Whole; });
    return all;
}

bool Machine::removeSnapshot(int id, std::string &err) { return still(err, [&](Session &s) { return s.snap->remove(id, err); }); }

} // namespace qv
