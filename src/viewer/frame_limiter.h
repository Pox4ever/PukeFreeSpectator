// Draws at most so many pictures a second, evenly spaced. Time is divided into turns of that length, and each turn gets one
// picture: the newest there is when the turn begins, or the first to arrive after that. So a game that's slower than the
// limit isn't held up.
#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>

namespace pox {

class FrameLimiter {
public:
    FrameLimiter() {
        QueryPerformanceFrequency(&frequency_);
        // An ordinary timer can be a whole refresh late (Windows 10 before 1803 has no other).
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer_) timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    ~FrameLimiter() {
        if (timer_) CloseHandle(timer_);
    }
    FrameLimiter(const FrameLimiter&) = delete;
    FrameLimiter& operator=(const FrameLimiter&) = delete;

    // Sleeps until the turn after the last picture's. 0 = no limit.
    void Wait(int perSecond) {
        if (perSecond != perSecond_) {
            perSecond_ = perSecond;
            drawn_ = -1;
        }
        // A timer can also be a little early.
        for (int i = 0; perSecond_ && timer_ && Turn() == drawn_ && i < 10; ++i) {
            const double left = static_cast<double>(drawn_ + 1) / perSecond_ - Now();
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(left * 1e7) - 1;  // from now, in steps of 100 ns
            if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) return;
            WaitForSingleObject(timer_, 100);
        }
    }
    // Call when a picture is being drawn.
    void Drawing() { drawn_ = perSecond_ ? Turn() : -1; }

private:
    double Now() const {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return static_cast<double>(now.QuadPart) / static_cast<double>(frequency_.QuadPart);
    }
    int64_t Turn() const { return static_cast<int64_t>(Now() * perSecond_); }

    HANDLE timer_ = nullptr;
    LARGE_INTEGER frequency_{};
    int perSecond_ = 0;
    int64_t drawn_ = -1;  // the turn of the last picture
};

}  // namespace pox
