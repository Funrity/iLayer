#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <vector>

#include "runner.h"

namespace ilayer::loader {

namespace {

std::mutex g_mu;
std::set<int> g_fds;  // descriptors created through this layer

void track(int fd) { std::lock_guard<std::mutex> lk(g_mu); g_fds.insert(fd); }
bool tracked(int fd) { std::lock_guard<std::mutex> lk(g_mu); return g_fds.count(fd) != 0; }

}  // namespace

int* guestErrnoPtr();  // the calling thread's errno cell, defined in libsystem_shim.cpp
#define g_guestErrno (*guestErrnoPtr())

int netErrnoToDarwin(int e) {
    switch (e) {
        case EAGAIN: return 35;
        case EINPROGRESS: return 36;
        case EALREADY: return 37;
        case ENOTSOCK: return 38;
        case EDESTADDRREQ: return 39;
        case EMSGSIZE: return 40;
        case EPROTOTYPE: return 41;
        case ENOPROTOOPT: return 42;
        case EPROTONOSUPPORT: return 43;
        case EOPNOTSUPP: return 45;
        case EAFNOSUPPORT: return 47;
        case EADDRINUSE: return 48;
        case EADDRNOTAVAIL: return 49;
        case ENETDOWN: return 50;
        case ENETUNREACH: return 51;
        case ECONNABORTED: return 53;
        case ECONNRESET: return 54;
        case ENOBUFS: return 55;
        case EISCONN: return 56;
        case ENOTCONN: return 57;
        case ETIMEDOUT: return 60;
        case ECONNREFUSED: return 61;
        case EHOSTUNREACH: return 65;
        case ENOTEMPTY: return 66;
        case EDEADLK: return 11;
        default: return e;
    }
}

bool netIsHostFd(int fd) { return fd >= 0 && fd < 1000 && tracked(fd); }

namespace {

struct KqReg {
    uintptr_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    void* udata;
    bool enabled = true;
    int aux = -1;  // eventfd / timerfd owned by this registration
};
struct Kq {
    std::mutex mu;
    std::map<std::pair<uintptr_t, int16_t>, KqReg> regs;
    std::map<int, uint32_t> fdMask;  // fds currently added to epoll and with which events
    std::vector<std::vector<uint8_t>> pending;  // events that did not fit into the caller's list (32-byte kevent records)
    std::map<int, std::pair<uintptr_t, int16_t>> auxOwner;  // eventfd/timerfd -> registration
};
std::map<int, std::shared_ptr<Kq>>& kqs() { static std::map<int, std::shared_ptr<Kq>> m; return m; }
std::shared_ptr<Kq> kqOf(int fd) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = kqs().find(fd);
    return it == kqs().end() ? nullptr : it->second;
}

constexpr int16_t EVFILT_READ_ = -1, EVFILT_WRITE_ = -2, EVFILT_SIGNAL_ = -6, EVFILT_TIMER_ = -7, EVFILT_USER_ = -10;
constexpr uint16_t EV_ADD_ = 1, EV_DELETE_ = 2, EV_ENABLE_ = 4, EV_DISABLE_ = 8, EV_ONESHOT_ = 0x10, EV_CLEAR_ = 0x20, EV_RECEIPT_ = 0x40,
                   EV_DISPATCH_ = 0x80, EV_ERROR_ = 0x4000, EV_EOF_ = 0x8000;
constexpr uint32_t NOTE_TRIGGER_ = 0x01000000;

struct DKevent {  // Darwin struct kevent (64-bit)
    uintptr_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    intptr_t data;
    void* udata;
};
static_assert(sizeof(DKevent) == 32, "kevent layout");

void putEvent(std::vector<uint8_t>& out, const DKevent& e) {
    const auto* p = reinterpret_cast<const uint8_t*>(&e);
    out.insert(out.end(), p, p + sizeof(e));
}

uint32_t wantedMask(Kq& kq, int fd) {
    uint32_t m = 0;
    bool edge = false;
    for (int16_t f : {EVFILT_READ_, EVFILT_WRITE_}) {
        auto it = kq.regs.find({static_cast<uintptr_t>(fd), f});
        if (it == kq.regs.end() || !it->second.enabled) continue;
        m |= f == EVFILT_READ_ ? (EPOLLIN | EPOLLRDHUP) : EPOLLOUT;
        if (it->second.flags & (EV_CLEAR_ | EV_ONESHOT_ | EV_DISPATCH_)) edge = true;
    }
    if (m && edge) m |= EPOLLET;
    return m;
}
// Brings the epoll registration of `fd` in line with the kqueue registrations. Returns 0 or a Linux errno.
int syncFd(int epfd, Kq& kq, int fd) {
    const uint32_t want = wantedMask(kq, fd);
    auto cur = kq.fdMask.find(fd);
    epoll_event ev{};
    ev.events = want;
    ev.data.u64 = (static_cast<uint64_t>(1) << 40) | static_cast<uint32_t>(fd);
    if (!want) {
        if (cur != kq.fdMask.end()) { epoll_ctl(epfd, EPOLL_CTL_DEL, fd, nullptr); kq.fdMask.erase(cur); }
        return 0;
    }
    if (cur == kq.fdMask.end()) {
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev) != 0) return errno;
        kq.fdMask[fd] = want;
    } else if (cur->second != want || (want & EPOLLET)) {
        if (epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev) != 0) return errno;  // re-arming also reports readiness that is already there
        cur->second = want;
    }
    return 0;
}

