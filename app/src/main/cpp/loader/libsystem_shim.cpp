#include "libsystem_shim.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <ctime>
#include <string>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <cstring>
#include <map>
#include <set>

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


// Functions whose signature and behaviour are the same in bionic and on Darwin arm64 (no variadics, no
// platform-specific structs or flag values): the guest calls the host's own implementation.
const char* const kPassthrough[] = {
    "memcmp", "memchr", "strncpy", "strcpy", "strcat", "strncat", "strchr", "strrchr", "strstr", "strdup", "strnlen", "strcasecmp",
    "strncasecmp", "strspn", "strcspn", "strpbrk", "strtol", "strtoul", "strtoll", "strtoull", "strtod", "strtof", "atoi", "atol",
    "atoll", "atof", "abs", "labs", "llabs", "qsort", "bsearch", "tolower", "toupper", "isalpha", "isdigit", "isalnum", "isspace",
    "isupper", "islower", "isxdigit", "isprint", "ispunct", "usleep", "sleep", "nanosleep", "arc4random", "arc4random_buf",
    "arc4random_uniform", "rand", "srand", "random", "srandom", "time", "sqrt", "sqrtf", "pow", "powf", "floor", "floorf", "ceil",
    "ceilf", "fabs", "fabsf", "fmod", "fmodf", "round", "roundf", "sin", "sinf", "cos", "cosf", "tan", "atan", "atan2", "atan2f",
    "exp", "log", "log10", "log2", "htons", "htonl", "ntohs", "ntohl", "getenv", "setenv", "unsetenv", "getpagesize", "strerror", "getuid", "geteuid", "getgid", "getegid", "fmin", "fmax", "fminf", "fmaxf", "sched_yield", "gmtime", "gmtime_r", "localtime", "localtime_r", "mktime", "timegm", "strftime", "difftime", "clock", "inet_addr", "inet_aton", "inet_ntoa",
};


// System calls and stdio we cannot honour (Darwin structs and flag values differ, or there is no such resource):
// they fail the way the real call would, instead of "succeeding" with 0.
int g_guestErrno = 0;
extern "C" {
// Entropy: OpenSSL seeds itself by reading /dev/urandom (open, fstat, select, read, close). Only that device is
// reachable from the guest; every other path fails.
std::mutex g_fdMu;
std::set<int> g_randFds;
int shim_open(const char* path, int, ...) {
    if (!path || (std::strcmp(path, "/dev/urandom") != 0 && std::strcmp(path, "/dev/random") != 0)) return -1;
    const int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        std::lock_guard<std::mutex> lk(g_fdMu);
        g_randFds.insert(fd);
    }
    return fd;
}
bool isRandFd(int fd) {
    std::lock_guard<std::mutex> lk(g_fdMu);
    return g_randFds.count(fd) != 0;
}
long shim_read(int fd, void* buf, unsigned long n) { return isRandFd(fd) ? static_cast<long>(::read(fd, buf, n)) : -1; }
int shim_fstat(int fd, void* st) {
    if (!isRandFd(fd)) return -1;
    std::memset(st, 0, 144);  // sizeof(struct stat) on Darwin arm64
    return 0;
}
int shim_stat(const char* path, void* st) {
    if (!path || std::strcmp(path, "/dev/urandom") != 0) return -1;
    std::memset(st, 0, 144);
    return 0;
}
int shim_select(int, void*, void*, void*, void*) { return 1; }  // the only descriptor that can be waited on is always readable
int shim_close(int fd) {
    std::lock_guard<std::mutex> lk(g_fdMu);
    if (g_randFds.erase(fd)) ::close(fd);
    return 0;
}
struct DarwinTimeval { long sec; int usec; };
int shim_gettimeofday(void* tv, void*) {
    if (!tv) return 0;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    DarwinTimeval* d = static_cast<DarwinTimeval*>(tv);
    d->sec = ts.tv_sec;
    d->usec = static_cast<int>(ts.tv_nsec / 1000);
    return 0;
}
void shim_memset_pattern16(void* b, const void* pat, unsigned long len) {
    unsigned char* p = static_cast<unsigned char*>(b);
    for (unsigned long i = 0; i < len; ++i) p[i] = static_cast<const unsigned char*>(pat)[i % 16];
}
void shim_perror(const char* msg) {
    const std::string t = std::string(msg ? msg : "") + (msg && *msg ? ": " : "") + "error\n";
    guestWrite(2, t.data(), t.size());
}
void shim_bzero(void* p, unsigned long n) { std::memset(p, 0, n); }

