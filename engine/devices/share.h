// share.h -- folders of this PC inside Quin, at /media: its USB drives as they come and go, and any folder chosen for it.
// The guest speaks 9P2000.L. It can only name one step below something it already holds, and links are never followed
// here, so nothing outside the shared folders can be reached.
#pragma once
#include "virtio.h"
#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unordered_map>

namespace qv {

struct SharedFolder { std::string name, path; bool readOnly = false; };

class Share final : public VirtioDevice {
public:
    // drives: also show the USB drives that are in the PC.
    Share(GuestMemory &mem, std::vector<SharedFolder> folders, bool drives, std::function<void(const std::string &)> say = {});
    ~Share() override;
    void idle();                                       // waits until everything Quin asked for has been answered
    void state(Archive &a) override;                   // idle. What Quin has open is found again by its name

private:
    struct File;
    struct Message;
    struct Job { Chain c; uint64_t generation; };
    struct Entry { std::string name, path; bool readOnly; };
    using FilePtr = std::shared_ptr<File>;

    void tell(const File &f, const char *what);        // a file of this PC that would not open, for the log
    uint64_t features() const override { return 1; }
    uint8_t configRead(uint32_t off) override;
    void notify(int queue) override;
    void onReset() override;
    void work();
    uint32_t answer(Chain &c);
    int handle(uint8_t type, Message &in, Message &out, Chain &c, size_t &moved);
    std::vector<Entry> top() const;
    FilePtr find(uint32_t fid);
    int step(const File &from, const std::string &name, FilePtr &to);
    void qid(Message &out, const struct stat &st);

    std::vector<SharedFolder> folders_;
    bool drives_;
    std::function<void(const std::string &)> say_;
    std::atomic<int> told_{0};
    std::mutex q_;                                     // the ring and the jobs
    std::condition_variable cv_, idle_;
    std::deque<Job> jobs_;
    uint64_t generation_ = 0;
    int busy_ = 0;
    bool quit_ = false;
    std::mutex f_;                                     // the two tables below
    std::unordered_map<uint32_t, FilePtr> fids_;
    std::unordered_map<uint64_t, uint64_t> disks_;     // device number -> a small one, so files on two drives never look the same
    std::vector<std::thread> threads_;
};

} // namespace qv
