// qemu.h -- runs a machine with QEMU instead of QuinVM's own engine: for PCs without KVM, and when the own engine fails.
#pragma once
#include "../engine/machine.h"

namespace qv {

struct QemuRun {
    MachineConfig config;
    std::string title, serial;                         // the file Quin's log goes to
    bool fullScreen = false, headless = false;
};

bool qemuInstalled();
// The command line, for a QMP socket at `qmp`. Empty: err says what QEMU cannot do.
std::vector<std::string> qemuArgs(const QemuRun &r, const std::string &qmp, std::string &err);
// Runs until Quin is switched off. `quit` is asked now and then: 1 to have Quin switch off, 2 to end it at once.
bool runQemu(const QemuRun &r, const std::function<int()> &quit, std::string &err);

} // namespace qv
