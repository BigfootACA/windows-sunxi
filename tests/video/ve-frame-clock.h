// SPDX-License-Identifier: MIT
#pragma once
#include <windows.h>
#include <cstdlib>
#include <cstdio>

// Use one rational clock for MF timestamps, CBR validation and output
// deadlines. Splitting the quotient keeps long 30000/1001 runs exact.
struct FrameClock {
    UINT num=30, den=1;
    bool paced=false;
    bool Parse(const char *s) {
        char *end=nullptr;
        if (*s<'1' || *s>'9') return false;
        auto n=strtoull(s,&end,10);
        if (n>240000) return false;
        UINT d=1;
        if (*end=='/') {
            ++end;
            if (*end<'1' || *end>'9') return false;
            auto divisor=strtoull(end,&end,10);
            if (divisor>10000) return false;
            d=UINT(divisor);
        }
        if (*end || n<d || n>240ull*d) return false;
        num=UINT(n); den=d;
        return true;
    }
    LONGLONG Time(UINT64 i) const {
        const UINT64 units=10000000ull*den;
        return LONGLONG((i/num)*units+(i%num)*units/num);
    }
    UINT64 Bytes(UINT64 i,UINT32 bps) const {
        const UINT64 ticks=i*den, divisor=8ull*num;
        return ticks/divisor*bps+(ticks%divisor)*bps/divisor;
    }
};

struct FramePacer {
    HANDLE timer=nullptr;
    LARGE_INTEGER start{},freq{};
    UINT count=0,late=0;
    LONGLONG worst=0, startup=0;
    FramePacer() = default;
    FramePacer(const FramePacer &) = delete;
    FramePacer &operator=(const FramePacer &) = delete;
    ~FramePacer() { if (timer) CloseHandle(timer); }
    HRESULT Start(const FrameClock &clock) {
        if (!clock.paced) return S_OK;
        timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                     SYNCHRONIZE|TIMER_MODIFY_STATE);
        if (!timer) return HRESULT_FROM_WIN32(GetLastError());
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
        return S_OK;
    }
    LONGLONG At(LONGLONG counter) const {
        LONGLONG delta=counter-start.QuadPart;
        return delta/freq.QuadPart*10000000+(delta%freq.QuadPart)*10000000/freq.QuadPart;
    }
    LONGLONG Elapsed() const {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return At(now.QuadPart);
    }
    HRESULT Wait(const FrameClock &clock, bool input=false) {
        if (!timer) return S_OK;
        // Prime the pipeline before starting the media clock. Account for
        // cold device and buffer initialization separately from pacing.
        if (!count) {
            startup=Elapsed();
            QueryPerformanceCounter(&start);
        }
        // Input starts immediately. Output starts one period after priming.
        // Recheck QPC after waking. Never accumulate rounded sleep periods.
        const LONGLONG due=clock.Time(UINT64(count)+(input ? 0 : 1));
        for (;;) {
            LARGE_INTEGER remaining;
            remaining.QuadPart=Elapsed()-due;
            if (remaining.QuadPart>=0) {
                if (remaining.QuadPart>worst) worst=remaining.QuadPart;
                if (remaining.QuadPart>=clock.Time(1)) ++late;
                ++count;
                return S_OK;
            }
            if (!SetWaitableTimer(timer,&remaining,0,nullptr,nullptr,FALSE))
                return HRESULT_FROM_WIN32(GetLastError());
            if (WaitForSingleObject(timer,INFINITE)!=WAIT_OBJECT_0) return E_FAIL;
        }
    }
    void Report(const FrameClock &clock) const {
        if (timer) std::printf("PACED fps=%u/%u frames=%u startup=%.3fms target=%.3fms actual=%.3fms worst=%.3fms late_by_frame=%u\n",
            clock.num,clock.den,count,startup/10000.0,clock.Time(count)/10000.0,Elapsed()/10000.0,worst/10000.0,late);
    }
};
