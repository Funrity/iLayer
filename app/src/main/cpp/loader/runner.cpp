#include "runner.h"

#include <cstdlib>
#include <atomic>
#include <mutex>

#if defined(__aarch64__) && (defined(__linux__) || defined(__ANDROID__))
#include <pthread.h>
#include <unistd.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>

#include <cstdio>
#include <cstring>
#define ILAYER_CAN_EXECUTE 1
#else
#define ILAYER_CAN_EXECUTE 0
#endif

namespace ilayer::loader {

namespace {

// A describeAddress() result that names a place in some image (as opposed to a trap or a data slot).
bool isCodeLoc(const std::string& d) { return !d.empty() && d.rfind("unresolved import", 0) != 0 && d.rfind("data import", 0) != 0; }
std::atomic<bool> g_interactive{false};
std::atomic<bool> g_lenient{false};
std::atomic<int> g_watchdogSec{30};
}
void setGuestInteractive(bool on) { g_interactive.store(on); }
bool guestInteractive() { return g_interactive.load(); }
void setWatchdogSeconds(int s) { g_watchdogSec.store(s < 1 ? 1 : s); }
void setLenientMissingCalls(bool on) { g_lenient.store(on); }

#if ILAYER_CAN_EXECUTE

extern "C" void* ilayer_lenient_placeholder();  // objc/objc_runtime.cpp

namespace {

struct GuestCtx {
    sigjmp_buf jb;
    LoadedImage* image = nullptr;
    int exitCode = 0;
    bool exited = false;
    bool crashed = false;
    std::string crash;
    std::string output;
    std::vector<std::string> args;
    std::vector<std::string> missing;  // unresolved imports called in lenient mode (name -> count in `missingCounts`)
    std::vector<int> missingCounts;
    int lenientCalls = 0;
    uintptr_t stackLo = 0, stackHi = 0;
    bool probe = false;  // the watchdog interrupted a program that did not finish
    bool done = false;
    GuestCtx* parent = nullptr;       // set on the context of a thread started with pthread_create
    std::atomic<int> interrupt{0};    // root only: 1 = a thread called exit(), 2 = a thread failed
    pthread_t rootThread{};           // root only
    void* retval = nullptr;           // pthread_exit value
};

std::mutex g_rootMu;  // guards the shared result fields of the root context
std::atomic<int> g_live{0};
GuestCtx* rootOf(GuestCtx* c) { return c->parent ? c->parent : c; }

// Ends the whole run from a thread other than the one that runs main(): the main guest thread is interrupted and unwinds.
void failRoot(GuestCtx* root, int kind) {
    root->interrupt.store(kind);
    pthread_kill(root->rootThread, SIGTRAP);
}

thread_local GuestCtx* tl_ctx = nullptr;


struct sigaction g_old[32];
const int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};

void onSignal(int sig, siginfo_t* info, void* ucv) {
    GuestCtx* ctx = tl_ctx;
    if (!ctx) {  // not a guest fault: hand it to whoever was installed before us
        const struct sigaction& old = g_old[sig];
        if ((old.sa_flags & SA_SIGINFO) && old.sa_sigaction) {
            old.sa_sigaction(sig, info, ucv);
            return;
        }
        if (old.sa_handler != SIG_DFL && old.sa_handler != SIG_IGN && old.sa_handler) {
            old.sa_handler(sig);
            return;
        }
        signal(sig, SIG_DFL);  // returning re-executes the faulting instruction -> default action
        return;
    }
    if (!ctx->parent && ctx->interrupt.load() != 0) siglongjmp(ctx->jb, ctx->interrupt.load() == 1 ? 1 : 3);
    const ucontext_t* uc = static_cast<const ucontext_t*>(ucv);
    const uintptr_t pc = static_cast<uintptr_t>(uc->uc_mcontext.pc);
    const uintptr_t lr = static_cast<uintptr_t>(uc->uc_mcontext.regs[30]);
    const uintptr_t addr = reinterpret_cast<uintptr_t>(info->si_addr);
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s at address 0x%llx, pc 0x%llx, lr 0x%llx",
                  sig == SIGSEGV ? "SIGSEGV" : sig == SIGBUS ? "SIGBUS" : sig == SIGILL ? "SIGILL" : sig == SIGFPE ? "SIGFPE" : "SIGTRAP",
                  static_cast<unsigned long long>(addr), static_cast<unsigned long long>(pc), static_cast<unsigned long long>(lr));
    std::string msg = buf;
    std::string why = ctx->image->describeAddress(pc);
    GuestCtx* root = rootOf(ctx);
    if (g_lenient.load() && sig == SIGSEGV && pc == addr && (why.rfind("unresolved import ", 0) == 0 || why.rfind("data import ", 0) == 0) &&
        root->lenientCalls < 20000) {
        // (a "data import" slot that gets executed was a function after all)
        std::string name = why.substr(why[0] == 'u' ? 18 : 12);
        const size_t sp = name.find(" (");
        if (sp != std::string::npos) name.resize(sp);
        {
            std::lock_guard<std::mutex> lk(g_rootMu);
            size_t i = 0;
            while (i < root->missing.size() && root->missing[i] != name) ++i;
            if (i == root->missing.size()) { root->missing.push_back(name); root->missingCounts.push_back(0); }
            ++root->missingCounts[i];
            ++root->lenientCalls;
        }
        ucontext_t* wuc = static_cast<ucontext_t*>(ucv);  // behave like a function that returned 0
        // A missing Create/Copy function of a Core* framework returns an object: hand out a placeholder, because
        // bindings (objc2, Swift) treat a null result there as a bug and abort.
        const bool objectResult = (name.rfind("_CT", 0) == 0 || name.rfind("_CG", 0) == 0 || name.rfind("_CF", 0) == 0) &&
                                  (name.find("Create") != std::string::npos || name.find("Copy") != std::string::npos);
        wuc->uc_mcontext.regs[0] = objectResult ? reinterpret_cast<uint64_t>(ilayer_lenient_placeholder()) : 0;
        wuc->uc_mcontext.pc = wuc->uc_mcontext.regs[30];
        return;
    }
    if (why.empty() || isCodeLoc(why)) {
        const std::string w2 = ctx->image->describeAddress(addr);
        if (!w2.empty() && (why.empty() || w2.rfind("unresolved", 0) == 0)) why = w2;
    }
    if (!why.empty()) msg += ": " + why;
    if (const std::string l = ctx->image->describeAddress(lr); !l.empty() && isCodeLoc(l)) msg += " (called from " + l + ")";
    {   // frame-pointer walk: where in the program were we?
        std::string trace;
        int shown = 0;
        uintptr_t fp = static_cast<uintptr_t>(uc->uc_mcontext.regs[29]);
        for (int depth = 0; depth < 64 && shown < 12 && fp >= ctx->stackLo && fp + 16 <= ctx->stackHi && (fp & 7) == 0; ++depth) {
            const uintptr_t ret = reinterpret_cast<const uintptr_t*>(fp)[1];
            const uintptr_t next = reinterpret_cast<const uintptr_t*>(fp)[0];
            const std::string d = ctx->image->describeAddress(ret);
            if (isCodeLoc(d)) { trace += (trace.empty() ? "" : ", ") + d; ++shown; }
            if (next <= fp) break;
            fp = next;
        }
        if (!trace.empty()) msg += " [stack: " + trace + "]";
    }
    if (ctx->parent) {  // a pthread_create thread: end the run, report it on the root context
        {
            std::lock_guard<std::mutex> lk(g_rootMu);
            if (!root->crashed) { root->crash = "in a secondary thread: " + msg; root->crashed = true; }
        }
        failRoot(root, 2);
        siglongjmp(ctx->jb, 2);
    }
    if (ctx->probe) msg = "the program was still running after the time limit (hang); interrupted at " + msg;
    ctx->crash = msg;
    ctx->crashed = true;
    siglongjmp(ctx->jb, 2);
}

