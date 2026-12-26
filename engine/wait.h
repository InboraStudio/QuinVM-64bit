// wait.h -- sleeping for a short time and waking up when it is over, not a scheduler tick later.
#pragma once
#include <cstdint>
#ifdef _WIN32
#include <windows.h>
#else
#include <ctime>
#include <sys/prctl.h>
#endif

namespace qv {

class PreciseWait {                                    // for one thread
public:
#ifdef _WIN32
    PreciseWait() : t_(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)) {}
    ~PreciseWait() { if (t_) CloseHandle(t_); }
    PreciseWait(const PreciseWait &) = delete;
    void sleep(int64_t ns)
    {
        LARGE_INTEGER d;
        d.QuadPart = -(ns / 100);
        if (d.QuadPart >= 0) return;
        if (t_ && SetWaitableTimerEx(t_, &d, 0, nullptr, nullptr, nullptr, 0)) WaitForSingleObject(t_, INFINITE);
        else Sleep(static_cast<DWORD>((ns + 999999) / 1000000));
    }
private:
    HANDLE t_;
#else
    PreciseWait() { prctl(PR_SET_TIMERSLACK, 1000); }
    void sleep(int64_t ns)
    {
        if (ns <= 0) return;
        timespec t{ns / 1000000000, ns % 1000000000};
        nanosleep(&t, nullptr);
    }
#endif
};

} // namespace qv