// dispatch semaphores
struct GuestSem {
    std::mutex mu;
    std::condition_variable cv;
    long value;
};
void* shim_sem_create(long v) {
    if (v < 0) return nullptr;
    GuestSem* s = new GuestSem;
    s->value = v;
    return s;
}
long shim_sem_signal(void* h) {
    GuestSem* s = static_cast<GuestSem*>(h);
    if (!s) return 0;
    {
        std::lock_guard<std::mutex> lk(s->mu);
        ++s->value;
    }
    s->cv.notify_one();
    return 0;
}
long shim_sem_wait(void* h, unsigned long long when) {
    GuestSem* s = static_cast<GuestSem*>(h);
    if (!s) return 1;
    std::unique_lock<std::mutex> lk(s->mu);
    auto ready = [&] { return s->value > 0; };
    if (when == ~0ull) s->cv.wait(lk, ready);
    else if (!s->cv.wait_for(lk, std::chrono::milliseconds(when == 0 ? 0 : 2000), ready)) return 1;  // DISPATCH_TIME_NOW or a deadline
    --s->value;
    return 0;
}
void shim_sem_release(void*) {}
long shim_fail() { g_guestErrno = 1; return -1; }
long shim_zero() { return 0; }
long shim_one() { return 1; }
int* shim_error_loc() { return &g_guestErrno; }
}

// Darwin's ctype is table driven: isalpha() & co. read __DefaultRuneLocale.__runetype[c] or call ___maskrune(c, mask).
unsigned int runeMask(int c) {
    if (c < 0 || c > 127) return 0;
    unsigned int m = 0;
    const bool up = c >= 'A' && c <= 'Z', lo = c >= 'a' && c <= 'z', dg = c >= '0' && c <= '9';
    if (up || lo) m |= 0x100;                       // alpha
    if (c < 32 || c == 127) m |= 0x200;             // cntrl
    if (dg) m |= 0x400;                             // digit
    if (c > 32 && c < 127) m |= 0x800;              // graph
    if (lo) m |= 0x1000;                            // lower
    if (c >= 32 && c < 127) m |= 0x40000;           // print
    if (c > 32 && c < 127 && !up && !lo && !dg) m |= 0x2000;  // punct
    if (c == ' ' || (c >= 9 && c <= 13)) m |= 0x4000;         // space
    if (up) m |= 0x8000;                            // upper
    if (dg || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) m |= 0x10000;  // xdigit
    if (c == ' ' || c == '\t') m |= 0x20000;        // blank
    if (dg) m |= 0x400 | 0x0;                       // (digit also carries its value in the low byte on Darwin; not needed here)
    return m;
}
extern "C" int shim_maskrune(int c, unsigned long mask) { return static_cast<int>(runeMask(c) & mask); }
void* runeLocaleTable() {
    static unsigned char block[4200];
    static bool built = false;
    if (!built) {
        built = true;
        std::memcpy(block, "RuneMagA", 8);
        std::memcpy(block + 8, "NONE", 4);
        for (int c = 0; c < 256; ++c) {
            const unsigned int m = runeMask(c);
            std::memcpy(block + 60 + 4 * c, &m, 4);
            const int lower = (c >= 'A' && c <= 'Z') ? c + 32 : c, upper = (c >= 'a' && c <= 'z') ? c - 32 : c;
            std::memcpy(block + 60 + 1024 + 4 * c, &lower, 4);
            std::memcpy(block + 60 + 2048 + 4 * c, &upper, 4);
        }
    }
    return block;
}
extern "C" {
void* shim_memcpy_chk(void* d, const void* s, unsigned long n, unsigned long) { return std::memcpy(d, s, n); }
void* shim_memmove_chk(void* d, const void* s, unsigned long n, unsigned long) { return std::memmove(d, s, n); }
void* shim_memset_chk(void* d, int c, unsigned long n, unsigned long) { return std::memset(d, c, n); }
char* shim_strcpy_chk(char* d, const char* s, unsigned long) { return std::strcpy(d, s); }
char* shim_strcat_chk(char* d, const char* s, unsigned long) { return std::strcat(d, s); }
char* shim_strncpy_chk(char* d, const char* s, unsigned long n, unsigned long) { return std::strncpy(d, s, n); }
char* shim_strncat_chk(char* d, const char* s, unsigned long n, unsigned long) { return std::strncat(d, s, n); }
int shim_tolower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
int shim_toupper(int c) { return c >= 'a' && c <= 'z' ? c - 32 : c; }
}
}  // namespace

uintptr_t g_tlvInit = 0;
size_t g_tlvInitSize = 0, g_tlvTotal = 0;
uint8_t* g_tlvBlock = nullptr;
struct TlvDesc { void* (*thunk)(TlvDesc*); uint64_t key; uint64_t offset; };
static void* shim_tlv_get_addr(TlvDesc* d) {
    if (!g_tlvBlock) {
        g_tlvBlock = static_cast<uint8_t*>(std::calloc(1, (g_tlvTotal ? g_tlvTotal : 0) + 4096));
        if (g_tlvInit && g_tlvInitSize) std::memcpy(g_tlvBlock, reinterpret_cast<void*>(g_tlvInit), g_tlvInitSize);
    }
    return g_tlvBlock + d->offset;
}