void installHandlers() {
    static std::once_flag once;
    std::call_once(once, [] {
        for (int sig : kSignals) {
            struct sigaction sa;
            std::memset(&sa, 0, sizeof(sa));
            sa.sa_sigaction = onSignal;
            sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
            sigemptyset(&sa.sa_mask);
            sigaction(sig, &sa, &g_old[sig]);
        }
    });
}

void* guestThread(void* arg) {
    auto* ctx = static_cast<GuestCtx*>(arg);
    // Own signal stack: a stack overflow in the guest must still reach the handler.
    static constexpr size_t kAltSize = 64 * 1024;
    stack_t ss;
    ss.ss_sp = mmap(nullptr, kAltSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ss.ss_size = kAltSize;
    ss.ss_flags = 0;
    if (ss.ss_sp != MAP_FAILED) sigaltstack(&ss, nullptr);

    {
        pthread_attr_t at;
        if (pthread_getattr_np(pthread_self(), &at) == 0) {
            void* lo = nullptr;
            size_t sz = 0;
            pthread_attr_getstack(&at, &lo, &sz);
            ctx->stackLo = reinterpret_cast<uintptr_t>(lo);
            ctx->stackHi = ctx->stackLo + sz;
            pthread_attr_destroy(&at);
        }
    }
    tl_ctx = ctx;
    ctx->rootThread = pthread_self();
    if (sigsetjmp(ctx->jb, 1) == 0) {
        std::vector<char*> argv;
        for (auto& a : ctx->args) argv.push_back(a.data());
        argv.push_back(nullptr);
        char* envp[] = {nullptr};
        char* apple[] = {nullptr};
        ctx->image->runStartupHooks();
        using MainFn = int (*)(int, char**, char**, char**);
        auto fn = reinterpret_cast<MainFn>(ctx->image->entryPoint());
        ctx->exitCode = fn(static_cast<int>(ctx->args.size()), argv.data(), envp, apple);
        ctx->exited = true;
    }
    tl_ctx = nullptr;
    if (ss.ss_sp != MAP_FAILED) {
        stack_t off;
        off.ss_flags = SS_DISABLE;
        off.ss_sp = nullptr;
        off.ss_size = 0;
        sigaltstack(&off, nullptr);
        munmap(ss.ss_sp, kAltSize);
    }
    __atomic_store_n(&ctx->done, true, __ATOMIC_RELEASE);
    return nullptr;
}


struct ChildStart {
    void* (*start)(void*);
    void* arg;
    GuestCtx* root;
    size_t stack;
};

void* childMain(void* p) {
    ChildStart* a = static_cast<ChildStart*>(p);
    GuestCtx* ctx = new GuestCtx();
    ctx->parent = a->root;
    ctx->image = a->root->image;
    static constexpr size_t kAltSize = 64 * 1024;
    stack_t ss;
    ss.ss_sp = mmap(nullptr, kAltSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ss.ss_size = kAltSize;
    ss.ss_flags = 0;
    if (ss.ss_sp != MAP_FAILED) sigaltstack(&ss, nullptr);
    {
        pthread_attr_t at;
        if (pthread_getattr_np(pthread_self(), &at) == 0) {
            void* lo = nullptr;
            size_t sz = 0;
            pthread_attr_getstack(&at, &lo, &sz);
            ctx->stackLo = reinterpret_cast<uintptr_t>(lo);
            ctx->stackHi = ctx->stackLo + sz;
            pthread_attr_destroy(&at);
        }
    }
    void* result = nullptr;
    tl_ctx = ctx;
    const int rc = sigsetjmp(ctx->jb, 1);
    if (rc == 0) result = a->start(a->arg);
    else if (rc == 4) result = ctx->retval;
    tl_ctx = nullptr;
    if (ss.ss_sp != MAP_FAILED) {
        stack_t off;
        off.ss_flags = SS_DISABLE;
        off.ss_sp = nullptr;
        off.ss_size = 0;
        sigaltstack(&off, nullptr);
        munmap(ss.ss_sp, kAltSize);
    }
    delete ctx;
    delete a;
    g_live.fetch_sub(1);
    return result;
}

}  // namespace

bool canExecuteGuestCode() { return true; }

RunResult runMain(LoadedImage& image, const std::vector<std::string>& args) {
    RunResult r;
    if (!image.hasMain()) {
        r.error = "the image has no entry point (LC_MAIN)";
        return r;
    }
    installHandlers();
    // Heap-allocated: if the guest hangs, its thread keeps using the context after we return.
    GuestCtx& ctx = *new GuestCtx();
    ctx.image = &image;
    ctx.args = args.empty() ? std::vector<std::string>{"guest"} : args;
    auto fillMissing = [&](RunResult& rr) {
        for (size_t i = 0; i < ctx.missing.size(); ++i) rr.missingCalls.push_back(ctx.missing[i] + " x" + std::to_string(ctx.missingCounts[i]));
    };

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 4u << 20);
    pthread_t th;
    const int rc = pthread_create(&th, &attr, guestThread, &ctx);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        r.error = "cannot create the guest thread";
        return r;
    }
    r.started = true;
    ctx.rootThread = th;
    // Watchdog: a guest that never returns (deadlock, infinite loop) must not freeze the caller.
    bool finished = false;
    const int limit = g_watchdogSec.load() * 200;
    for (int i = 0; i < limit; ++i) {  // 30 s by default, without being interactive
        if (__atomic_load_n(&ctx.done, __ATOMIC_ACQUIRE)) { finished = true; break; }
        if (g_interactive.load()) i = 0;
        usleep(5000);
    }
    g_interactive.store(false);
    if (!finished) {
        // Interrupt it: the handler reports where it is and unwinds the guest thread.
        ctx.probe = true;
        pthread_kill(th, SIGTRAP);
        for (int i = 0; i < 400 && !__atomic_load_n(&ctx.done, __ATOMIC_ACQUIRE); ++i) usleep(5000);
        finished = __atomic_load_n(&ctx.done, __ATOMIC_ACQUIRE);
    }
    if (!finished) {
        pthread_detach(th);
        r.crashed = true;
        r.hung = true;
        r.crash = "the program did not finish in time and could not be interrupted (deadlock)";
        fillMissing(r);
        r.output = ctx.output;  // best effort snapshot; the context is leaked on purpose
        return r;
    }
    pthread_join(th, nullptr);
    r.completed = ctx.exited && !ctx.crashed;
    r.exitCode = ctx.exitCode;
    r.crashed = ctx.crashed;
    r.crash = ctx.crash;
    fillMissing(r);
    r.output = ctx.output;
    delete &ctx;
    return r;
}


