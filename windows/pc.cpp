#include <windows.h>
#include "../engine/pc.h"
#include <algorithm>
#include <cerrno>
#include <ctime>
#include <cwctype>
#include <cstring>
#include <mutex>
#include <thread>

namespace qv {
namespace {
std::string slashes(std::string s) { std::replace(s.begin(), s.end(), '\\', '/'); return s; }
HANDLE handle(intptr_t h) { return reinterpret_cast<HANDLE>(h); }
}

void *newPages(size_t bytes) { return VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
void freePages(void *p, size_t) { if (p) VirtualFree(p, 0, MEM_RELEASE); }

uint64_t pcMemory(bool available)
{
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    return GlobalMemoryStatusEx(&m) ? available ? m.ullAvailPhys : m.ullTotalPhys : 0;
}

void nameThread(const std::string &name) { SetThreadDescription(GetCurrentThread(), wide(name).c_str()); }

std::string fullPath(const std::string &path)
{
    char *p = realpath(path.c_str(), nullptr);
    std::string s = p ? p : "";
    free(p);
    return s;
}

uint64_t fileNumber(const std::string &path) { struct stat s; return stat(path.c_str(), &s) ? 0 : s.st_ino; }

std::string selfPath()
{
    std::wstring w(32768, 0);
    w.resize(GetModuleFileNameW(nullptr, w.data(), 32768));
    return slashes(wide(w));
}

std::string pcName()
{
    wchar_t v[64] = {};
    DWORD n = sizeof v, build = 0, patch = 0, m = sizeof build;
    const wchar_t *key = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    RegGetValueW(HKEY_LOCAL_MACHINE, key, L"DisplayVersion", RRF_RT_REG_SZ, nullptr, v, &n);
    RegGetValueW(HKEY_LOCAL_MACHINE, key, L"UBR", RRF_RT_REG_DWORD, nullptr, &patch, &m);
    n = sizeof(wchar_t) * 32;
    wchar_t b[32] = {};
    RegGetValueW(HKEY_LOCAL_MACHINE, key, L"CurrentBuildNumber", RRF_RT_REG_SZ, nullptr, b, &n);
    build = static_cast<DWORD>(_wtoi(b));
    return std::string(build >= 22000 ? "Windows 11 " : "Windows 10 ") + wide(std::wstring(v)) + ", build " + std::to_string(build) + "." + std::to_string(patch);
}
std::string dataFolder() { return knownFolder("LocalAppData") + "/QuinVM"; }

// Below this user's own data, which Windows keeps other users out of. A socket's path may only have 107 bytes.
std::string runFolder()
{
    std::string dir = dataFolder() + "/run";
    if (dir.size() > 80) {                             // a long user name: the short form Windows has for it
        wchar_t s[MAX_PATH];
        DWORD n = GetShortPathNameW(wide(knownFolder("LocalAppData")).c_str(), s, MAX_PATH);
        if (n && n < MAX_PATH) dir = slashes(wide(std::wstring(s, n))) + "/QuinVM/run";
    }
    mkdir(dir.substr(0, dir.size() - 4).c_str(), 0700);
    mkdir(dir.c_str(), 0700);
    return dir;
}

bool usableName(const std::string &name)
{
    if (name.empty() || name == "." || name == "..") return false;
    for (char c : name) if (static_cast<unsigned char>(c) < 32 || strchr("/\\:*?\"<>|", c)) return false;
    if (name.back() == ' ' || name.back() == '.') return false;        // Windows leaves these out, and means another file
    std::string base = name.substr(0, name.find('.'));
    while (!base.empty() && base.back() == ' ') base.pop_back();
    for (char &c : base) c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
    for (const char *d : {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"}) if (base == d) return false;
    bool port = base.rfind("COM", 0) == 0 || base.rfind("LPT", 0) == 0;
    if (!port) return true;
    std::string n = base.substr(3);
    return !(n.size() == 1 && isdigit(static_cast<unsigned char>(n[0]))) && n != "\xC2\xB9" && n != "\xC2\xB2" && n != "\xC2\xB3";
}

FILE *openFile(const std::string &path, char how)
{
    int fd = open(path.c_str(), how == 'w' ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY);
    if (fd < 0) return nullptr;
    FILE *f = _fdopen(fd, how == 'w' ? "wb" : "rb");
    if (!f) close(fd);
    return f;
}

std::vector<PcDrive> pcDrives(int64_t &changed)
{
    static std::mutex m;
    static DWORD had = 0;
    static int64_t when = 1;
    std::vector<PcDrive> r;
    DWORD in = 0, all = GetLogicalDrives(), mode;
    SetThreadErrorMode(SEM_FAILCRITICALERRORS, &mode);         // no message about an empty card reader
    for (int i = 0; i < 26; i++) {
        if (!(all >> i & 1)) continue;
        std::wstring root{static_cast<wchar_t>(L'A' + i), L':', L'\\'};
        wchar_t label[MAX_PATH + 1] = {};
        if (GetDriveTypeW(root.c_str()) != DRIVE_REMOVABLE || !GetVolumeInformationW(root.c_str(), label, MAX_PATH, nullptr, nullptr, nullptr, nullptr, 0)) continue;
        in |= 1u << i;
        std::string name = wide(std::wstring(label));
        for (char &c : name) if (strchr("/\\:*?\"<>|", c) || static_cast<unsigned char>(c) < 32) c = ' ';
        std::string letter(1, static_cast<char>('A' + i));
        r.push_back({(name.empty() ? "USB drive" : name) + " (" + letter + ")", letter + ":/"});
    }
    SetThreadErrorMode(mode, nullptr);
    std::lock_guard g(m);
    if (in != had) { had = in; when = std::max<int64_t>(time(nullptr), when + 1); }
    changed = when;
    return r;
}

// ── another program ─────────────────────────────────────────────────────────

namespace {
// The rules programs take their command line apart by.
std::wstring quoted(const std::string &a)
{
    std::wstring s = wide(a);
    if (!s.empty() && s.find_first_of(L" \t\n\v\"") == std::wstring::npos) return s;
    std::wstring o = L"\"";
    size_t back = 0;
    for (wchar_t c : s) {
        if (c == L'\\') { back++; continue; }
        o.append(c == L'"' ? back * 2 + 1 : back, L'\\');
        back = 0;
        o += c;
    }
    o.append(back * 2, L'\\');
    return o + L"\"";
}

// Ours with some of it changed: a block of NAME=VALUE, each ended by a zero.
std::wstring environmentWith(const std::vector<std::pair<std::string, std::string>> &more)
{
    std::wstring r;
    wchar_t *all = GetEnvironmentStringsW();
    for (wchar_t *p = all; p && *p; p += wcslen(p) + 1) {
        bool ours = false;
        for (auto &[k, v] : more) { std::wstring w = wide(k + "="); ours |= !_wcsnicmp(p, w.c_str(), w.size()); }
        if (!ours) { r += p; r += L'\0'; }
    }
    if (all) FreeEnvironmentStringsW(all);
    for (auto &[k, v] : more) { r += wide(k + "=" + v); r += L'\0'; }
    return r + L'\0';
}
}

Process::~Process()
{
    if (pipe_ != -1) CloseHandle(handle(pipe_));
    if (group_) CloseHandle(handle(group_));
    if (process_ != -1) CloseHandle(handle(process_));
}

bool Process::start(const How &how, std::string &err)
{
    std::wstring program(32768, 0);
    DWORD n = SearchPathW(nullptr, wide(how.args[0]).c_str(), L".exe", 32768, program.data(), nullptr);
    if (!n || n >= 32768) { err = how.args[0] + " was not found"; return false; }
    program.resize(n);
    std::wstring line;
    for (auto &a : how.args) line += (line.empty() ? L"" : L" ") + quoted(a);
    SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
    HANDLE null = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr), from = nullptr, to = nullptr;
    if (how.output == How::Heard || how.errors == How::Heard) {
        if (!CreatePipe(&from, &to, &inherit, 1 << 16)) { err = winError("CreatePipe"); CloseHandle(null); return false; }
        SetHandleInformation(from, HANDLE_FLAG_INHERIT, 0);
    }
    std::vector<HANDLE> ours;                          // copies of our own that it may inherit
    auto pick = [&](auto kind, DWORD std) {
        if (kind == How::Heard) return to;
        HANDLE h = GetStdHandle(std), c = nullptr;
        if (kind == How::Nowhere || !h || h == INVALID_HANDLE_VALUE || !DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &c, 0, TRUE, DUPLICATE_SAME_ACCESS)) return null;
        ours.push_back(c);
        return c;
    };
    STARTUPINFOEXW s{};
    s.StartupInfo.cb = sizeof s;
    s.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    s.StartupInfo.hStdInput = null;
    s.StartupInfo.hStdOutput = pick(how.output, STD_OUTPUT_HANDLE);
    s.StartupInfo.hStdError = pick(how.errors, STD_ERROR_HANDLE);
    // It gets these and no other handle: a disk or a socket it held on to would stay in use.
    std::vector<HANDLE> give{null};
    for (HANDLE h : {s.StartupInfo.hStdOutput, s.StartupInfo.hStdError}) if (std::find(give.begin(), give.end(), h) == give.end()) give.push_back(h);
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> list(size);
    s.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list.data());
    InitializeProcThreadAttributeList(s.lpAttributeList, 1, 0, &size);
    UpdateProcThreadAttribute(s.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, give.data(), give.size() * sizeof(HANDLE), nullptr, nullptr);
    std::wstring env = environmentWith(how.environment);
    PROCESS_INFORMATION p{};
    DWORD flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT | CREATE_SUSPENDED | (how.output == How::Here ? 0 : CREATE_NO_WINDOW) | (how.with ? 0 : CREATE_NEW_PROCESS_GROUP);
    BOOL ok = CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, TRUE, flags, env.data(), nullptr, &s.StartupInfo, &p);
    DWORD e = GetLastError();
    DeleteProcThreadAttributeList(s.lpAttributeList);
    for (HANDLE h : ours) CloseHandle(h);
    CloseHandle(null);
    if (to) CloseHandle(to);
    if (!ok) { if (from) CloseHandle(from); err = winError(how.args[0], e); return false; }
    if (how.with) {                                    // a group that ends when its last handle, ours, is closed
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION l{};
        l.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &l, sizeof l);
        AssignProcessToJobObject(job, p.hProcess);
        group_ = reinterpret_cast<intptr_t>(job);
    }
    if (how.seconds) {                                 // a watch that lives no longer than it has to
        HANDLE watched = nullptr;
        DuplicateHandle(GetCurrentProcess(), p.hProcess, GetCurrentProcess(), &watched, 0, FALSE, DUPLICATE_SAME_ACCESS);
        std::thread([watched, ms = static_cast<DWORD>(how.seconds) * 1000] { if (WaitForSingleObject(watched, ms) == WAIT_TIMEOUT) TerminateProcess(watched, 1); CloseHandle(watched); }).detach();
    }
    ResumeThread(p.hThread);
    CloseHandle(p.hThread);
    process_ = reinterpret_cast<intptr_t>(p.hProcess);
    pipe_ = from ? reinterpret_cast<intptr_t>(from) : -1;
    return true;
}

