// gdb.h -- lets gdb work with the running machine: "target remote" on a socket only this user can open. Every CPU is a thread.
#pragma once
#include "../hv/hv.h"
#include "../memory.h"
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace qv {

// What gdb needs of the machine. All of it is called on the server's own thread.
struct DebugTarget {
    virtual ~DebugTarget() = default;
    virtual int cpuCount() = 0;
    virtual Vcpu &cpu(int i) = 0;
    virtual GuestMemory &memory() = 0;
    virtual void holdAll() = 0;                        // returns when every CPU stands still
    virtual void letGo(const std::vector<bool> &which) = 0;
};

class GdbServer {
public:
    explicit GdbServer(DebugTarget &t) : t_(t) {}
    ~GdbServer();
    // waits: the machine stands still until gdb lets it run.
    bool start(const std::string &path, bool waits, std::string &err);
    void end();                                        // the machine is over
    const std::string &path() const { return path_; }
    bool attached() const { return attached_; }
    bool waiting() const { return waits_; }

    // On a CPU's thread, when it came to a breakpoint. False: it is not one of gdb's, and Quin has to see it.
    bool hit(int cpu, const DebugStop &s);
private:
    struct Point { uint64_t gpa; uint8_t was; };
    void serve();
    void talk();
    bool packet(const std::string &p);                 // false: the talk is over
    void send(const std::string &body);
    bool raw(const std::string &s);
    void go(const std::string &actions);
    void stopped(const std::string &why, int cpu);
    void leave();
    std::string readMemory(uint64_t a, uint64_t n);
    bool writeMemory(uint64_t a, const std::string &bytes);
    std::string point(const std::string &p);
    std::string registers(int only);
    bool setRegisters(const std::string &hex, int only);

    DebugTarget &t_;
    std::string path_;
    int fd_ = -1, c_ = -1, wake_[2] = {-1, -1};
    std::thread thread_;
    std::atomic<bool> attached_{false}, waits_{false}, over_{false};
    bool ack_ = true, running_ = false;
    int g_ = 0, now_ = 0;                              // the CPU that registers and memory are asked of; the one that stopped
    std::string last_;                                 // why it stopped

    std::mutex m_;                                     // for what hit() looks at
    std::map<uint64_t, Point> points_;                 // software breakpoints, by the address gdb named
    std::vector<HardwarePoint> hard_;
    int hitCpu_ = -1;
    DebugStop hit_{};
};

} // namespace qv