int applyChange(int epfd, Kq& kq, const DKevent& c) {
    const auto key = std::make_pair(c.ident, c.filter);
    auto it = kq.regs.find(key);
    if (c.flags & EV_DELETE_) {
        if (it == kq.regs.end()) return ENOENT;
        if (it->second.aux >= 0) {
            epoll_ctl(epfd, EPOLL_CTL_DEL, it->second.aux, nullptr);
            kq.auxOwner.erase(it->second.aux);
            close(it->second.aux);
        }
        kq.regs.erase(it);
        if (c.filter == EVFILT_READ_ || c.filter == EVFILT_WRITE_) return syncFd(epfd, kq, static_cast<int>(c.ident));
        return 0;
    }
    if (c.flags & EV_ADD_) {
        if (it == kq.regs.end()) {
            KqReg r{c.ident, c.filter, c.flags, c.fflags, c.data, c.udata};
            it = kq.regs.emplace(key, r).first;
        } else {
            it->second.flags = c.flags;
            it->second.udata = c.udata;
            it->second.enabled = true;
        }
        if (c.filter == EVFILT_USER_ && it->second.aux < 0) {
            const int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            if (efd < 0) return errno;
            epoll_event ev{};
            ev.events = EPOLLIN | EPOLLET;
            ev.data.u64 = (static_cast<uint64_t>(2) << 40) | static_cast<uint32_t>(efd);
            epoll_ctl(epfd, EPOLL_CTL_ADD, efd, &ev);
            it->second.aux = efd;
            kq.auxOwner[efd] = key;
        } else if (c.filter == EVFILT_TIMER_) {
            if (it->second.aux < 0) {
                const int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
                if (tfd < 0) return errno;
                epoll_event ev{};
                ev.events = EPOLLIN;
                ev.data.u64 = (static_cast<uint64_t>(2) << 40) | static_cast<uint32_t>(tfd);
                epoll_ctl(epfd, EPOLL_CTL_ADD, tfd, &ev);
                it->second.aux = tfd;
                kq.auxOwner[tfd] = key;
            }
            // data: period in ms by default; NOTE_SECONDS 1, NOTE_USECONDS 2, NOTE_NSECONDS 4
            long long ns = static_cast<long long>(c.data) * 1000000ll;
            if (c.fflags & 1) ns = static_cast<long long>(c.data) * 1000000000ll;
            else if (c.fflags & 2) ns = static_cast<long long>(c.data) * 1000ll;
            else if (c.fflags & 4) ns = c.data;
            itimerspec its{};
            its.it_value.tv_sec = ns / 1000000000ll;
            its.it_value.tv_nsec = ns % 1000000000ll;
            if (!its.it_value.tv_sec && !its.it_value.tv_nsec) its.it_value.tv_nsec = 1;
            if (!(c.flags & EV_ONESHOT_)) its.it_interval = its.it_value;
            timerfd_settime(it->second.aux, 0, &its, nullptr);
        }
    } else if (it == kq.regs.end()) {
        return ENOENT;
    }
    if (c.flags & EV_DISABLE_) it->second.enabled = false;
    if (c.flags & EV_ENABLE_) it->second.enabled = true;
    if (c.filter == EVFILT_USER_ && (c.fflags & NOTE_TRIGGER_) && it->second.aux >= 0 && it->second.enabled) {
        const uint64_t one = 1;
        (void)!write(it->second.aux, &one, sizeof(one));
    }
    if (c.filter == EVFILT_READ_ || c.filter == EVFILT_WRITE_) return syncFd(epfd, kq, static_cast<int>(c.ident));
    return 0;
}