int64_t Process::hear(char *b, size_t n, bool wait)
{
    if (pipe_ == -1) return 0;
    DWORD got = 0;
    if (!wait) {
        if (!PeekNamedPipe(handle(pipe_), nullptr, 0, nullptr, &got, nullptr)) return 0;
        if (!got) return -1;
    }
    return ReadFile(handle(pipe_), b, static_cast<DWORD>(n), &got, nullptr) ? got : 0;
}

void Process::took(int status)
{
    over_ = true;
    code_ = status;
    auto c = static_cast<DWORD>(status);
    if (c < 0xC0000000) return;                        // what a program that crashed ends with
    char b[64];
    snprintf(b, sizeof b, c == 0xC0000135 ? "a file it needs is missing, %08lx" : c == 0xC0000005 ? "it used memory that is not there, %08lx" : "%08lx", c);
    crash_ = b;
}

bool Process::ended() { if (!over_ && process_ != -1 && WaitForSingleObject(handle(process_), 0) == WAIT_OBJECT_0) wait(); return over_; }

int Process::wait()
{
    if (over_ || process_ == -1) return code_;
    WaitForSingleObject(handle(process_), INFINITE);
    DWORD c = 1;
    GetExitCodeProcess(handle(process_), &c);
    took(static_cast<int>(c));
    return code_;
}

void Process::stop() { if (process_ != -1 && !over_) TerminateProcess(handle(process_), 1); }

} // namespace qv
