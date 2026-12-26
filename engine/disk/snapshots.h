// snapshots.h -- a disk that can go back in time. The disk file itself always holds the present, so everything else that
// uses it goes on working. Before a part of it is changed for the first time after a snapshot, what was there is put away
// in that snapshot's own file, and is safely on the PC's disk before the change is made: a power cut costs nothing.
#pragma once
#include "disk.h"
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <shared_mutex>

namespace qv {

struct Snapshot {
    int id = 0;
    std::string name;
    int64_t time = 0;
    bool memory = false;                               // it holds a running Quin, not only the disk
    bool lost = false;                                 // the disk was changed behind QuinVM's back: it fits nothing any more
    enum { Whole, Making, Deleting } stage = Whole;
    uint64_t kept = 0;                                 // so much of what it has put away is surely on the PC's disk
    uint64_t bytes = 0;                                // of the PC's disk
};

class SnapDisk final : public Disk {
public:
    // folder: where the snapshots of this disk are kept; it need not be there. Finishes what a crash cut off.
    static std::unique_ptr<SnapDisk> open(const std::string &path, const std::string &folder, std::string &err);
    ~SnapDisk() override;

    uint64_t size() const override { return base_->size(); }
    int read(uint64_t off, const IoVec &v, bool nowait) override { return base_->read(off, v, nowait); }
    int write(uint64_t off, const IoVec &v) override;
    int flush() override { return base_->flush(); }
    void tick();                                       // every few seconds while the guest writes

    std::vector<Snapshot> list();
    bool begin(const std::string &name, Snapshot &made, std::string &err);     // nothing may be under way
    bool finish(int id, bool memory, std::string &err);                        // its files are complete
    // The disk as it was then. Later snapshots stay as they are. Nothing may be under way.
    bool revert(int id, std::string &err);
    bool remove(int id, std::string &err);

    // A machine that was put away while running: its memory is in suspendedFile() and belongs to exactly this disk.
    bool suspended() const { return suspended_; }
    bool suspend(std::string &err);                    // the last thing done to the disk
    bool wake(std::string &err);                       // forgets it, before the guest runs

    std::function<void(const std::string &)> say;      // a line for the log

    // Without opening the disk, which may be in use.
    static std::vector<Snapshot> read(const std::string &folder);
    static bool isSuspended(const std::string &folder);
    static void dropSuspended(const std::string &folder);       // as if its plug had been pulled
    static uint64_t bytes(const std::string &folder);  // all of it
    // The disk and this folder were copied from elsewhere: the snapshots belong to the copy now, if they fitted the original.
    static bool moved(const std::string &from, const std::string &to, const std::string &folder, std::string &err);
    static void removeAll(const std::string &folder);
    static std::string stateFile(const std::string &folder, int id) { return folder + "/" + std::to_string(id) + ".state"; }
    static std::string picture(const std::string &folder, int id) { return folder + "/" + std::to_string(id) + ".png"; }
    static std::string suspendedFile(const std::string &folder) { return folder + "/suspended.state"; }

private:
    static constexpr uint64_t kCluster = 65536;
    struct Index;
    struct Log;
    SnapDisk() = default;
    bool save(std::string &err, bool closed = false);  // m_ held, or ops_ alone
    bool activate(std::string &err);                   // the newest snapshot's file is the one written to
    bool keep(const std::vector<uint64_t> &clusters);
    void giveUp(const std::string &why);
    int find(int id) const;
    std::vector<std::unique_ptr<Log>> logs(int from, std::string &err);

    std::unique_ptr<Disk> base_;
    std::string path_, folder_;
    std::vector<Snapshot> all_;                        // oldest first
    int reverting_ = 0;
    bool suspended_ = false, sealed_ = false;

    std::shared_mutex ops_;                            // shared by the guest's writes; alone: whatever changes the list
    std::unique_ptr<Log> log_;
    std::vector<std::atomic<uint8_t>> done_;           // per cluster: 0 still only on the disk, 2 being put away, 1 put away
    std::mutex m_, sync_;
    std::condition_variable cv_;
    std::atomic<uint64_t> appended_{0};
    uint64_t synced_ = 0;
    std::atomic<bool> full_{false};
};

} // namespace qv
