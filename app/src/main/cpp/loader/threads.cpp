// pthread, os_unfair_lock & co. for guest code. Darwin's pthread types are opaque blobs of a fixed size (mutex 64 bytes,
// cond 48, rwlock 200, once 16, attr 64) that start with a signature; the rest is ours. A host object is created lazily
// and its pointer is kept in the second word, which also makes statically initialised locks (all zero but the signature)
// work.
#include <pthread.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <map>
#include <string>

#include "libsystem_shim.h"
#include "runner.h"

namespace ilayer::loader {
namespace {

// Linux error numbers that differ from Darwin's.
int dar(int e) {
    switch (e) {
        case 0: return 0;
        case EAGAIN: return 35;
        case EDEADLK: return 11;
        case ETIMEDOUT: return 60;
        default: return e;  // EPERM, ESRCH, EBUSY, EINVAL, ENOMEM agree
    }
}

constexpr long kSigMutex = 0x32AAABA7, kSigMutexRecursive = 0x32AAABA2, kSigMutexErrorCheck = 0x32AAABA1;
constexpr long kSigCond = 0x3CB0B1BB, kSigRw = 0x2DA8B3B4, kSigOnce = 0x30B1BCBA, kSigAttr = 0x54484441, kSigMAttr = 0x4D415858;

template <typename T>
std::atomic<T*>& slot(void* guest) {
    return *reinterpret_cast<std::atomic<T*>*>(static_cast<char*>(guest) + 8);
}
long& sigOf(void* guest) { return *static_cast<long*>(guest); }

pthread_mutex_t* hostMutex(void* g) {
    auto& sl = slot<pthread_mutex_t>(g);
    pthread_mutex_t* p = sl.load(std::memory_order_acquire);
    if (p) return p;
    auto* n = new pthread_mutex_t;
    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    const long sig = sigOf(g);
    if (sig == kSigMutexRecursive) pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_RECURSIVE);
    else if (sig == kSigMutexErrorCheck) pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_ERRORCHECK);
    pthread_mutex_init(n, &ma);
    pthread_mutexattr_destroy(&ma);
    if (sl.compare_exchange_strong(p, n)) return n;
    pthread_mutex_destroy(n);
    delete n;
    return p;
}
pthread_cond_t* hostCond(void* g) {
    auto& sl = slot<pthread_cond_t>(g);
    pthread_cond_t* p = sl.load(std::memory_order_acquire);
    if (p) return p;
    auto* n = new pthread_cond_t;
    pthread_cond_init(n, nullptr);
    if (sl.compare_exchange_strong(p, n)) return n;
    pthread_cond_destroy(n);
    delete n;
    return p;
}
pthread_rwlock_t* hostRw(void* g) {
    auto& sl = slot<pthread_rwlock_t>(g);
    pthread_rwlock_t* p = sl.load(std::memory_order_acquire);
    if (p) return p;
    auto* n = new pthread_rwlock_t;
    pthread_rwlock_init(n, nullptr);
    if (sl.compare_exchange_strong(p, n)) return n;
    pthread_rwlock_destroy(n);
    delete n;
    return p;
}

