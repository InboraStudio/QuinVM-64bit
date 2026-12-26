#include "../engine/pc.h"
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <pthread.h>
#include <pwd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include <sys/utsname.h>

namespace qv {

void *newPages(size_t bytes)
{
    void *p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

void freePages(void *p, size_t bytes) { if (p) munmap(p, bytes); }

uint64_t pcMemory(bool available)
{
    std::ifstream f("/proc/meminfo");
    std::string k;
    for (uint64_t kb; f >> k >> kb; f.ignore(64, '\n'))
        if (k == (available ? "MemAvailable:" : "MemTotal:")) return kb * 1024;
    return 0;
}

void nameThread(const std::string &name) { pthread_setname_np(pthread_self(), name.substr(0, 15).c_str()); }

std::string fullPath(const std::string &path)
{
    char b[PATH_MAX];
    return realpath(path.c_str(), b) ? b : "";
}

uint64_t fileNumber(const std::string &path) { struct stat s; return stat(path.c_str(), &s) ? 0 : s.st_ino; }

std::string selfPath()
{
    char b[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", b, sizeof b);
    return n > 0 ? std::string(b, static_cast<size_t>(n)) : "";
}

std::string pcName() { utsname u{}; uname(&u); return std::string(u.sysname) + " " + u.release; }
std::string dataFolder()
{
    const char *data = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    return (data && *data ? std::string(data) : std::string(home ? home : ".") + "/.local/share") + "/quinvm";
}

std::string runFolder()
{
    const char *run = getenv("XDG_RUNTIME_DIR");
    std::string dir = run && *run ? std::string(run) + "/quinvm" : "/tmp/quinvm-" + std::to_string(getuid());
    mkdir(dir.c_str(), 0700);
    return dir;
}

bool usableName(const std::string &n) { return !n.empty() && n != "." && n != ".." && n.find('/') == std::string::npos && n.find('\0') == std::string::npos; }

FILE *openFile(const std::string &path, char how) { return fopen(path.c_str(), how == 'w' ? "we" : "re"); }

std::vector<PcDrive> pcDrives(int64_t &changed)
{
    std::vector<PcDrive> r;
    const passwd *u = getpwuid(getuid());
    changed = 0;
    if (!u) return r;
    for (std::string base : {"/run/media/", "/media/"}) {
        std::string d = base + u->pw_name;
        struct stat st;
        if (!stat(d.c_str(), &st)) changed = std::max<int64_t>(changed, st.st_mtim.tv_sec);
        DIR *dir = opendir(d.c_str());
        if (!dir) continue;
        while (dirent *e = readdir(dir)) {
            std::string p = d + "/" + e->d_name;
            if (usableName(e->d_name) && !lstat(p.c_str(), &st) && S_ISDIR(st.st_mode)) r.push_back({e->d_name, p});
        }
        closedir(dir);
    }
    return r;
}

// ── another program ─────────────────────────────────────────────────────────

Process::~Process()
{
    if (pipe_ >= 0) close(static_cast<int>(pipe_));
    if (process_ > 0 && !over_)                        // it lives on; somebody has to take it off the system's list when it ends
        std::thread([pid = static_cast<pid_t>(process_)] { int x; while (waitpid(pid, &x, 0) < 0 && errno == EINTR) {} }).detach();
}

bool Process::start(const How &how, std::string &err)
{
    int p[2] = {-1, -1}, bad[2];                       // bad: why it could not be started; closes by itself when it was
    if (pipe2(bad, O_CLOEXEC)) { err = strerror(errno); return false; }
    if ((how.output == How::Heard || how.errors == How::Heard) && pipe2(p, O_CLOEXEC)) { err = strerror(errno); close(bad[0]); close(bad[1]); return false; }
    std::vector<char *> argv;
    for (auto &s : how.args) argv.push_back(const_cast<char *>(s.c_str()));
    argv.push_back(nullptr);
    std::vector<std::string> own;                      // everything is made before the fork: afterwards only system calls are safe
    std::vector<char *> env;
    for (char **e = environ; *e; e++) {
        bool ours = false;
        for (auto &[k, v] : how.environment) ours |= !strncmp(*e, (k + "=").c_str(), k.size() + 1);
        if (!ours) env.push_back(*e);
    }
    for (auto &[k, v] : how.environment) own.push_back(k + "=" + v);
    for (auto &s : own) env.push_back(s.data());
    env.push_back(nullptr);
    pid_t me = getpid(), pid = fork();
    if (!pid) {
        if (how.with) { prctl(PR_SET_PDEATHSIG, SIGTERM); if (getppid() != me) _exit(1); }
        else setsid();                                 // closing the terminal does not end it
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
        int null = open("/dev/null", O_RDWR);
        dup2(null, 0);
        if (how.output != How::Here) dup2(how.output == How::Heard ? p[1] : null, 1);
        if (how.errors != How::Here) dup2(how.errors == How::Heard ? p[1] : null, 2);
        dup2(bad[1], 3);
        fcntl(3, F_SETFD, FD_CLOEXEC);
        close_range(4, ~0u, 0);
        if (how.seconds) alarm(static_cast<unsigned>(how.seconds));
        execvpe(argv[0], argv.data(), env.data());
        int e = errno;
        if (write(3, &e, sizeof e) < 0) {}
        _exit(127);
    }
    int e = pid < 0 ? errno : 0;
    close(bad[1]);
    if (p[1] >= 0) close(p[1]);
    if (pid > 0) { ssize_t n; while ((n = read(bad[0], &e, sizeof e)) < 0 && errno == EINTR) {} if (n != sizeof e) e = 0; }
    close(bad[0]);
    if (e) {
        if (pid > 0) waitpid(pid, nullptr, 0);
        if (p[0] >= 0) close(p[0]);
        err = how.args[0] + ": " + strerror(e);
        return false;
    }
    process_ = pid;
    pipe_ = p[0];
    return true;
}

int64_t Process::hear(char *b, size_t n, bool wait)
{
    if (pipe_ < 0) return 0;
    int fd = static_cast<int>(pipe_);
    fcntl(fd, F_SETFL, wait ? 0 : O_NONBLOCK);
    for (;;) {
        ssize_t k = read(fd, b, n);
        if (k >= 0) return k;
        if (errno == EINTR) continue;
        return errno == EAGAIN ? -1 : 0;
    }
}

void Process::took(int st)
{
    over_ = true;
    code_ = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    if (WIFSIGNALED(st)) crash_ = strsignal(WTERMSIG(st));
}

bool Process::ended()
{
    int st;
    if (!over_ && process_ > 0 && waitpid(static_cast<pid_t>(process_), &st, WNOHANG) == process_) took(st);
    return over_;
}

int Process::wait()
{
    int st = 0;
    if (over_ || process_ <= 0) return code_;
    while (waitpid(static_cast<pid_t>(process_), &st, 0) < 0) if (errno != EINTR) return code_;
    took(st);
    return code_;
}

void Process::stop() { if (process_ > 0 && !over_) kill(static_cast<pid_t>(process_), SIGTERM); }

} // namespace qv