int guestThreadCreate(void* (*start)(void*), void* arg, size_t stackSize, bool detached, unsigned long* handle) {
    if (!tl_ctx || !start) return 35;  // EAGAIN: only guest threads may start guest threads
    GuestCtx* root = rootOf(tl_ctx);
    auto* a = new ChildStart{start, arg, root, stackSize};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    size_t sz = stackSize < (256u << 10) ? (256u << 10) : stackSize;
    if (sz > (64u << 20)) sz = 64u << 20;
    pthread_attr_setstacksize(&attr, sz);
    if (detached) pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    g_live.fetch_add(1);
    pthread_t th;
    const int rc = pthread_create(&th, &attr, childMain, a);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        g_live.fetch_sub(1);
        delete a;
        return 35;
    }
    if (handle) *handle = static_cast<unsigned long>(th);
    return 0;
}

void guestThreadExit(void* result) {
    if (!tl_ctx) std::abort();
    tl_ctx->retval = result;
    if (tl_ctx->parent) siglongjmp(tl_ctx->jb, 4);
    tl_ctx->exited = true;
    siglongjmp(tl_ctx->jb, 1);
}

int guestLiveThreads() { return g_live.load(); }
bool guestIsMainThread() { return tl_ctx && !tl_ctx->parent; }

void guestWrite(int, const void* data, size_t n) {
    if (!tl_ctx || !data) return;
    GuestCtx* root = rootOf(tl_ctx);
    std::lock_guard<std::mutex> lk(g_rootMu);
    root->output.append(static_cast<const char*>(data), n);
}