extern "C" {

// ---- attributes -------------------------------------------------------------------------------------------------
struct GAttr { long sig; unsigned long stack; long detach; };
int t_attr_init(void* a) { auto* g = static_cast<GAttr*>(a); g->sig = kSigAttr; g->stack = 512 << 10; g->detach = 1; return 0; }
int t_ok() { return 0; }
int t_attr_setstacksize(void* a, unsigned long n) { if (n < 16384) return 22; static_cast<GAttr*>(a)->stack = n; return 0; }
int t_attr_getstacksize(void* a, unsigned long* n) { *n = static_cast<GAttr*>(a)->stack; return 0; }
int t_attr_setdetachstate(void* a, int d) { static_cast<GAttr*>(a)->detach = d; return 0; }
int t_attr_getdetachstate(void* a, int* d) { *d = static_cast<int>(static_cast<GAttr*>(a)->detach); return 0; }

// ---- threads ----------------------------------------------------------------------------------------------------
int t_create(unsigned long* th, const void* attr, void* (*start)(void*), void* arg) {
    unsigned long stack = 512 << 10;
    bool detached = false;
    if (attr && sigOf(const_cast<void*>(attr)) == kSigAttr) {
        stack = static_cast<const GAttr*>(attr)->stack;
        detached = static_cast<const GAttr*>(attr)->detach == 2;
    }
    unsigned long h = 0;
    const int rc = guestThreadCreate(start, arg, stack, detached, &h);
    if (rc == 0 && th) *th = h;
    return rc;
}
unsigned long t_self() { return static_cast<unsigned long>(pthread_self()); }
int t_equal(unsigned long a, unsigned long b) { return a == b; }
int t_join(unsigned long th, void** ret) { return dar(pthread_join(static_cast<pthread_t>(th), ret)); }
int t_detach(unsigned long th) { return dar(pthread_detach(static_cast<pthread_t>(th))); }
void t_exit(void* r) { guestThreadExit(r); }
int t_setname(const char*) { return 0; }
int t_getname(unsigned long, char* buf, unsigned long n) { if (buf && n) buf[0] = 0; return 0; }
int t_threadid(unsigned long th, unsigned long long* out) {
    if (out) *out = th == 0 || th == static_cast<unsigned long>(pthread_self()) ? static_cast<unsigned long long>(syscall(SYS_gettid)) : th;
    return 0;
}
int t_main_np() { return guestIsMainThread() ? 1 : 0; }
void* t_stackaddr(unsigned long th) {
    pthread_attr_t at;
    void* lo = nullptr;
    size_t sz = 0;
    if (pthread_getattr_np(static_cast<pthread_t>(th ? th : pthread_self()), &at) != 0) return nullptr;
    pthread_attr_getstack(&at, &lo, &sz);
    pthread_attr_destroy(&at);
    return static_cast<char*>(lo) + sz;  // Darwin reports the top of the stack
}
unsigned long t_stacksize(unsigned long th) {
    pthread_attr_t at;
    void* lo = nullptr;
    size_t sz = 0;
    if (pthread_getattr_np(static_cast<pthread_t>(th ? th : pthread_self()), &at) != 0) return 0;
    pthread_attr_getstack(&at, &lo, &sz);
    pthread_attr_destroy(&at);
    return sz;
}
int t_yield() { return sched_yield(); }

// ---- mutexes ----------------------------------------------------------------------------------------------------
int t_mattr_init(void* a) { sigOf(a) = kSigMAttr; *reinterpret_cast<int*>(static_cast<char*>(a) + 8) = 0; return 0; }
int t_mattr_settype(void* a, int t) { if (t < 0 || t > 3) return 22; *reinterpret_cast<int*>(static_cast<char*>(a) + 8) = t; return 0; }
int t_mattr_gettype(void* a, int* t) { *t = *reinterpret_cast<int*>(static_cast<char*>(a) + 8); return 0; }
int t_mutex_init(void* m, const void* attr) {
    int type = 0;
    if (attr && sigOf(const_cast<void*>(attr)) == kSigMAttr) type = *reinterpret_cast<const int*>(static_cast<const char*>(attr) + 8);
    sigOf(m) = type == 2 ? kSigMutexRecursive : type == 1 ? kSigMutexErrorCheck : kSigMutex;
    slot<pthread_mutex_t>(m).store(nullptr);
    return 0;
}
int t_mutex_destroy(void* m) {
    auto* p = slot<pthread_mutex_t>(m).exchange(nullptr);
    if (p) { pthread_mutex_destroy(p); delete p; }
    return 0;
}
int t_mutex_lock(void* m) { return dar(pthread_mutex_lock(hostMutex(m))); }
int t_mutex_trylock(void* m) { return dar(pthread_mutex_trylock(hostMutex(m))); }
int t_mutex_unlock(void* m) { return dar(pthread_mutex_unlock(hostMutex(m))); }

// ---- condition variables ----------------------------------------------------------------------------------------
int t_cond_init(void* c, const void*) { sigOf(c) = kSigCond; slot<pthread_cond_t>(c).store(nullptr); return 0; }
int t_cond_destroy(void* c) {
    auto* p = slot<pthread_cond_t>(c).exchange(nullptr);
    if (p) { pthread_cond_destroy(p); delete p; }
    return 0;
}
int t_cond_signal(void* c) { return dar(pthread_cond_signal(hostCond(c))); }
int t_cond_broadcast(void* c) { return dar(pthread_cond_broadcast(hostCond(c))); }
int t_cond_wait(void* c, void* m) { return dar(pthread_cond_wait(hostCond(c), hostMutex(m))); }
int t_cond_timedwait(void* c, void* m, const timespec* abs) { return dar(pthread_cond_timedwait(hostCond(c), hostMutex(m), abs)); }
int t_cond_timedwait_rel(void* c, void* m, const timespec* rel) {
    timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    t.tv_sec += rel->tv_sec;
    t.tv_nsec += rel->tv_nsec;
    if (t.tv_nsec >= 1000000000L) { t.tv_sec += 1; t.tv_nsec -= 1000000000L; }
    return dar(pthread_cond_timedwait(hostCond(c), hostMutex(m), &t));
}

// ---- rwlocks ----------------------------------------------------------------------------------------------------
int t_rw_init(void* l, const void*) { sigOf(l) = kSigRw; slot<pthread_rwlock_t>(l).store(nullptr); return 0; }
int t_rw_destroy(void* l) {
    auto* p = slot<pthread_rwlock_t>(l).exchange(nullptr);
    if (p) { pthread_rwlock_destroy(p); delete p; }
    return 0;
}
int t_rw_rdlock(void* l) { return dar(pthread_rwlock_rdlock(hostRw(l))); }
int t_rw_wrlock(void* l) { return dar(pthread_rwlock_wrlock(hostRw(l))); }
int t_rw_tryrd(void* l) { return dar(pthread_rwlock_tryrdlock(hostRw(l))); }
int t_rw_trywr(void* l) { return dar(pthread_rwlock_trywrlock(hostRw(l))); }
int t_rw_unlock(void* l) { return dar(pthread_rwlock_unlock(hostRw(l))); }

// ---- once -------------------------------------------------------------------------------------------------------
int t_once(void* once, void (*fn)()) {
    auto& st = *reinterpret_cast<std::atomic<int>*>(static_cast<char*>(once) + 8);
    int s = st.load(std::memory_order_acquire);
    if (s == 2) return 0;
    int expect = 0;
    if (st.compare_exchange_strong(expect, 1)) {
        fn();
        st.store(2, std::memory_order_release);
        return 0;
    }
    while (st.load(std::memory_order_acquire) != 2) sched_yield();
    return 0;
}

// ---- thread specific data ---------------------------------------------------------------------------------------
int t_key_create(unsigned long* key, void (*dtor)(void*)) {
    pthread_key_t k;
    const int rc = pthread_key_create(&k, dtor);
    if (rc == 0) *key = k;
    return dar(rc);
}
int t_key_delete(unsigned long key) { return dar(pthread_key_delete(static_cast<pthread_key_t>(key))); }
void* t_getspecific(unsigned long key) { return pthread_getspecific(static_cast<pthread_key_t>(key)); }
int t_setspecific(unsigned long key, const void* v) { return dar(pthread_setspecific(static_cast<pthread_key_t>(key), v)); }

// ---- os_unfair_lock / OSSpinLock (a 32-bit word, 0 = free) --------------------------------------------------------
void t_ul_lock(void* l) {
    auto* a = static_cast<std::atomic<uint32_t>*>(l);
    for (int spin = 0;; ++spin) {
        uint32_t z = 0;
        if (a->compare_exchange_weak(z, 1, std::memory_order_acquire)) return;
        if (spin < 64) sched_yield();
        else usleep(50);
    }
}
int t_ul_trylock(void* l) {
    uint32_t z = 0;
    return static_cast<std::atomic<uint32_t>*>(l)->compare_exchange_strong(z, 1, std::memory_order_acquire) ? 1 : 0;
}
void t_ul_unlock(void* l) { static_cast<std::atomic<uint32_t>*>(l)->store(0, std::memory_order_release); }
int t_spin_trylock(void* l) { return t_ul_trylock(l); }  // OSSpinLockTry: true when the lock was taken
void t_noop(void*) {}

}  // extern "C"

}  // namespace