// Turns one epoll event into kevents (appended to `out`).
void translate(int epfd, Kq& kq, const epoll_event& ev, std::vector<uint8_t>& out) {
    const uint64_t tag = ev.data.u64 >> 40;
    const int fd = static_cast<int>(ev.data.u64 & 0xffffffffu);
    auto finish = [&](KqReg& r, DKevent& e) {
        if (r.flags & EV_ONESHOT_) {
            const auto key = std::make_pair(r.ident, r.filter);
            if (r.aux >= 0) { epoll_ctl(epfd, EPOLL_CTL_DEL, r.aux, nullptr); kq.auxOwner.erase(r.aux); close(r.aux); }
            kq.regs.erase(key);
            if (e.filter == EVFILT_READ_ || e.filter == EVFILT_WRITE_) syncFd(epfd, kq, fd);
        } else if (r.flags & EV_DISPATCH_) {
            r.enabled = false;
            if (e.filter == EVFILT_READ_ || e.filter == EVFILT_WRITE_) syncFd(epfd, kq, fd);
        }
    };
    if (tag == 2) {  // eventfd / timerfd
        auto ow = kq.auxOwner.find(fd);
        if (ow == kq.auxOwner.end()) return;
        auto it = kq.regs.find(ow->second);
        if (it == kq.regs.end() || !it->second.enabled) return;
        uint64_t count = 0;
        (void)!read(fd, &count, sizeof(count));
        DKevent e{it->second.ident, it->second.filter, static_cast<uint16_t>(it->second.flags & ~EV_ADD_), 0,
                  it->second.filter == EVFILT_TIMER_ ? static_cast<intptr_t>(count ? count : 1) : 0, it->second.udata};
        putEvent(out, e);
        finish(it->second, e);
        return;
    }
    for (int16_t f : {EVFILT_READ_, EVFILT_WRITE_}) {
        auto it = kq.regs.find({static_cast<uintptr_t>(fd), f});
        if (it == kq.regs.end() || !it->second.enabled) continue;
        const bool rd = f == EVFILT_READ_;
        const uint32_t hit = rd ? (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR) : (EPOLLOUT | EPOLLERR | EPOLLHUP);
        if (!(ev.events & hit)) continue;
        DKevent e{it->second.ident, f, static_cast<uint16_t>(it->second.flags & ~EV_ADD_), 0, 0, it->second.udata};
        if (rd) {
            int avail = 0;
            if (ioctl(fd, FIONREAD, &avail) == 0) e.data = avail;
            if (ev.events & (EPOLLRDHUP | EPOLLHUP)) e.flags |= EV_EOF_;
        } else {
            e.data = 65536;
            if (ev.events & EPOLLHUP) e.flags |= EV_EOF_;
        }
        if (ev.events & EPOLLERR) {
            int err = 0;
            socklen_t l = sizeof(err);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l);
            e.fflags = static_cast<uint32_t>(netErrnoToDarwin(err));
            e.flags |= EV_EOF_;
        }
        putEvent(out, e);
        finish(it->second, e);
    }
}

}  // namespace

