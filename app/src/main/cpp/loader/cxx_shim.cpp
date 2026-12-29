// A small C++ runtime for guest code: operator new/delete, thread-safe static
// initialisation guards, atexit hooks and the libc++ helpers that show up first
// when a binary links against libc++.dylib. C++ exceptions are not supported:
// a throw ends the run with a clear message instead of unwinding.
#include "cxx_shim.h"

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <string>

#include "runner.h"

namespace ilayer::loader {
namespace {

void* allocOrDie(unsigned long n) {
    void* p = std::malloc(n ? n : 1);
    if (!p) guestFatal("std::bad_alloc: out of memory");
    return p;
}
void* allocAligned(unsigned long n, unsigned long align) {
    if (align < sizeof(void*)) align = sizeof(void*);
    void* p = nullptr;
    if (posix_memalign(&p, align, n ? n : 1) != 0) guestFatal("std::bad_alloc: out of memory");
    return p;
}

extern "C" {
void* cx_new(unsigned long n) { return allocOrDie(n); }
void* cx_new_nothrow(unsigned long n, const void*) { return std::malloc(n ? n : 1); }
void* cx_new_aligned(unsigned long n, unsigned long a) { return allocAligned(n, a); }
void cx_delete(void* p) { std::free(p); }
void cx_delete_sized(void* p, unsigned long) { std::free(p); }
void cx_delete_nothrow(void* p, const void*) { std::free(p); }
void cx_delete_aligned(void* p, unsigned long) { std::free(p); }
void cx_delete_sized_aligned(void* p, unsigned long, unsigned long) { std::free(p); }

// Itanium ABI guard: the first byte says "initialised". One global recursive
// lock covers initialisers that run other initialisers.
std::recursive_mutex& guardMutex() {
    static auto* m = new std::recursive_mutex;
    return *m;
}
int cx_guard_acquire(uint64_t* g) {
    guardMutex().lock();
    if (reinterpret_cast<std::atomic<uint8_t>*>(g)->load(std::memory_order_acquire) != 0) {
        guardMutex().unlock();
        return 0;
    }
    return 1;
}
void cx_guard_release(uint64_t* g) {
    reinterpret_cast<std::atomic<uint8_t>*>(g)->store(1, std::memory_order_release);
    guardMutex().unlock();
}
void cx_guard_abort(uint64_t*) { guardMutex().unlock(); }

int cx_atexit(void (*)(void*), void*, void*) { return 0; }  // exit hooks never run
void cx_finalize(void*) {}
int cx_tlv_atexit(void (*)(void*), void*) { return 0; }

[[noreturn]] void cx_pure_virtual() { guestFatal("pure virtual method called"); }
[[noreturn]] void cx_throw(void*, void*, void*) { guestFatal("a C++ exception was thrown (exceptions are not supported yet)"); }
void* cx_alloc_exception(unsigned long n) { return std::calloc(1, n + 128); }
void cx_free_exception(void* p) { std::free(p); }
[[noreturn]] void cx_unsupported_eh() { guestFatal("C++ exception handling is not supported yet"); }
[[noreturn]] void cx_terminate() { guestFatal("std::terminate() was called"); }
char* cx_demangle(const char*, char*, unsigned long*, int* status) {
    if (status) *status = -2;
    return nullptr;
}

[[noreturn]] void cx_throw_length_error(const char* m) { guestFatal(std::string("std::length_error: ") + (m ? m : "")); }
[[noreturn]] void cx_throw_out_of_range(const char* m) { guestFatal(std::string("std::out_of_range: ") + (m ? m : "")); }
[[noreturn]] void cx_throw_runtime_error(const char* m) { guestFatal(std::string("std::runtime_error: ") + (m ? m : "")); }
[[noreturn]] void cx_throw_invalid_argument(const char* m) { guestFatal(std::string("std::invalid_argument: ") + (m ? m : "")); }
[[noreturn]] void cx_throw_bad_function_call() { guestFatal("std::bad_function_call"); }

unsigned long cx_next_prime(unsigned long n) {
    if (n <= 2) return 2;
    if ((n & 1) == 0) ++n;
    for (;; n += 2) {
        bool prime = true;
        for (unsigned long d = 3; d * d <= n; d += 2)
            if (n % d == 0) { prime = false; break; }
        if (prime) return n;
    }
}
}  // extern "C"

}  // namespace

void registerCxxShims(std::map<std::string, void*>& m) {
    auto P = [](auto* f) { return reinterpret_cast<void*>(f); };
    for (const char* n : {"__Znwm", "__Znam"}) m[n] = P(&cx_new);
    for (const char* n : {"__ZnwmRKSt9nothrow_t", "__ZnamRKSt9nothrow_t"}) m[n] = P(&cx_new_nothrow);
    for (const char* n : {"__ZnwmSt11align_val_t", "__ZnamSt11align_val_t"}) m[n] = P(&cx_new_aligned);
    for (const char* n : {"__ZdlPv", "__ZdaPv"}) m[n] = P(&cx_delete);
    for (const char* n : {"__ZdlPvm", "__ZdaPvm"}) m[n] = P(&cx_delete_sized);
    for (const char* n : {"__ZdlPvRKSt9nothrow_t", "__ZdaPvRKSt9nothrow_t"}) m[n] = P(&cx_delete_nothrow);
    for (const char* n : {"__ZdlPvSt11align_val_t", "__ZdaPvSt11align_val_t"}) m[n] = P(&cx_delete_aligned);
    for (const char* n : {"__ZdlPvmSt11align_val_t", "__ZdaPvmSt11align_val_t"}) m[n] = P(&cx_delete_sized_aligned);
    m["___cxa_guard_acquire"] = P(&cx_guard_acquire);
    m["___cxa_guard_release"] = P(&cx_guard_release);
    m["___cxa_guard_abort"] = P(&cx_guard_abort);
    m["___cxa_atexit"] = P(&cx_atexit);
    m["___cxa_finalize"] = P(&cx_finalize);
    m["__tlv_atexit"] = P(&cx_tlv_atexit);
    m["___cxa_pure_virtual"] = P(&cx_pure_virtual);
    m["___cxa_deleted_virtual"] = P(&cx_pure_virtual);
    m["___cxa_throw"] = P(&cx_throw);
    m["___cxa_allocate_exception"] = P(&cx_alloc_exception);
    m["___cxa_free_exception"] = P(&cx_free_exception);
    for (const char* n : {"___cxa_begin_catch", "___cxa_end_catch", "___cxa_rethrow", "__Unwind_Resume"}) m[n] = P(&cx_unsupported_eh);
    m["__ZSt9terminatev"] = P(&cx_terminate);
    m["___cxa_demangle"] = P(&cx_demangle);
    m["__ZNSt3__120__throw_length_errorEPKc"] = P(&cx_throw_length_error);
    m["__ZNSt3__120__throw_out_of_rangeEPKc"] = P(&cx_throw_out_of_range);
    m["__ZNSt3__121__throw_runtime_errorEPKc"] = P(&cx_throw_runtime_error);
    m["__ZNSt3__122__throw_invalid_argumentEPKc"] = P(&cx_throw_invalid_argument);
    m["__ZNSt3__125__throw_bad_function_callEv"] = P(&cx_throw_bad_function_call);
    m["__ZNSt3__112__next_primeEm"] = P(&cx_next_prime);
}

}  // namespace ilayer::loader
