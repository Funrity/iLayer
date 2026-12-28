// Stage 3: runs the entry point of a loaded image on a dedicated guest thread and
// turns exits and crashes into a result instead of killing the host process.
#pragma once

#include <string>
#include <vector>

#include "loader.h"

namespace ilayer::loader {

struct RunResult {
    bool started = false;    // false: execution is not possible here (see `error`)
    bool completed = false;  // main returned or the program called exit()
    int exitCode = 0;
    bool crashed = false;
    bool hung = false;       // the guest thread is still running: its image must never be unloaded
    std::string crash;       // e.g. "SIGSEGV at 0x...: unresolved import _foo"
    std::string output;      // everything the program wrote to stdout / stderr
    std::string error;
    std::vector<std::string> missingCalls;  // lenient mode: unresolved imports the program called (each returned 0)
};

// True when this build can execute ARM64 code (ARM64 Linux / Android hosts).
bool canExecuteGuestCode();

// Seconds runMain waits for a program that is not interactive (default 30).
void setWatchdogSeconds(int seconds);

// Lenient mode: a call to an unresolved import returns 0 (and is recorded) instead of crashing.
void setLenientMissingCalls(bool on);

// Calls main(argc, argv, envp, apple) of `image`. Blocks until it finishes.
RunResult runMain(LoadedImage& image, const std::vector<std::string>& args);

// Used by the libSystem shim (called from guest code on the guest thread).
[[noreturn]] void guestExit(int code);
[[noreturn]] void guestFatal(const std::string& message);
void guestWrite(int fd, const void* data, size_t n);

// Guest threads (pthread_create in the shim). A fault, abort() or exit() on any thread ends the whole run.
// Returns 0 or a Darwin errno. `handle` receives the host pthread_t.
int guestThreadCreate(void* (*start)(void*), void* arg, size_t stackSize, bool detached, unsigned long* handle);
[[noreturn]] void guestThreadExit(void* result);  // pthread_exit
int guestLiveThreads();                           // threads still running (the image must then never be unloaded)
bool guestIsMainThread();                         // the thread that runs main()

// An interactive guest (UIApplicationMain) runs until the user stops it, so the 30 s
// watchdog of runMain is switched off while this flag is set.
void setGuestInteractive(bool on);
bool guestInteractive();

}  // namespace ilayer::loader