extern "C" {

// ---- generic helpers ------------------------------------------------------------------------------------------------
static long fail(int linuxErrno) { g_guestErrno = netErrnoToDarwin(linuxErrno); return -1; }
#define NETCALL(expr) [&]() -> long { long r_ = (expr); if (r_ < 0) g_guestErrno = netErrnoToDarwin(errno); return r_; }()

// Darwin AF_* / SOCK_* / protocol numbers -> Linux
static int toLinuxFamily(int f) { return f == 30 ? AF_INET6 : f; }
static int toDarwinFamily(int f) { return f == AF_INET6 ? 30 : f; }

// sockaddr conversion. Darwin: {u8 len; u8 family; ...}. Linux: {u16 family; ...} with the same payload afterwards.
static bool toLinuxAddr(const void* in, unsigned len, sockaddr_storage* out, socklen_t* outLen) {
    if (!in || len < 2) return false;
    const uint8_t* d = static_cast<const uint8_t*>(in);
    std::memset(out, 0, sizeof(*out));
    const int fam = toLinuxFamily(d[1]);
    auto* o = reinterpret_cast<uint8_t*>(out);
    const uint16_t f16 = static_cast<uint16_t>(fam);
    std::memcpy(o, &f16, 2);
    const unsigned payload = len > 2 ? len - 2 : 0;
    if (payload > sizeof(*out) - 2) return false;
    std::memcpy(o + 2, d + 2, payload);
    *outLen = len;
    if (fam == AF_UNIX) *outLen = static_cast<socklen_t>(2 + std::min<unsigned>(payload, 108));
    return true;
}
static void toDarwinAddr(const sockaddr* in, socklen_t len, void* out, unsigned* outLen) {
    if (!out || !outLen) return;
    uint8_t tmp[128] = {};
    uint16_t f16 = 0;
    if (len >= 2) std::memcpy(&f16, in, 2);
    const unsigned n = std::min<unsigned>(len, sizeof(tmp));
    std::memcpy(tmp + 2, reinterpret_cast<const uint8_t*>(in) + 2, n > 2 ? n - 2 : 0);
    tmp[0] = static_cast<uint8_t>(n);
    tmp[1] = static_cast<uint8_t>(toDarwinFamily(f16));
    const unsigned cap = *outLen;
    std::memcpy(out, tmp, std::min(cap, n));
    *outLen = n;
}

static int toLinuxMsgFlags(int f) {
    int r = 0;
    if (f & 0x1) r |= MSG_OOB;
    if (f & 0x2) r |= MSG_PEEK;
    if (f & 0x40) r |= MSG_WAITALL;
    if (f & 0x80) r |= MSG_DONTWAIT;
    return r;
}

// ---- sockets --------------------------------------------------------------------------------------------------------
int n_socket(int domain, int type, int proto) {
    signal(SIGPIPE, SIG_IGN);
    const int fd = socket(toLinuxFamily(domain), type | SOCK_CLOEXEC, proto);
    if (fd < 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    track(fd);
    return fd;
}
int n_socketpair(int domain, int type, int proto, int* sv) {
    signal(SIGPIPE, SIG_IGN);
    int v[2];
    if (socketpair(toLinuxFamily(domain), type | SOCK_CLOEXEC, proto, v) != 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    track(v[0]);
    track(v[1]);
    sv[0] = v[0];
    sv[1] = v[1];
    return 0;
}
int n_pipe(int* fds) {
    int v[2];
    if (pipe2(v, O_CLOEXEC) != 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    track(v[0]);
    track(v[1]);
    fds[0] = v[0];
    fds[1] = v[1];
    return 0;
}
int n_connect(int fd, const void* addr, unsigned len) {
    sockaddr_storage ss;
    socklen_t sl;
    if (!toLinuxAddr(addr, len, &ss, &sl)) return static_cast<int>(fail(EINVAL));
    return static_cast<int>(NETCALL(connect(fd, reinterpret_cast<sockaddr*>(&ss), sl)));
}
int n_bind(int fd, const void* addr, unsigned len) {
    sockaddr_storage ss;
    socklen_t sl;
    if (!toLinuxAddr(addr, len, &ss, &sl)) return static_cast<int>(fail(EINVAL));
    return static_cast<int>(NETCALL(bind(fd, reinterpret_cast<sockaddr*>(&ss), sl)));
}
int n_listen(int fd, int backlog) { return static_cast<int>(NETCALL(listen(fd, backlog))); }
int n_accept(int fd, void* addr, unsigned* len) {
    sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    const int c = accept4(fd, reinterpret_cast<sockaddr*>(&ss), &sl, SOCK_CLOEXEC);
    if (c < 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    track(c);
    if (addr && len) toDarwinAddr(reinterpret_cast<sockaddr*>(&ss), sl, addr, len);
    return c;
}
int n_getsockname(int fd, void* addr, unsigned* len) {
    sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &sl) != 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    toDarwinAddr(reinterpret_cast<sockaddr*>(&ss), sl, addr, len);
    return 0;
}
int n_getpeername(int fd, void* addr, unsigned* len) {
    sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&ss), &sl) != 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    toDarwinAddr(reinterpret_cast<sockaddr*>(&ss), sl, addr, len);
    return 0;
}
long n_send(int fd, const void* buf, unsigned long n, int flags) {
    return NETCALL(send(fd, buf, n, toLinuxMsgFlags(flags) | MSG_NOSIGNAL));
}
long n_recv(int fd, void* buf, unsigned long n, int flags) { return NETCALL(recv(fd, buf, n, toLinuxMsgFlags(flags))); }
long n_sendto(int fd, const void* buf, unsigned long n, int flags, const void* addr, unsigned alen) {
    if (!addr) return n_send(fd, buf, n, flags);
    sockaddr_storage ss;
    socklen_t sl;
    if (!toLinuxAddr(addr, alen, &ss, &sl)) return fail(EINVAL);
    return NETCALL(sendto(fd, buf, n, toLinuxMsgFlags(flags) | MSG_NOSIGNAL, reinterpret_cast<sockaddr*>(&ss), sl));
}
long n_recvfrom(int fd, void* buf, unsigned long n, int flags, void* addr, unsigned* alen) {
    sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    const long r = recvfrom(fd, buf, n, toLinuxMsgFlags(flags), addr ? reinterpret_cast<sockaddr*>(&ss) : nullptr, addr ? &sl : nullptr);
    if (r < 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    if (addr && alen) toDarwinAddr(reinterpret_cast<sockaddr*>(&ss), sl, addr, alen);
    return r;
}
int n_shutdown(int fd, int how) { return static_cast<int>(NETCALL(shutdown(fd, how))); }

// SOL_SOCKET / IPPROTO_* options. Darwin SOL_SOCKET is 0xffff.
static bool mapOpt(int level, int opt, int* ll, int* lo) {
    if (level == 0xffff) {
        *ll = SOL_SOCKET;
        switch (opt) {
            case 0x4: *lo = SO_REUSEADDR; return true;
            case 0x8: *lo = SO_KEEPALIVE; return true;
            case 0x20: *lo = SO_BROADCAST; return true;
            case 0x80: *lo = SO_LINGER; return true;
            case 0x200: *lo = SO_REUSEPORT; return true;
            case 0x1001: *lo = SO_SNDBUF; return true;
            case 0x1002: *lo = SO_RCVBUF; return true;
            case 0x1003: *lo = SO_SNDLOWAT; return true;
            case 0x1004: *lo = SO_RCVLOWAT; return true;
            case 0x1005: *lo = SO_SNDTIMEO; return true;
            case 0x1006: *lo = SO_RCVTIMEO; return true;
            case 0x1007: *lo = SO_ERROR; return true;
            case 0x1008: *lo = SO_TYPE; return true;
            default: return false;
        }
    }
    if (level == IPPROTO_TCP) {
        *ll = IPPROTO_TCP;
        switch (opt) {
            case 1: *lo = TCP_NODELAY; return true;
            case 0x10: *lo = TCP_KEEPIDLE; return true;
            case 0x101: *lo = TCP_KEEPINTVL; return true;
            case 0x102: *lo = TCP_KEEPCNT; return true;
            default: return false;
        }
    }
    if (level == IPPROTO_IPV6) {
        *ll = IPPROTO_IPV6;
        if (opt == 27) { *lo = IPV6_V6ONLY; return true; }
        return false;
    }
    if (level == IPPROTO_IP) {
        *ll = IPPROTO_IP;
        return false;
    }
    return false;
}
int n_setsockopt(int fd, int level, int opt, const void* val, unsigned len) {
    int ll, lo;
    if (level == 0xffff && opt == 0x1022) return 0;  // SO_NOSIGPIPE: sends already use MSG_NOSIGNAL
    if (!mapOpt(level, opt, &ll, &lo)) return 0;     // unknown option: accept and ignore, like a tolerant stack
    if (ll == SOL_SOCKET && (lo == SO_SNDTIMEO || lo == SO_RCVTIMEO) && len >= 12) {
        timeval tv{};
        std::memcpy(&tv.tv_sec, val, 8);
        int32_t us = 0;
        std::memcpy(&us, static_cast<const uint8_t*>(val) + 8, 4);
        tv.tv_usec = us;
        return static_cast<int>(NETCALL(setsockopt(fd, ll, lo, &tv, sizeof(tv))));
    }
    return static_cast<int>(NETCALL(setsockopt(fd, ll, lo, val, len)));
}
int n_getsockopt(int fd, int level, int opt, void* val, unsigned* len) {
    int ll, lo;
    if (!mapOpt(level, opt, &ll, &lo)) {
        if (val && len && *len >= 4) { std::memset(val, 0, 4); *len = 4; }
        return 0;
    }
    socklen_t l = len ? *len : 0;
    if (ll == SOL_SOCKET && (lo == SO_SNDTIMEO || lo == SO_RCVTIMEO)) {
        timeval tv{};
        socklen_t tl = sizeof(tv);
        if (getsockopt(fd, ll, lo, &tv, &tl) != 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
        if (val && len && *len >= 12) {
            std::memset(val, 0, *len < 16 ? *len : 16);
            std::memcpy(val, &tv.tv_sec, 8);
            const int32_t us = static_cast<int32_t>(tv.tv_usec);
            std::memcpy(static_cast<uint8_t*>(val) + 8, &us, 4);
            *len = 16 < *len ? 16 : *len;
        }
        return 0;
    }
    const int r = getsockopt(fd, ll, lo, val, &l);
    if (r != 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    if (ll == SOL_SOCKET && lo == SO_ERROR && val && l >= 4) *static_cast<int*>(val) = netErrnoToDarwin(*static_cast<int*>(val));
    if (len) *len = l;
    return 0;
}

// ---- generic descriptor calls ----------------------------------------------------------------------------------------
int n_fcntl(int fd, int cmd, long arg) {
    if (!netIsHostFd(fd)) return 0;  // files of the in-memory file system, random devices: nothing to configure
    switch (cmd) {
        case 3: {  // F_GETFL
            const int f = fcntl(fd, F_GETFL);
            if (f < 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
            return (f & O_NONBLOCK ? 4 : 0) | (f & O_ACCMODE);
        }
        case 4: {  // F_SETFL
            int f = fcntl(fd, F_GETFL);
            if (f < 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
            f = (f & ~O_NONBLOCK) | (arg & 4 ? O_NONBLOCK : 0);
            return static_cast<int>(NETCALL(fcntl(fd, F_SETFL, f)));
        }
        case 1: return fcntl(fd, F_GETFD);
        case 2: return fcntl(fd, F_SETFD, (arg & 1) ? FD_CLOEXEC : 0);  // only FD_CLOEXEC exists (and FORTIFY aborts on anything else)
        case 0: {  // F_DUPFD
            const int n = fcntl(fd, F_DUPFD_CLOEXEC, arg < 0 || arg > 100000 ? 0 : static_cast<int>(arg));
            if (n >= 0) track(n);
            return n;
        }
        default: return 0;
    }
}
int n_ioctl(int fd, unsigned long req, void* arg) {
    if (!netIsHostFd(fd)) { g_guestErrno = 25; return -1; }  // ENOTTY
    if (req == 0x8004667e) {  // FIONBIO
        int f = fcntl(fd, F_GETFL);
        f = arg && *static_cast<int*>(arg) ? (f | O_NONBLOCK) : (f & ~O_NONBLOCK);
        return static_cast<int>(NETCALL(fcntl(fd, F_SETFL, f)));
    }
    if (req == 0x4004667f) return static_cast<int>(NETCALL(ioctl(fd, FIONREAD, arg)));
    g_guestErrno = 25;
    return -1;
}
// fcntl and ioctl are variadic: on Darwin arm64 their last argument is on the stack, not in a register. The stubs below
// (same trick as for printf) hand a pointer to the stack slots to these functions.
int ilayer_net_fcntl_va(int fd, int cmd, const uint64_t* va) { return n_fcntl(fd, cmd, static_cast<long>(va[0])); }
int ilayer_net_ioctl_va(int fd, unsigned long req, const uint64_t* va) { return n_ioctl(fd, req, reinterpret_cast<void*>(va[0])); }

int n_dup(int fd) {
    if (!netIsHostFd(fd)) { g_guestErrno = 9; return -1; }
    const int n = dup(fd);
    if (n < 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    track(n);
    return n;
}

struct DPollfd { int fd; short events; short revents; };
int n_poll(DPollfd* fds, unsigned long nfds, int timeoutMs) {
    std::vector<pollfd> v(nfds);
    int fake = 0;
    for (unsigned long i = 0; i < nfds; ++i) {
        v[i].fd = netIsHostFd(fds[i].fd) ? fds[i].fd : -1;  // not ours (files, /dev/urandom): reported ready below
        v[i].events = fds[i].events;
        v[i].revents = 0;
        if (v[i].fd < 0 && fds[i].fd >= 0) ++fake;
    }
    const int r = poll(v.data(), nfds, fake ? 0 : timeoutMs);
    if (r < 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    int ready = 0;
    for (unsigned long i = 0; i < nfds; ++i) {
        if (v[i].fd < 0 && fds[i].fd >= 0) fds[i].revents = static_cast<short>(fds[i].events & (POLLIN | POLLOUT));
        else fds[i].revents = v[i].revents;
        if (fds[i].revents) ++ready;
    }
    return ready;
}
int n_select(int nfds, void* rd, void* wr, void* ex, const void* tv) {
    // fd_set is a 1024-bit map in both systems; walk it, poll() the bits, write the answer back.
    auto bit = [](void* s, int fd) { return s && (static_cast<uint8_t*>(s)[fd / 8] >> (fd % 8)) & 1; };
    std::vector<pollfd> v;
    std::vector<int> ids;
    int fake = 0;
    for (int fd = 0; fd < nfds && fd < 1024; ++fd) {
        short ev = 0;
        if (bit(rd, fd)) ev |= POLLIN;
        if (bit(wr, fd)) ev |= POLLOUT;
        if (bit(ex, fd)) ev |= POLLPRI;
        if (!ev) continue;
        if (netIsHostFd(fd)) { v.push_back({fd, ev, 0}); ids.push_back(fd); }
        else { ++fake; v.push_back({-1, 0, 0}); ids.push_back(fd); }
    }
    int timeout = -1;
    if (tv) {
        long sec;
        int32_t usec;
        std::memcpy(&sec, tv, 8);
        std::memcpy(&usec, static_cast<const uint8_t*>(tv) + 8, 4);
        timeout = static_cast<int>(sec * 1000 + (usec + 999) / 1000);
    }
    const int r = poll(v.data(), v.size(), fake ? 0 : timeout);
    if (r < 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    int count = 0;
    uint8_t* sets[3] = {static_cast<uint8_t*>(rd), static_cast<uint8_t*>(wr), static_cast<uint8_t*>(ex)};
    std::vector<uint8_t> in[3];
    for (int k = 0; k < 3; ++k) if (sets[k]) { in[k].assign(sets[k], sets[k] + 128); std::memset(sets[k], 0, 128); }
    for (size_t i = 0; i < v.size(); ++i) {
        const int fd = ids[i];
        const bool isFake = v[i].fd < 0;
        auto wasSet = [&](int k) { return !in[k].empty() && ((in[k][fd / 8] >> (fd % 8)) & 1); };
        const short re = isFake ? (POLLIN | POLLOUT) : v[i].revents;
        if (sets[0] && wasSet(0) && (re & (POLLIN | POLLHUP | POLLERR))) { sets[0][fd / 8] |= 1 << (fd % 8); ++count; }
        if (sets[1] && wasSet(1) && (re & (POLLOUT | POLLERR))) { sets[1][fd / 8] |= 1 << (fd % 8); ++count; }
        if (sets[2] && wasSet(2) && !isFake && (re & POLLPRI)) { sets[2][fd / 8] |= 1 << (fd % 8); ++count; }
    }
    return count;
}

// ---- kqueue ---------------------------------------------------------------------------------------------------------
int n_kqueue() {
    const int fd = epoll_create1(EPOLL_CLOEXEC);
    if (fd < 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
    track(fd);
    std::lock_guard<std::mutex> lk(g_mu);
    kqs()[fd] = std::make_shared<Kq>();
    return fd;
}
int n_kevent(int kqfd, const DKevent* changes, int nchanges, DKevent* events, int nevents, const timespec* timeout) {
    auto kq = kqOf(kqfd);
    if (!kq) { g_guestErrno = 9; return -1; }
    std::vector<uint8_t> out;
    {
        std::lock_guard<std::mutex> lk(kq->mu);
        for (int i = 0; i < nchanges; ++i) {
            const int err = applyChange(kqfd, *kq, changes[i]);
            if (err || (changes[i].flags & EV_RECEIPT_)) {
                if (nevents <= 0) { if (err) { g_guestErrno = netErrnoToDarwin(err); return -1; } continue; }
                DKevent e = changes[i];
                e.flags = static_cast<uint16_t>(e.flags | EV_ERROR_);
                e.data = err ? netErrnoToDarwin(err) : 0;
                putEvent(out, e);
            }
        }
        if (!kq->pending.empty()) {  // leftovers of an earlier call
            for (auto& p : kq->pending) out.insert(out.end(), p.begin(), p.end());
            kq->pending.clear();
        }
    }
    if (nevents <= 0) return 0;
    const size_t cap = static_cast<size_t>(nevents) * sizeof(DKevent);
    if (out.size() < sizeof(DKevent)) {
        int ms = -1;
        if (timeout) ms = static_cast<int>(std::min<long long>(timeout->tv_sec * 1000ll + (timeout->tv_nsec + 999999) / 1000000, 1 << 30));
        std::vector<epoll_event> evs(static_cast<size_t>(std::max(1, nevents)));
        const int n = epoll_wait(kqfd, evs.data(), static_cast<int>(evs.size()), ms);
        if (n < 0) { g_guestErrno = netErrnoToDarwin(errno); return -1; }
        std::lock_guard<std::mutex> lk(kq->mu);
        for (int i = 0; i < n; ++i) translate(kqfd, *kq, evs[i], out);
    }
    if (out.size() > cap) {
        std::lock_guard<std::mutex> lk(kq->mu);
        kq->pending.emplace_back(out.begin() + static_cast<long>(cap), out.end());
        out.resize(cap);
    }
    if (!out.empty()) std::memcpy(events, out.data(), out.size());
    return static_cast<int>(out.size() / sizeof(DKevent));
}

// ---- name resolution --------------------------------------------------------------------------------------------------
// Darwin struct addrinfo: {flags, family, socktype, protocol, u32 addrlen, char* canonname, sockaddr* addr, next}
struct DAddrinfo {
    int ai_flags, ai_family, ai_socktype, ai_protocol;
    unsigned ai_addrlen;
    char* ai_canonname;
    void* ai_addr;
    DAddrinfo* ai_next;
};
int n_getaddrinfo(const char* node, const char* service, const DAddrinfo* hints, DAddrinfo** res) {
    addrinfo h{};
    addrinfo* hp = nullptr;
    if (hints) {
        hp = &h;
        h.ai_family = toLinuxFamily(hints->ai_family);
        h.ai_socktype = hints->ai_socktype;
        h.ai_protocol = hints->ai_protocol;
        const int f = hints->ai_flags;
        h.ai_flags = (f & 1 ? AI_PASSIVE : 0) | (f & 2 ? AI_CANONNAME : 0) | (f & 4 ? AI_NUMERICHOST : 0) | (f & 0x1000 ? AI_NUMERICSERV : 0) |
                     (f & 0x400 ? AI_ADDRCONFIG : 0) | (f & 0x800 ? AI_V4MAPPED : 0);
    }
    addrinfo* lin = nullptr;
    const int rc = getaddrinfo(node, service, hp, &lin);
    if (rc != 0) {
        switch (rc) {  // EAI_* differ too
            case EAI_AGAIN: return 2;
            case EAI_BADFLAGS: return 3;
            case EAI_FAIL: return 4;
            case EAI_FAMILY: return 5;
            case EAI_MEMORY: return 6;
            case EAI_NONAME: return 8;
            case EAI_SERVICE: return 9;
            case EAI_SOCKTYPE: return 10;
            default: return 8;
        }
    }
    DAddrinfo* head = nullptr;
    DAddrinfo** tail = &head;
    for (addrinfo* a = lin; a; a = a->ai_next) {
        auto* d = static_cast<DAddrinfo*>(std::calloc(1, sizeof(DAddrinfo)));
        d->ai_family = toDarwinFamily(a->ai_family);
        d->ai_socktype = a->ai_socktype;
        d->ai_protocol = a->ai_protocol;
        unsigned len = 0;
        uint8_t buf[128];
        len = sizeof(buf);
        toDarwinAddr(a->ai_addr, a->ai_addrlen, buf, &len);
        d->ai_addr = std::malloc(len);
        std::memcpy(d->ai_addr, buf, len);
        d->ai_addrlen = len;
        if (a->ai_canonname) d->ai_canonname = strdup(a->ai_canonname);
        *tail = d;
        tail = &d->ai_next;
    }
    freeaddrinfo(lin);
    *res = head;
    return 0;
}
void n_freeaddrinfo(DAddrinfo* a) {
    while (a) {
        DAddrinfo* n = a->ai_next;
        std::free(a->ai_addr);
        std::free(a->ai_canonname);
        std::free(a);
        a = n;
    }
}
const char* n_gai_strerror(int e) {
    switch (e) {
        case 2: return "temporary failure in name resolution";
        case 8: return "nodename nor servname provided, or not known";
        case 9: return "servname not supported for ai_socktype";
        default: return "name resolution failed";
    }
}
int n_inet_pton(int af, const char* src, void* dst) { return inet_pton(toLinuxFamily(af), src, dst); }
const char* n_inet_ntop(int af, const void* src, char* dst, unsigned size) { return inet_ntop(toLinuxFamily(af), src, dst, size); }

int n_strerror_r(int e, char* buf, unsigned long n) {  // Darwin: returns 0 and fills the buffer
    if (buf && n) std::snprintf(buf, n, "error %d", e);
    return 0;
}

int n_ccrandom(void* buf, unsigned long n) {  // CCRandomGenerateBytes: 0 = kCCSuccess
    arc4random_buf(buf, n);
    return 0;
}

}  // extern "C"

long netRead(int fd, void* buf, unsigned long n) { return NETCALL(read(fd, buf, n)); }
long netWrite(int fd, const void* buf, unsigned long n) {
    signal(SIGPIPE, SIG_IGN);
    return NETCALL(write(fd, buf, n));
}
int netClose(int fd) {
    std::shared_ptr<Kq> kq;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_fds.erase(fd);
        auto it = kqs().find(fd);
        if (it != kqs().end()) { kq = it->second; kqs().erase(it); }
    }
    if (kq) {
        std::lock_guard<std::mutex> lk(kq->mu);
        for (auto& r : kq->regs) if (r.second.aux >= 0) close(r.second.aux);
    }
    return static_cast<int>(NETCALL(close(fd)));
}

#if defined(__aarch64__)
extern "C" void ilayer_net_va_fcntl();
extern "C" void ilayer_net_va_ioctl();
__asm__(".text\n.p2align 4\n.globl ilayer_net_va_fcntl\n.type ilayer_net_va_fcntl, %function\nilayer_net_va_fcntl:\n  mov x2, sp\n  b ilayer_net_fcntl_va\n"
        ".p2align 4\n.globl ilayer_net_va_ioctl\n.type ilayer_net_va_ioctl, %function\nilayer_net_va_ioctl:\n  mov x2, sp\n  b ilayer_net_ioctl_va\n");
#endif

void registerNetShims(std::map<std::string, void*>& m) {
    auto P = [](auto* f) { return reinterpret_cast<void*>(f); };
    m["_socket"] = P(&n_socket);
    m["_socketpair"] = P(&n_socketpair);
    m["_pipe"] = P(&n_pipe);
    m["_connect"] = P(&n_connect);
    m["_bind"] = P(&n_bind);
    m["_listen"] = P(&n_listen);
    m["_accept"] = P(&n_accept);
    m["_getsockname"] = P(&n_getsockname);
    m["_getpeername"] = P(&n_getpeername);
    m["_send"] = P(&n_send);
    m["_recv"] = P(&n_recv);
    m["_sendto"] = P(&n_sendto);
    m["_recvfrom"] = P(&n_recvfrom);
    m["_shutdown"] = P(&n_shutdown);
    m["_setsockopt"] = P(&n_setsockopt);
    m["_getsockopt"] = P(&n_getsockopt);
#if defined(__aarch64__)
    m["_fcntl"] = P(&ilayer_net_va_fcntl);
    m["_ioctl"] = P(&ilayer_net_va_ioctl);
#else
    m["_fcntl"] = P(&n_fcntl);  // host tests call it like an ordinary function
    m["_ioctl"] = P(&n_ioctl);
#endif
    m["_dup"] = P(&n_dup);
    m["_poll"] = P(&n_poll);
    m["_select"] = P(&n_select);
    m["_select$DARWIN_EXTSN"] = P(&n_select);
    m["_kqueue"] = P(&n_kqueue);
    m["_kevent"] = P(&n_kevent);
    m["_getaddrinfo"] = P(&n_getaddrinfo);
    m["_freeaddrinfo"] = P(&n_freeaddrinfo);
    m["_gai_strerror"] = P(&n_gai_strerror);
    m["_inet_pton"] = P(&n_inet_pton);
    m["_inet_ntop"] = P(&n_inet_ntop);
    m["_CCRandomGenerateBytes"] = P(&n_ccrandom);
    m["_strerror_r"] = P(&n_strerror_r);
}

}  // namespace ilayer::loader
