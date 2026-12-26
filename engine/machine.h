// machine.h -- one virtual machine: made from a config, run until Quin switches it off.
#pragma once
#include "boot/loader.h"
#include "devices/ac97.h"
#include "devices/chipset.h"
#include "devices/net.h"
#include "devices/share.h"
#include "devices/tablet.h"
#include "gl/virgl.h"
#include "link.h"
#include "disk/snapshots.h"
#include "screen.h"
#include <condition_variable>

namespace qv {

struct MachineConfig {
    std::string name = "Quin OS";
    uint32_t memoryMb = 8192;
    int cpus = 4;
    uint32_t width = 1920, height = 1080;
    bool forceScreen = false;                          // also write that size into Quin's settings, once, at the start
    std::string iso, disk;                             // the Quin disc and the OS disk
    std::string kernel, initrd;                        // for development, instead of the disc
    bool gpu = true;                                   // use the PC's graphics card, when it can be used
    bool network = true;
    std::vector<PortForward> forwards{{8081, 80}};     // ports of this PC that lead to Quin
    bool clipboard = true;                             // one clipboard for this PC and Quin
    std::vector<SharedFolder> folders;                 // folders of this PC, at /media in Quin
    bool drives = true;                                // and its USB drives
    enum class Sound { Off, Silent, Pc, Files } sound = Sound::Pc;     // Silent: Quin has a sound card, the PC stays quiet
    std::string soundOut, soundIn;                     // for Files
    BootSource::Pick pick = BootSource::Pick::Normal;
    std::string snapshots;                             // the folder for snapshots and for a machine that was put away; empty: none
    int snapshot = 0;                                  // go back to this one first
    std::string gdb;                                   // stand still at the first instruction until gdb comes to this socket
    bool fresh = false;                                // start anew, although the machine was put away while running

    std::string check() const;                         // what is wrong with it, in words; empty when fine
    static constexpr int kMaxCpus = 16;                // SMP_MAX_CPUS in Quin's kernel
};

struct MachineStats { uint64_t exits = 0, diskRead = 0, diskWritten = 0, frames = 0, keys = 0, netIn = 0, netOut = 0; double seconds = 0, processor = 0;
                      std::vector<uint32_t> between; };        // processor: seconds of the PC's, all CPUs together; between: see Screen

class Machine {
public:
    explicit Machine(MachineConfig c);
    ~Machine();

    Screen screen;
    Link link;                                         // to the part of Quin that works with QuinVM
    GlShare glShare;                                   // the window's OpenGL; set before run()
    std::function<void(const char *, size_t)> onLog;   // Quin's kernel log, a line at a time

    // Runs on the caller's thread until power off or stop(); restarts inside Quin stay in here. False: see error().
    bool run();
    const std::string &error() const { return error_; }

    // From any thread, at any time.
    void stop();                                       // like pulling the plug, but what Quin wrote is kept
    void restart();
    // A running machine kept in a file. Quin stands still for a moment and notices nothing. keepMemory false: only its disk.
    bool snapshot(const std::string &name, bool keepMemory, std::string &err);
    bool goBack(int id, std::string &err);             // to a snapshot; what is now is gone. Returns when that is under way
    bool suspend(std::string &err);                    // puts the machine away and ends run(); the next one goes on from there
    bool suspended() const { return put_; }            // that is how it ended
    std::vector<Snapshot> snapshots();
    bool removeSnapshot(int id, std::string &err);
    std::function<void(const std::string &)> onRefused;        // a snapshot could not be gone back to, and why; the machine starts anew
    // For gdb: opens the socket, if it is not open. kernel: the file it can read the kernel's symbols from, if they were found.
    bool gdb(const std::string &socket, std::string &kernel, std::string &err);
    int debugger();                                    // 0: none, 1: gdb works with it, 2: the machine waits for gdb
    std::vector<std::string> where(uint64_t address);  // the kernel's function and source line there
    void useDiscNext() { disc_ = true; }               // the next restart takes the kernel of the disc, not an installed update
    void pause(bool on);
    bool paused() const { return paused_; }
    void key(int evdev, bool down);
    void pointer(double x, double y);
    void button(int code, bool down);
    void wheel(int steps);
    MachineStats stats();
    std::string booted();                              // what was started, for the log and the settings page

private:
    struct Session;
    enum class End { None, Off, Reset, Failed, Back, Away };
    void input(std::function<void(Session &)> f);
    template <class F> bool still(std::string &err, F f);      // f: with the machine standing still
    MachineConfig cfg_;
    std::string error_, booted_;
    std::unique_ptr<SoundSystem> sound_;               // kept over restarts
    std::unique_ptr<Virgl> virgl_;
    std::mutex m_;                                     // guards session_ against the calls from outside
    std::unique_ptr<Session> session_;
    std::mutex use_;                                   // whoever works with session_ for longer; it is not taken apart meanwhile
    bool frozen_ = false;                              // what comes from the keyboard and the mouse waits in late_
    std::vector<std::function<void(Session &)>> late_;
    int back_ = 0;                                     // the snapshot to go to next
    std::atomic<bool> put_{false};
    std::atomic<bool> stop_{false}, paused_{false}, disc_{false};
    std::atomic<uint64_t> keys_{0};
    std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
};

} // namespace qv
