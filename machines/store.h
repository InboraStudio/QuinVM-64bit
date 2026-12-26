// store.h -- the saved machines. Each is a folder with a small text file, and with its own disk unless it uses one from elsewhere.
#pragma once
#include "../engine/machine.h"
#include <atomic>

namespace qv {

struct SavedMachine {
    enum class Engine { Auto, Own, Qemu };             // Auto: QuinVM, and QEMU where the PC has no KVM
    enum class Size { Window, Quin, Pc, Fixed };       // what Quin's screen is as big as: the window, its own setting, the PC's screen, a size

    std::string id, name;                              // id is the folder's name and never changes
    MachineConfig config;                              // disk is a full path here
    bool ownDisk = false;                              // the disk lives in the machine's folder and goes with it
    std::string storage;                               // the folder of its disk and snapshots, when that is not the machine's own; for create(), the one to make it in
    bool isTemplate = false;                           // cannot run; new machines start from its disk
    bool fullScreen = false;
    Engine engine = Engine::Auto;
    Size size = Size::Window;
    std::string build;                                 // the command that builds this Quin; empty: make, see develop.h
    std::vector<std::string> unknown;                  // lines a newer QuinVM wrote, kept as they are

    std::string text() const;
    // One "key", "value" pair, as in the file. False: err says what is wrong with it.
    bool set(const std::string &key, const std::string &value, std::string &err);
    // The same, but the lists (share, forward) can also be added to and taken from: '+' or '-'.
    bool change(const std::string &key, char how, const std::string &value, std::string &err);
};

// Told how far a copy is, 0 to 1. Returning false stops it, and what was copied is removed.
using Progress = std::function<bool(double)>;

class Store {
public:
    explicit Store(std::string root = defaultRoot()) : root_(std::move(root)) {}
    static std::string defaultRoot();

    std::vector<SavedMachine> list() const;            // by name
    bool find(const std::string &nameOrId, SavedMachine &m, std::string &err) const;
    std::string folder(const std::string &id) const { return root_ + "/" + id; }
    std::string logFile(const std::string &id) const { return folder(id) + "/log.txt"; }
    std::string preview(const std::string &id) const { return folder(id) + "/preview.png"; }
    std::string home(const SavedMachine &m) const { return m.storage.empty() ? folder(m.id) : m.storage; }    // where its own disk is
    std::string snapshots(const std::string &id) const;
    std::string problemFile(const std::string &id) const { return folder(id) + "/problem.txt"; }

    // Where the new machine's disk comes from: used where it is, a copy, a template whose disk stays shared, or none at all.
    // With m.storage it is always its own disk, so Path is a copy too.
    enum class DiskFrom { Path, Copy, Template, Fresh };    // Fresh: made from m.config.iso; source is its size in GB
    bool create(SavedMachine &m, DiskFrom from, const std::string &source, std::string &err, const Progress &p = {});
    bool save(const SavedMachine &m, std::string &err) const;
    bool clone(const SavedMachine &from, const std::string &name, SavedMachine &made, std::string &err, const Progress &p = {});
    // The machine keeps running as before; its disk so far becomes the template's.
    bool makeTemplate(const SavedMachine &from, const std::string &name, SavedMachine &made, std::string &err, const Progress &p = {});
    bool mayRemove(const SavedMachine &m, std::string &err) const;
    bool remove(const SavedMachine &m, std::string &err) const;        // for good, with its own disk

    void tidy() const;                                 // removes what a copy left behind that was cut off, never a finished disk
    std::string freeName(const std::string &wish) const;
    uint16_t freePort(uint16_t from) const;            // a port of the PC that no saved machine asks for
    std::vector<std::string> dependants(const SavedMachine &tmpl) const;

private:
    bool load(const std::string &id, SavedMachine &m) const;
    bool checkName(const std::string &name, const std::string &exceptId, std::string &err) const;
    bool makeFolder(SavedMachine &m, std::string &err) const;
    std::string root_;
};

bool isRunning(const std::string &id);
uint64_t diskUse(const std::string &path);             // what the file really takes, holes left out
uint64_t freeSpace(const std::string &path);
bool copyDisk(const std::string &from, const std::string &to, std::string &err, const Progress &p = {});

// The Quin on this PC: its disc and disk in the build folder next to QuinVM, or next to where it was started.
struct FoundQuin { std::string iso, disk, version; };
// Where Quin's disk, the machines and their snapshots are: the folder the user chose for them, or dataFolder().
std::string placeFolder();
// Quin and the machines that are there already move along. They have to be switched off.
bool setPlace(const std::string &folder, std::string &err);
FoundQuin findQuin();
std::string quinVersion(const std::string &iso);       // from the VERSION file beside its build folder; empty if there is none

} // namespace qv
