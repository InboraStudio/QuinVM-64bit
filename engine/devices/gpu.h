// gpu.h -- the virtio graphics card. Pictures Quin draws with the processor are kept here; its 3D commands go to Virgl.
#pragma once
#include "../gl/virgl.h"
#include "../screen.h"
#include "virtio.h"
#include <unordered_map>

namespace qv {

class Gpu final : public VirtioDevice {
public:
    Gpu(GuestMemory &mem, Screen &screen, uint32_t width, uint32_t height, Virgl *virgl, std::function<void(const std::string &)> log);
    ~Gpu() override;
    void settle();                                     // waits until the card has done everything Quin asked for
    bool lost();                                       // settled: does Quin have things on the card, which cannot be saved?
    // Settled. What the card itself drew is saved only as the last picture, to look at until Quin has drawn it again.
    void state(Archive &a) override;

private:
    struct Resource {
        uint32_t format = 0, w = 0, h = 0;
        std::vector<uint32_t> pixels;
        IoVec backing;
        size_t backingLen = 0;
    };
    struct Resource3d { IoVec backing; bool attached = false; };
    uint64_t features() const override { return three() ? 1 : 0; }
    uint8_t configRead(uint32_t off) override;
    void notify(int queue) override;
    void onReset() override;
    void control(Chain &c, uint32_t &written);
    void cursor(const Chain &c);
    uint32_t transfer(const IoVec &cmd);
    void release();
    bool three() const;                                // is there a graphics card to use? Waits until that is known
    bool work();                                       // on the graphics thread, like all that follows
    void drawn(uint32_t fence);
    void control3d(uint32_t type, uint32_t ctx, const Chain &c, uint32_t &reply);
    bool capset(uint32_t type, Chain &c, void *reply, uint32_t &written);
    bool show(uint32_t id);
    bool backing(const Chain &c, uint32_t n, IoVec &v, size_t &len);
    void end3d();

    std::mutex m_;                                     // one command at a time, like a real card's ring
    Screen &screen_;
    uint32_t width_, height_, scanout_ = 0;
    size_t bytes_ = 0;
    std::unordered_map<uint32_t, Resource> res_;

    Virgl *virgl_;
    std::function<void(const std::string &)> log_;
    mutable std::atomic<int> three_{-1};
    std::atomic<bool> rung_{false};
    struct Waiting { uint32_t fence; uint16_t head; uint32_t written; };
    std::vector<Waiting> waiting_;                     // answered when the card has finished them
    uint32_t fence_ = 0, scanout3d_ = 0;
    std::unordered_map<uint32_t, Resource3d> res3d_;
    std::unordered_map<uint32_t, bool> contexts_;
    std::vector<uint32_t> stream_, last_;              // last_: the picture from before
};

} // namespace qv
