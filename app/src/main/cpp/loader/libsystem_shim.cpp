#include "libsystem_shim.h"

#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <map>

#include "runner.h"

namespace ilayer::loader {

namespace {

extern "C" {

int shim_puts(const char* s) {
    const size_t n = s ? std::strlen(s) : 0;
    guestWrite(1, s, n);
    guestWrite(1, "\n", 1);
    return 1;
}

long shim_write(int fd, const void* buf, unsigned long n) {
    if (fd != 1 && fd != 2) return -1;
    guestWrite(fd, buf, n);
    return static_cast<long>(n);
}

void shim_exit(int code) { guestExit(code); }
void shim_abort() { guestFatal("the program called abort()"); }
void shim_stack_chk_fail() { guestFatal("stack smashing detected (__stack_chk_fail)"); }
void shim_stub_binder() { guestFatal("dyld_stub_binder was called: a lazy binding was not resolved at load time"); }

void* shim_malloc(unsigned long n) { return std::malloc(n); }
void* shim_calloc(unsigned long a, unsigned long b) { return std::calloc(a, b); }
void* shim_realloc(void* p, unsigned long n) { return std::realloc(p, n); }
void shim_free(void* p) { std::free(p); }
unsigned long shim_strlen(const char* s) { return std::strlen(s); }
int shim_strcmp(const char* a, const char* b) { return std::strcmp(a, b); }
int shim_strncmp(const char* a, const char* b, unsigned long n) { return std::strncmp(a, b, n); }
void* shim_memcpy(void* d, const void* s, unsigned long n) { return std::memcpy(d, s, n); }
void* shim_memmove(void* d, const void* s, unsigned long n) { return std::memmove(d, s, n); }
void* shim_memset(void* d, int c, unsigned long n) { return std::memset(d, c, n); }
int shim_getpid() { return static_cast<int>(getpid()); }

}  // extern "C"

uint64_t g_stackGuard = 0x2f1c9d5b7a3e8c40ull;  // ___stack_chk_guard (data symbol)

const std::map<std::string, void*>& table() {
    static const std::map<std::string, void*> t = {
        {"_puts", reinterpret_cast<void*>(&shim_puts)},
        {"_write", reinterpret_cast<void*>(&shim_write)},
        {"_exit", reinterpret_cast<void*>(&shim_exit)},
        {"__exit", reinterpret_cast<void*>(&shim_exit)},
        {"_abort", reinterpret_cast<void*>(&shim_abort)},
        {"___stack_chk_fail", reinterpret_cast<void*>(&shim_stack_chk_fail)},
        {"___stack_chk_guard", &g_stackGuard},
        {"dyld_stub_binder", reinterpret_cast<void*>(&shim_stub_binder)},
        {"_malloc", reinterpret_cast<void*>(&shim_malloc)},
        {"_calloc", reinterpret_cast<void*>(&shim_calloc)},
        {"_realloc", reinterpret_cast<void*>(&shim_realloc)},
        {"_free", reinterpret_cast<void*>(&shim_free)},
        {"_strlen", reinterpret_cast<void*>(&shim_strlen)},
        {"_strcmp", reinterpret_cast<void*>(&shim_strcmp)},
        {"_strncmp", reinterpret_cast<void*>(&shim_strncmp)},
        {"_memcpy", reinterpret_cast<void*>(&shim_memcpy)},
        {"_memmove", reinterpret_cast<void*>(&shim_memmove)},
        {"_memset", reinterpret_cast<void*>(&shim_memset)},
        {"_getpid", reinterpret_cast<void*>(&shim_getpid)},
    };
    return t;
}

}  // namespace

void* LibSystemShim::resolve(const std::string& library, const std::string& symbol) {
    // Only the libSystem family (or a flat lookup) is shimmed.
    if (!library.empty() && library.rfind("/usr/lib/libSystem", 0) != 0 && library.rfind("/usr/lib/system/", 0) != 0) return nullptr;
    const auto it = table().find(symbol);
    return it == table().end() ? nullptr : it->second;
}

std::vector<std::string> LibSystemShim::providedSymbols() {
    std::vector<std::string> v;
    for (const auto& kv : table()) v.push_back(kv.first);
    return v;
}

}  // namespace ilayer::loader