void registerThreadShims(std::map<std::string, void*>& m) {
    auto P = [](auto* f) { return reinterpret_cast<void*>(f); };
    m["_pthread_attr_init"] = P(&t_attr_init);
    m["_pthread_attr_destroy"] = P(&t_ok);
    m["_pthread_attr_setstacksize"] = P(&t_attr_setstacksize);
    m["_pthread_attr_getstacksize"] = P(&t_attr_getstacksize);
    m["_pthread_attr_setdetachstate"] = P(&t_attr_setdetachstate);
    m["_pthread_attr_getdetachstate"] = P(&t_attr_getdetachstate);
    for (const char* n : {"_pthread_attr_setschedparam", "_pthread_attr_setschedpolicy", "_pthread_attr_setinheritsched", "_pthread_attr_setguardsize",
                          "_pthread_attr_setscope", "_pthread_attr_set_qos_class_np", "_pthread_set_qos_class_self_np", "_pthread_setschedparam",
                          "_pthread_atfork", "_pthread_mutexattr_setpshared", "_pthread_mutexattr_setprotocol", "_pthread_mutexattr_destroy",
                          "_pthread_condattr_init", "_pthread_condattr_destroy", "_pthread_condattr_setpshared", "_pthread_sigmask", "_pthread_kill",
                          "_pthread_rwlockattr_init", "_pthread_rwlockattr_destroy"})
        m[n] = P(&t_ok);
    m["_pthread_create"] = P(&t_create);
    m["_pthread_self"] = P(&t_self);
    m["_pthread_equal"] = P(&t_equal);
    m["_pthread_join"] = P(&t_join);
    m["_pthread_detach"] = P(&t_detach);
    m["_pthread_exit"] = P(&t_exit);
    m["_pthread_setname_np"] = P(&t_setname);
    m["_pthread_getname_np"] = P(&t_getname);
    m["_pthread_threadid_np"] = P(&t_threadid);
    m["_pthread_main_np"] = P(&t_main_np);
    m["_pthread_get_stackaddr_np"] = P(&t_stackaddr);
    m["_pthread_get_stacksize_np"] = P(&t_stacksize);
    m["_sched_yield"] = P(&t_yield);
    m["_pthread_mutexattr_init"] = P(&t_mattr_init);
    m["_pthread_mutexattr_settype"] = P(&t_mattr_settype);
    m["_pthread_mutexattr_gettype"] = P(&t_mattr_gettype);
    m["_pthread_mutex_init"] = P(&t_mutex_init);
    m["_pthread_mutex_destroy"] = P(&t_mutex_destroy);
    m["_pthread_mutex_lock"] = P(&t_mutex_lock);
    m["_pthread_mutex_trylock"] = P(&t_mutex_trylock);
    m["_pthread_mutex_unlock"] = P(&t_mutex_unlock);
    m["_pthread_cond_init"] = P(&t_cond_init);
    m["_pthread_cond_destroy"] = P(&t_cond_destroy);
    m["_pthread_cond_signal"] = P(&t_cond_signal);
    m["_pthread_cond_broadcast"] = P(&t_cond_broadcast);
    m["_pthread_cond_wait"] = P(&t_cond_wait);
    m["_pthread_cond_timedwait"] = P(&t_cond_timedwait);
    m["_pthread_cond_timedwait_relative_np"] = P(&t_cond_timedwait_rel);
    m["_pthread_rwlock_init"] = P(&t_rw_init);
    m["_pthread_rwlock_destroy"] = P(&t_rw_destroy);
    m["_pthread_rwlock_rdlock"] = P(&t_rw_rdlock);
    m["_pthread_rwlock_wrlock"] = P(&t_rw_wrlock);
    m["_pthread_rwlock_tryrdlock"] = P(&t_rw_tryrd);
    m["_pthread_rwlock_trywrlock"] = P(&t_rw_trywr);
    m["_pthread_rwlock_unlock"] = P(&t_rw_unlock);
    m["_pthread_once"] = P(&t_once);
    m["_pthread_key_create"] = P(&t_key_create);
    m["_pthread_key_delete"] = P(&t_key_delete);
    m["_pthread_getspecific"] = P(&t_getspecific);
    m["_pthread_setspecific"] = P(&t_setspecific);
    m["_os_unfair_lock_lock"] = P(&t_ul_lock);
    m["_os_unfair_lock_lock_with_options"] = P(&t_ul_lock);
    m["_os_unfair_lock_trylock"] = P(&t_ul_trylock);
    m["_os_unfair_lock_unlock"] = P(&t_ul_unlock);
    m["_os_unfair_lock_assert_owner"] = P(&t_noop);
    m["_os_unfair_lock_assert_not_owner"] = P(&t_noop);
    m["_OSSpinLockLock"] = P(&t_ul_lock);
    m["_OSSpinLockUnlock"] = P(&t_ul_unlock);
    m["_OSSpinLockTry"] = P(&t_spin_trylock);
}

}  // namespace ilayer::loader
