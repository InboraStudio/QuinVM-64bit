// sound.h -- the PC's speakers and microphones, behind one small interface: 48 kHz or any other rate, 16 bit, stereo.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace qv {

// Both calls take as long as the sound does. False: the device is gone.
class SoundStream {
public:
    virtual ~SoundStream() = default;
    virtual bool write(const int16_t *frames, size_t n) = 0;
    virtual bool read(int16_t *frames, size_t n) = 0;
};

struct SoundDevice { std::string id, name; };          // what the PC calls it, and what people do

class SoundSystem {
public:
    virtual ~SoundSystem() = default;
    // The devices somebody plugged in, best first; the PC's own choice is not in the list and has an empty id.
    virtual std::vector<SoundDevice> devices(bool microphones) { (void)microphones; return {}; }
    virtual std::unique_ptr<SoundStream> open(const std::string &id, bool microphone, uint32_t rate) = 0;

    static std::unique_ptr<SoundSystem> pc(const std::string &appName);        // nullptr without a sound server
    static std::unique_ptr<SoundSystem> silent();                              // plays to nobody, hears nothing
    // Plays into a sound file and hears another one, over and over. For tests, which must not use the real microphone.
    static std::unique_ptr<SoundSystem> files(const std::string &out, const std::string &in);
};

// For those who look for devices: a name as Quin can store it, and the list in order, each name once.
std::string deviceName(const std::string &s);
std::vector<SoundDevice> bestFirst(std::vector<SoundDevice> v);

} // namespace qv
