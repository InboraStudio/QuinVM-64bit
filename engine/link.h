// link.h -- QuinVM's line to the part of Quin that listens for it (drivers/virtio_console.c in Quin): the window's size, the
// clipboard, files, and a clean way to switch off. A plain stream of bytes, carried by a virtio console; with QEMU, by its
// console's socket. An older Quin never says hello, and then nothing is sent.
#pragma once
#include "state.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace qv {

class Link {
public:
    // Every message: "QLNK", its type, the length of what follows (at most kMaxFrame).
    enum Type : uint32_t {
        // to Quin
        Welcome = 1, Screen, Shutdown, ClipOut, ClipOutData, PutBegin, PutEntry, PutData, PutEnd, Get, Resumed,
        // from Quin
        Hello = 64, ShutdownReply, ClipIn, ClipInData, PutDone, GetEntry, GetData, GetDone, ScreenReply
    };
    enum Clip : uint32_t { Text = 1, Png = 2 };
    static constexpr uint32_t kMagic = 0x4B4E4C51, kVersion = 1, kMaxFrame = 65536, kMaxClip = 16 << 20;

    Link();
    ~Link();

    // ── for the console that carries it ──
    void attach(std::function<void()> wake);           // called when take() has something; an empty one detaches
    void reset();                                      // Quin starts anew
    void feed(const void *data, size_t n);             // bytes from Quin; one thread at a time
    size_t take(void *to, size_t max);                 // bytes for Quin
    // The conversation goes on after a saved machine comes back: half a message and all. Files being copied end there.
    void state(Archive &a);
    void resumed();                                    // tells Quin that time has passed and the graphics card forgot everything

    // ── for the window and the command line, from any thread ──
    bool connected() const { return connected_; }
    bool canResume() const { return connected_ && (abilities_ & 1); }  // this Quin can draw everything anew
    void setScreen(uint32_t w, uint32_t h);            // the size Quin should have; remembered for when it starts
    void setClipboard(bool on) { clipboard_ = on; }    // share it at all; before the machine starts
    bool clipboard() const { return clipboard_; }
    void sendClip(uint32_t kind, const std::string &data);
    std::function<void(uint32_t kind, std::string data)> onClip;       // on one of the machine's threads; set before it starts

    std::string lastText();                            // copied in Quin last, on one line

    bool shutdown(bool restart);                       // asks Quin; false: it does not listen
    // What came of it. Empty: nothing said yet. "going", "asking NAME" (an app has unsaved work), "kept" (the user did not want to).
    std::string answer();

    // Copying. A job's number, or 0 with `err` set.
    int put(std::vector<std::string> paths, int x, int y, const std::string &folder, std::string &err);  // folder empty: where x, y is on Quin's screen
    int get(const std::string &path, const std::string &to, std::string &err);
    struct Progress { bool done = false; std::string error, note; uint64_t bytes = 0, total = 0; };
    bool progress(int job, Progress &p);
    void cancel(int job);
    std::function<void(int job)> onJob;                // a put or get has ended

private:
    struct Job { int id; bool get; std::vector<std::string> paths; std::string to; int x, y; bool cancelled = false, answered = false; Progress p; };
    void forget();
    void message(uint32_t type, const char *d, size_t n);
    void queue(uint32_t type, const std::string &body, bool wait = false);
    void ring();
    void work();
    void sendFiles(Job &j);
    bool sendOne(Job &j, const std::string &path, const std::string &name, int depth);
    void finish(Job &j, const std::string &error);
    void gotEntry(const char *d, size_t n);
    void closeGot();

    std::mutex m_;                                     // everything below but the callbacks
    std::condition_variable cv_;                       // room in out_, an answer, or something to do
    std::string out_;
    size_t outAt_ = 0;
    std::atomic<bool> connected_{false}, fresh_{false};
    std::atomic<uint32_t> abilities_{0};
    bool clipboard_ = true, quit_ = false;
    uint32_t w_ = 0, h_ = 0;
    std::string answer_, lastText_;
    std::map<int, Job> jobs_;
    std::deque<int> todo_;
    int nextJob_ = 1, current_ = 0;
    uint64_t skipped_ = 0;
    std::thread worker_;

    std::mutex wakeM_;                                 // so that a console can go away safely
    std::function<void()> wake_;

    // Only on the thread that feeds.
    std::string in_, clip_;
    uint32_t clipKind_ = 0;
    size_t clipSize_ = 0;
    int got_ = -1;                                     // the file being received
    std::string gotRoot_, gotPath_;
    uint32_t gotMode_ = 0;
    uint64_t gotTime_ = 0, gotLeft_ = 0;               // gotLeft_: bytes still to come
    int gotJob_ = 0;
};

// Is it a relative path that stays below where it starts?
bool safeRelative(const std::string &path);

} // namespace qv
