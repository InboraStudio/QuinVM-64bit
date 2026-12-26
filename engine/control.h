// control.h -- a socket through which the command line and the tests drive a running machine. One line in, one line out.
#pragma once
#include "machine.h"

namespace qv {

// What the commands act on: a machine of QuinVM's own engine, or one QEMU runs.
struct Remote {
    virtual ~Remote() = default;
    virtual std::string status() = 0;                  // what follows "ok "
    virtual bool size(int &w, int &h) = 0;
    virtual bool picture(const std::string &path, uint32_t atMost, std::string &err) = 0;
    virtual void key(int evdev, bool down) = 0;
    virtual void pointer(double x, double y) = 0;
    virtual void button(int code, bool down) = 0;
    virtual void wheel(int steps) = 0;
    virtual void pause(bool on) = 0;
    virtual void restart() = 0;
    virtual void stop() = 0;
    virtual Link *link() { return nullptr; }           // to the part of Quin that works with QuinVM
    virtual Machine *machine() { return nullptr; }     // where snapshots are possible
};

class ControlServer {
public:
    ControlServer(Machine &vm, std::string path);
    ControlServer(std::unique_ptr<Remote> r, std::string path) : vm_(std::move(r)), path_(std::move(path)) {}
    ~ControlServer();
    bool start(std::string &err);
    static std::string pathFor(const std::string &name);
    // waitMs: give up when no answer comes for that long; 0 waits.
    static bool ask(const std::string &path, const std::string &line, std::string &reply, int waitMs = 0);

private:
    void serve();
    std::string handle(const std::string &line);
    std::unique_ptr<Remote> vm_;
    std::string path_;
    int fd_ = -1, wake_[2] = {-1, -1};
    std::thread thread_;
    // Snapshots take a while, and the machine should answer meanwhile: started here, asked about with "work".
    std::string task(std::function<bool(std::string &)> f);
    std::thread work_;
    std::mutex m_;
    bool working_ = false;
    std::string result_;
};

} // namespace qv
