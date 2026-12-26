// console.h -- a virtio console with one port, which carries the link to Quin (link.h).
#pragma once
#include "../link.h"
#include "virtio.h"

namespace qv {

class Console final : public VirtioDevice {
public:
    Console(GuestMemory &mem, Link &link);
    ~Console() override;
    void hold(bool on);                                // nothing more goes into Quin's memory; what comes meanwhile waits
    void state(Archive &a) override;                   // held

private:
    uint64_t features() const override { return 0; }   // no named ports: a plain stream
    void notify(int queue) override;
    void onReset() override;
    void flush();
    Link &link_;
    std::mutex q_, feed_;
    bool held_ = false;
    std::string late_;                                 // taken from the link, no room in the ring yet
};

} // namespace qv
