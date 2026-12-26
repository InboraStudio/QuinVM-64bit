// net.h -- the network card: an older style virtio-net device in front of libslirp, which gives Quin a small network of
// its own behind this PC, without any rights or settings on the PC.
#pragma once
#include "virtio.h"
#include <deque>
#include <functional>
#include <string>
#include <thread>

struct Slirp;

namespace qv {

struct PortForward { uint16_t host = 0, guest = 0; };

class Net final : public PciDevice {
public:
    Net(GuestMemory &mem, std::vector<PortForward> forwards, std::function<void(const std::string &)> say);
    ~Net() override;
    bool start(std::string &err);
    uint64_t barRead(int bar, uint64_t off, int size) override;
    void barWrite(int bar, uint64_t off, int size, uint64_t v) override;
    std::unique_lock<std::mutex> hold() { return std::unique_lock(m_); }       // nothing moves while this is kept
    void state(Archive &a) override;                   // held. Connections end; Quin's programs see them closed by the other side
    std::atomic<uint64_t> received{0}, sent{0};

private:
    struct Callbacks;
    static constexpr uint16_t kSize = 256;
    void loop();
    void wake();
    void transmit();
    void deliver();
    void receive(const uint8_t *f, size_t len);
    bool give(const uint8_t *f, size_t len);           // with m_ held; false: Quin has no room
    void reset();

    GuestMemory &mem_;
    std::vector<PortForward> forwards_;
    std::function<void(const std::string &)> say_;
    std::mutex m_;                                     // the registers and queues; the network's thread does all the work
    VirtQueue q_[2];                                   // to Quin, from Quin
    uint32_t pfn_[2] = {0, 0}, features_ = 0;
    uint16_t sel_ = 0;
    uint8_t status_ = 0;

    Slirp *slirp_ = nullptr;                           // this and the next one belong to the thread
    std::deque<std::vector<uint8_t>> pending_;
    int event_ = -1;
    std::atomic<bool> quit_{false};
    std::thread thread_;
};

} // namespace qv
