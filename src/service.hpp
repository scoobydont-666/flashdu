// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstddef>
#include <cstring>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// Minimal Linux sd_notify protocol. A stalled event loop must stop heartbeats,
// so progress notifications always originate on the indexer's own thread.
class Service {
    using Clock = std::chrono::steady_clock;
    sockaddr_un address{};
    socklen_t length=0;
    bool started=false;
    Clock::time_point next{};
    std::chrono::milliseconds period{0};

    bool send(const char* message) const noexcept {
        if (!length) return false;
        int fd=socket(AF_UNIX,SOCK_DGRAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);
        if (fd<0) return false;
        auto result=sendto(fd,message,std::strlen(message),MSG_NOSIGNAL,
                           reinterpret_cast<const sockaddr*>(&address),length);
        close(fd);
        return result>=0;
    }
public:
    Service() {
        auto dest=std::getenv("NOTIFY_SOCKET");
        if (!dest || (*dest!='/' && *dest!='@')) return;
        size_t n=std::strlen(dest);
        if (n<2 || n>=sizeof address.sun_path) return;
        address.sun_family=AF_UNIX;
        std::memcpy(address.sun_path,dest,n);
        if (*dest=='@') address.sun_path[0]=0;
        length=offsetof(sockaddr_un,sun_path)+n+(*dest!='@');
        auto pid=std::getenv("WATCHDOG_PID");
        auto us=std::getenv("WATCHDOG_USEC");
        if (us && (!pid || std::strtol(pid,nullptr,10)==getpid())) {
            auto interval=std::strtoll(us,nullptr,10);
            if (interval>0)
                period=std::chrono::milliseconds(std::clamp<long long>(interval/4000,1,30000));
        }
    }
    void ready(bool degraded) {
        if (started || !length) return;
        started=send(degraded ? "READY=1\nSTATUS=Index available with incomplete coverage" :
                                "READY=1\nSTATUS=Watching filesystem");
        tick();
    }
    void tick() noexcept {
        if (!started || !period.count() || Clock::now()<next) return;
        if (send("WATCHDOG=1")) next=Clock::now()+period;
    }
    int timeout() const {
        return period.count() ? std::min<int64_t>(500,period.count()) : 500;
    }
    void stop() const { if (started) send("STOPPING=1"); }
};
