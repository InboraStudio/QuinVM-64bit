// develop.h -- for whoever works on Quin itself: building it anew and restarting, gdb, the log's lines, and figures over time.
#pragma once
#include "store.h"

namespace qv {

// How this machine's Quin is built: its own `build` setting, or make in the folder its disc or kernel lies in.
struct BuildPlan { std::string folder, command; };
bool buildPlan(const SavedMachine &m, BuildPlan &p, std::string &err);
// Builds, and when that went well restarts the machine with the new Quin, or starts it. What the build says goes to
// buildLog() and, unless quiet, to the terminal. Returns when Quin restarts. Ctrl+C stops the build.
bool rebuild(const Store &s, const SavedMachine &m, bool quiet, std::string &err);
bool building(const Store &s, const SavedMachine &m);  // by any QuinVM on this PC
std::string buildLog(const Store &s, const SavedMachine &m);

// Opens the way for gdb into a running machine, and says how to call it.
bool gdbArguments(const SavedMachine &m, std::vector<std::string> &args, std::string &err);

enum class LogKind { Plain, Ours, Problem };           // Problem: crashes, where they were, and what failed
LogKind logKind(const std::string &line);

// What a machine did between two looks at it, per second.
struct Figures { double up = 0, processor = 0, exits = 0, read = 0, written = 0, received = 0, sent = 0, frames = 0; std::vector<double> between; };
struct Rates { double seconds = 0, processor = 0, exits = 0, read = 0, written = 0, received = 0, sent = 0, frames = 0, usual = 0, longest = 0; };       // the last two: ms a picture stood
bool askFigures(const std::string &id, Figures &f, std::string &err);
Rates between(const Figures &a, const Figures &b);     // all 0 when the machine was restarted in between
std::string perSecond(double bytes);

int logCommand(const Store &s, const SavedMachine &m, const std::vector<std::string> &args);
int statsCommand(const SavedMachine &m, const std::vector<std::string> &args);
int rebuildCommand(const Store &s, const SavedMachine &m, const std::vector<std::string> &args);
int gdbCommand(const SavedMachine &m, std::vector<std::string> args);

} // namespace qv