void* LibSystemShim::resolve(const std::string& library, const std::string& symbol) {
    // Only the libSystem family (or a flat lookup) is shimmed.
    if (!library.empty() && library.rfind("/usr/lib/libSystem", 0) != 0 && library.rfind("/usr/lib/system/", 0) != 0) return nullptr;
    const auto it = table().find(symbol);
    if (it != table().end()) return it->second;
    static const std::map<std::string, void*> chk = {
        {"___memcpy_chk", reinterpret_cast<void*>(&shim_memcpy_chk)},   {"___memmove_chk", reinterpret_cast<void*>(&shim_memmove_chk)},
        {"___memset_chk", reinterpret_cast<void*>(&shim_memset_chk)},   {"___strcpy_chk", reinterpret_cast<void*>(&shim_strcpy_chk)},
        {"___strcat_chk", reinterpret_cast<void*>(&shim_strcat_chk)},   {"___strncpy_chk", reinterpret_cast<void*>(&shim_strncpy_chk)},
        {"___strncat_chk", reinterpret_cast<void*>(&shim_strncat_chk)}, {"___tolower", reinterpret_cast<void*>(&shim_tolower)},
        {"___toupper", reinterpret_cast<void*>(&shim_toupper)},
    };
    if (auto c = chk.find(symbol); c != chk.end()) return c->second;
    static const std::map<std::string, void*> fails = [] {
        std::map<std::string, void*> m;
        for (const char* n : {"_open", "_fstat", "_lstat", "_stat", "_read", "_select", "_socket", "_connect", "_bind", "_listen", "_accept",
                              "_send", "_recv", "_sendto", "_recvfrom", "_setsockopt", "_getsockopt", "_fcntl", "_ioctl", "_poll", "_pipe",
                              "_mkdir", "_unlink", "_rename", "_getaddrinfo", "_getsockname", "_shutdown", "_access", "_fstat$INODE64",
                              "_stat$INODE64", "_lstat$INODE64"})
            m[n] = reinterpret_cast<void*>(&shim_fail);
        for (const char* n : {"_close", "_fclose", "_ferror", "_fflush", "_fopen", "_fread", "_fwrite", "_fgets", "_fputs", "_gethostbyname", "_freeaddrinfo"})
            m[n] = reinterpret_cast<void*>(&shim_zero);
        m["_feof"] = reinterpret_cast<void*>(&shim_one);
        m["___maskrune"] = reinterpret_cast<void*>(&shim_maskrune);
        m["__DefaultRuneLocale"] = runeLocaleTable();
        for (const char* n : {"_fputc", "_fseek", "_ftell", "_fileno", "_putc", "_fgetc", "_getc"}) m[n] = reinterpret_cast<void*>(&shim_fail);
        m["_ftime"] = reinterpret_cast<void*>(&shim_zero);
        m["_open"] = reinterpret_cast<void*>(&shim_open);
        m["_read"] = reinterpret_cast<void*>(&shim_read);
        m["_fstat"] = reinterpret_cast<void*>(&shim_fstat);
        m["_fstat$INODE64"] = reinterpret_cast<void*>(&shim_fstat);
        m["_stat"] = reinterpret_cast<void*>(&shim_stat);
        m["_stat$INODE64"] = reinterpret_cast<void*>(&shim_stat);
        m["_select"] = reinterpret_cast<void*>(&shim_select);
        m["_close"] = reinterpret_cast<void*>(&shim_close);
        m["_gettimeofday"] = reinterpret_cast<void*>(&shim_gettimeofday);
        m["_memset_pattern16"] = reinterpret_cast<void*>(&shim_memset_pattern16);
        m["_perror"] = reinterpret_cast<void*>(&shim_perror);
        m["__tlv_bootstrap"] = reinterpret_cast<void*>(&shim_tlv_get_addr);
        m["_bzero"] = reinterpret_cast<void*>(&shim_bzero);
        m["_dispatch_semaphore_create"] = reinterpret_cast<void*>(&shim_sem_create);
        m["_dispatch_semaphore_signal"] = reinterpret_cast<void*>(&shim_sem_signal);
        m["_dispatch_semaphore_wait"] = reinterpret_cast<void*>(&shim_sem_wait);
        m["___error"] = reinterpret_cast<void*>(&shim_error_loc);
        return m;
    }();
    if (auto f = fails.find(symbol); f != fails.end()) return f->second;
    if (symbol.size() > 1 && symbol[0] == '_')
        for (const char* name : kPassthrough)
            if (symbol.compare(1, std::string::npos, name) == 0) return dlsym(RTLD_DEFAULT, name);
    return nullptr;
}

std::vector<std::string> LibSystemShim::providedSymbols() {
    std::vector<std::string> v;
    for (const auto& kv : table()) v.push_back(kv.first);
    return v;
}

}  // namespace ilayer::loader
