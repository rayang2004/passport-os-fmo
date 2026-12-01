#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/select.h>

namespace fmo {
class IdleDeadline {
    int64_t now_,end_;
public:
    explicit IdleDeadline(int64_t now):now_(now),end_(now+1000000){}
    void include(int64_t at){end_=std::min(end_,std::max(now_+1000,at));}
    unsigned milliseconds()const{return static_cast<unsigned>(std::max<int64_t>(1,(end_-now_)/1000));}
};

// One lazy loopback socket lets the worker wait for APRS and control/MQTT
// notifications together, without another task or an audio-stack allocation.
// The lock prevents a callback from writing a descriptor recycled after close.
class WakeSocket {
    std::mutex mutex_;
    int fd_=-1;
    std::atomic<bool> waiting_{false},notified_{false};
public:
    bool open(){
        std::lock_guard<std::mutex> lock(mutex_);
        if(fd_>=0)return true;
        const int fd=socket(AF_INET,SOCK_DGRAM,0);
        if(fd<0)return false;
        sockaddr_in addr{};addr.sin_family=AF_INET;addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        socklen_t n=sizeof(addr);
        if(bind(fd,reinterpret_cast<sockaddr *>(&addr),n)||
           getsockname(fd,reinterpret_cast<sockaddr *>(&addr),&n)||
           connect(fd,reinterpret_cast<sockaddr *>(&addr),n)||
           fcntl(fd,F_SETFL,fcntl(fd,F_GETFL,0)|O_NONBLOCK)<0){::close(fd);return false;}
        fd_=fd;return true;
    }
    void close(){std::lock_guard<std::mutex> lock(mutex_);if(fd_>=0)::close(fd_);fd_=-1;notified_=false;}
    void notify(){
        if(notified_.exchange(true)||!waiting_.load())return;
        std::lock_guard<std::mutex> lock(mutex_);
        if(fd_>=0){const char byte=1;send(fd_,&byte,1,0);}
    }
    bool available(){std::lock_guard<std::mutex> lock(mutex_);return fd_>=0;}
    // Worker alone waits/closes. A datagram already queued before select also
    // wakes it; failed/saturated sends are bounded by the one-second deadline.
    void wait(int aprs,unsigned ms){
        waiting_=true;
        // Check after advertising the wait: a callback in the handoff window
        // either leaves this flag or writes the socket. Active audio needs no
        // extra loopback packet per frame.
        if(notified_.exchange(false)){waiting_=false;return;}
        fd_set reads;FD_ZERO(&reads);FD_SET(fd_,&reads);
        if(aprs>=0)FD_SET(aprs,&reads);
        timeval timeout{static_cast<time_t>(ms/1000),static_cast<suseconds_t>((ms%1000)*1000)};
        if(select(std::max(fd_,aprs)+1,&reads,nullptr,nullptr,&timeout)>0&&FD_ISSET(fd_,&reads)){
            char bytes[32];
            for(unsigned i=0;i<8&&recv(fd_,bytes,sizeof(bytes),0)>0;++i){}
        }
        waiting_=false;
    }
};
}
