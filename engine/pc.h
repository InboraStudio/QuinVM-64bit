// pc.h -- what the PC's system is asked for and Linux and Windows do in ways of their own: linux/pc.cpp, windows/pc.cpp.
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace qv {

void *newPages(size_t bytes);                          // empty memory that takes no room until it is used; nullptr: there is none
void freePages(void *p, size_t bytes);
uint64_t pcMemory(bool available);                     // in bytes; 0: not known
void nameThread(const std::string &name);

std::string fullPath(const std::string &path);         // of something that is there, without links; empty otherwise, with errno
uint64_t fileNumber(const std::string &path);          // another one when another file has taken its place; 0: there is none
std::string selfPath();                                // this program
std::string pcName();                                  // its system, with the version
std::string dataFolder();                              // for what QuinVM keeps
std::string runFolder();                               // for what is only there while a machine runs; only this user can look inside
bool usableName(const std::string &name);              // can a file be called this here? Names come from Quin, which allows more
FILE *openFile(const std::string &path, char how);     // 'r' or 'w'; no other program inherits it

inline std::string startsByHand() { return dataFolder() + "/starts-processors.txt"; }      // is there on a PC whose Windows does not start them; see check.cpp

struct PcDrive { std::string name, path; };
std::vector<PcDrive> pcDrives(int64_t &changed);       // the USB drives that are in now, and when that was last different

// Another program. When this goes away the program runs on, unless `with` was set.
class Process {
public:
    struct How {
        std::vector<std::string> args;                 // the first is the program, by its path or for PATH to find
        bool with = false;                             // it ends when we do
        enum { Nowhere, Here, Heard } output = Nowhere, errors = Nowhere;      // Here: where ours goes. Heard: to hear()
        int seconds = 0;                               // it may not take longer; 0: any time
        std::vector<std::pair<std::string, std::string>> environment;
    };
    Process() = default;
    Process(const Process &) = delete;
    ~Process();
    bool start(const How &how, std::string &err);
    int64_t hear(char *b, size_t n, bool wait);        // 0: it says nothing any more, -1: nothing right now
    bool ended();
    int wait();                                        // how it ended
    int code() const { return code_; }                 // 0: well. After ended() or wait()
    const std::string &crash() const { return crash_; }        // why, when it did not end by itself
    void stop();                                       // asks it to end, or on Windows ends it

private:
    void took(int status);
    intptr_t process_ = -1, pipe_ = -1, group_ = 0;
    int code_ = -1;
    bool over_ = false;
    std::string crash_;
};

} // namespace qv