void guestExit(int code) {
    if (!tl_ctx) std::abort();
    if (tl_ctx->parent) {
        GuestCtx* root = tl_ctx->parent;
        {
            std::lock_guard<std::mutex> lk(g_rootMu);
            root->exitCode = code;
            root->exited = true;
        }
        failRoot(root, 1);
        siglongjmp(tl_ctx->jb, 1);
    }
    tl_ctx->exitCode = code;
    tl_ctx->exited = true;
    siglongjmp(tl_ctx->jb, 1);
}

void guestFatal(const std::string& message) {
    if (!tl_ctx) std::abort();
    if (tl_ctx->parent) {
        GuestCtx* root = tl_ctx->parent;
        std::string m = "in a secondary thread: " + message;
        {
            std::string trace;
            int shown = 0;
            uintptr_t fp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
            for (int depth = 0; depth < 64 && shown < 12 && fp >= tl_ctx->stackLo && fp + 16 <= tl_ctx->stackHi && (fp & 7) == 0; ++depth) {
                const uintptr_t ret = reinterpret_cast<const uintptr_t*>(fp)[1];
                const uintptr_t next = reinterpret_cast<const uintptr_t*>(fp)[0];
                const std::string d = tl_ctx->image->describeAddress(ret);
                if (isCodeLoc(d)) { trace += (trace.empty() ? "" : ", ") + d; ++shown; }
                if (next <= fp) break;
                fp = next;
            }
            if (!trace.empty()) m += " [stack: " + trace + "]";
        }
        {
            std::lock_guard<std::mutex> lk(g_rootMu);
            if (!root->crashed) { root->crash = m; root->crashed = true; }
        }
        failRoot(root, 2);
        siglongjmp(tl_ctx->jb, 3);
    }
    tl_ctx->crashed = true;
    tl_ctx->crash = message;
    {   // where in the program was this raised (abort(), a stack check, ...)? walk the frame-pointer chain
        std::string trace;
        int shown = 0;
        uintptr_t fp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
        for (int depth = 0; depth < 64 && shown < 12 && fp >= tl_ctx->stackLo && fp + 16 <= tl_ctx->stackHi && (fp & 7) == 0; ++depth) {
            const uintptr_t ret = reinterpret_cast<const uintptr_t*>(fp)[1];
            const uintptr_t next = reinterpret_cast<const uintptr_t*>(fp)[0];
            const std::string d = tl_ctx->image->describeAddress(ret);
            if (isCodeLoc(d)) { trace += (trace.empty() ? "" : ", ") + d; ++shown; }
            if (next <= fp) break;
            fp = next;
        }
        if (!trace.empty()) tl_ctx->crash += " [stack: " + trace + "]";
    }
    siglongjmp(tl_ctx->jb, 3);
}

#else  // ----------------------------------------------------------- no ARM64 host

bool canExecuteGuestCode() { return false; }

RunResult runMain(LoadedImage&, const std::vector<std::string>&) {
    RunResult r;
    r.error = "this build cannot execute ARM64 code (host is not ARM64 Linux/Android)";
    return r;
}

void guestWrite(int, const void*, size_t) {}
int guestThreadCreate(void* (*)(void*), void*, size_t, bool, unsigned long*) { return 35; }
void guestThreadExit(void*) { std::abort(); }
int guestLiveThreads() { return 0; }
bool guestIsMainThread() { return true; }
void guestExit(int) { std::abort(); }
void guestFatal(const std::string&) { std::abort(); }

#endif

}  // namespace ilayer::loader
