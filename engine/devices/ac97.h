// ac97.h -- an Intel AC97 sound card: one output and one microphone of the PC. Quin reads its position and never asks
// for interrupts, so there are none.
#pragma once
#include "../memory.h"
#include "../sound.h"
#include "pci.h"
#include <atomic>
#include <condition_variable>
#include <thread>

namespace qv {

class Ac97 final : public PciDevice {
public:
    Ac97(GuestMemory &mem, SoundSystem &sound, std::string output, std::string microphone);
    ~Ac97() override;
    uint64_t barRead(int bar, uint64_t off, int size) override;
    void barWrite(int bar, uint64_t off, int size, uint64_t v) override;
    std::unique_lock<std::mutex> hold() { return std::unique_lock(m_); }       // the sound stands still while this is kept
    void state(Archive &a) override                    // held
    {
        PciDevice::state(a);
        a & codec_ & in_ & out_ & global_;
        for (auto *e : {&in_, &out_}) a.check(e->civ < 32 && e->lvi < 32 && e->piv < 32);
        if (a.bad) in_ = out_ = {};
        cv_.notify_all();
    }

private:
    struct Engine {                                    // one direction: a ring of 32 buffers in Quin's memory
        uint32_t list = 0, at = 0;
        uint8_t civ = 0, lvi = 0, piv = 0, cr = 0;
        uint16_t sr = 1, left = 0, flags = 0;          // left: 16-bit samples still to go in this buffer
        bool runs() const { return (cr & 1) && !(sr & 1); }
    };
    void fetch(Engine &e);
    void next(Engine &e);
    size_t move(Engine &e, int16_t *frames, size_t n, bool toGuest);
    void control(Engine &e, uint8_t v);
    void codecReset();
    void play();
    void record();
    double gain(int side) const;

    GuestMemory &mem_;
    SoundSystem &sound_;
    std::string output_, microphone_;
    std::mutex m_;                                     // everything below
    std::condition_variable cv_;
    uint16_t codec_[64] = {};
    Engine in_, out_;
    uint32_t global_ = 0;
    bool quit_ = false;
    std::thread play_, record_;
};

} // namespace qv
