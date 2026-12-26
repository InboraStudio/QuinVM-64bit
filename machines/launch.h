// launch.h -- the command line, and starting saved machines. Used by the window program and by the headless one.
#pragma once
#include "store.h"

namespace qv {

// What one process is to run.
struct Options {
    MachineConfig machine;
    bool logToo = false;                               // what goes to `log` goes to the terminal too
    std::string develop;                               // show the developer window of this machine
    std::string title, log, preview, problem;          // problem: say what went wrong in this file, not in a window
    bool fullScreen = false, screenGiven = false, pcSize = false, matchWindow = false, headless = false;
    SavedMachine::Engine engine = SavedMachine::Engine::Own;
};

// -1: go on and run the machine in `o`. -2: nothing was asked, show the library. -3: show the window for developers. Anything else is the exit code.
int parseOptions(int argc, char **argv, Options &o);

std::string windowProgram();                           // the QuinVM that has windows: this one, or on Windows the one beside it
MachineConfig startConfig();                           // good values for this PC and the Quin on it
void prepare(const Store &s, const SavedMachine &m, Options &o);

// Starts a saved machine as a process of its own and waits until it runs. `extra` goes to `quinvm run`.
bool startMachine(const Store &s, const SavedMachine &m, const std::vector<std::string> &extra, std::string &err);
// Asks Quin to switch off and waits until it has. Force, or a Quin that cannot be asked: like pulling the plug.
// False: it still runs, and `why` says so in words.
bool stopMachine(const std::string &id, bool force, std::string &why, bool restart = false);
// Snapshots, of a machine that runs or is off. They wait until it is done.
bool takeSnapshot(const Store &s, const SavedMachine &m, const std::string &name, bool diskOnly, std::string &err);
bool goBack(const Store &s, const SavedMachine &m, int id, std::string &err);            // it runs afterwards
bool forgetSnapshot(const Store &s, const SavedMachine &m, int id, std::string &err);
bool putAway(const Store &s, const SavedMachine &m, std::string &err);                   // off, and goes on from here at the next start
std::string memoryWarning(const SavedMachine &m);      // empty when there is enough
int checkPc(const std::string &disc);                   // `quinvm check`: tries everything on this PC and writes a report
std::string engineProblem();                           // why the own engine cannot run here, in words; empty when it can

// Runs the machine without a window, or with QEMU's. The window program has its own way for QuinVM's engine.
int runPlain(Options &o);
int fail(const Options &o, const std::string &why);    // for runs without a window
FILE *openLog(const Options &o);
void writeLog(FILE *f, bool too, const char *s, size_t n);     // too: to the terminal as well
void blockSignals();                                   // before any other thread starts
void unblockSignals();                                 // they end the program again
// Ctrl+C and kill arrive on a thread of their own. The first one asks Quin; the second, or 20 seconds, pulls the plug.
void onStopSignal(std::function<bool()> ask, std::function<void()> stop);
void keepPreview(Machine &vm, const std::string &path, std::atomic<bool> &end);

} // namespace qv
