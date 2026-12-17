// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <mutex>
#include <vector>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <pthread.h>
#include <time.h>
#endif

namespace gcnllr {
// Register once per worker. The field observer samples kernel + user CPU
// while the worker may be blocked, including inside the display driver.
class WorkerClocks {
#ifdef _WIN32
    using Clock=HANDLE;
    static uint64_t elapsed(Clock c) {
        FILETIME created,exit,kernel,user;
        if(!GetThreadTimes(c,&created,&exit,&kernel,&user))return 0;
        auto ticks=[](FILETIME t){return uint64_t(t.dwHighDateTime)<<32 | t.dwLowDateTime;};
        return (ticks(kernel)+ticks(user))*100;
    }
#elif defined(__linux__)
    using Clock=clockid_t;
    static uint64_t elapsed(Clock c) {
        timespec t{};
        return clock_gettime(c,&t)==0 ? uint64_t(t.tv_sec)*1000000000+t.tv_nsec : 0;
    }
#else
    using Clock=int;
    static uint64_t elapsed(Clock){return 0;}
#endif
    std::mutex lock;
    std::vector<Clock> live;
    uint64_t retired{};
public:
    class Member {
        WorkerClocks& owner;
        Clock clock{};
        bool active{};
    public:
        Member(const Member&)=delete;
        explicit Member(WorkerClocks& pool):owner(pool) {
#ifdef _WIN32
            if(!DuplicateHandle(GetCurrentProcess(),GetCurrentThread(),GetCurrentProcess(),
                    &clock,THREAD_QUERY_INFORMATION,FALSE,0))return;
#elif defined(__linux__)
            if(pthread_getcpuclockid(pthread_self(),&clock))return;
#else
            return;
#endif
            std::lock_guard<std::mutex> guard(owner.lock);
            owner.live.push_back(clock);active=true;
        }
        ~Member() {
            if(!active)return;
            std::lock_guard<std::mutex> guard(owner.lock);
            owner.retired+=elapsed(clock);
            for(auto it=owner.live.begin();it!=owner.live.end();++it)
                if(*it==clock){owner.live.erase(it);break;}
#ifdef _WIN32
            CloseHandle(clock);
#endif
        }
    };
    uint64_t ns() {
        std::lock_guard<std::mutex> guard(lock);
        uint64_t total=retired;
        for(auto c:live)total+=elapsed(c);
        return total;
    }
};
inline WorkerClocks compilers,cache_writer,blob_writer;
}
