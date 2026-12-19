#include "runtime.h"

#include <sys/utsname.h>
#include <unistd.h>

#include <atomic>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>

#include "logger.h"

namespace ilayer {

namespace {

constexpr const char* kTag = "runtime";

// Serializes lifecycle transitions (initialize / shutdown). Readers of the
// state use the atomic below and never block on a running transition.
std::mutex gTransitionMutex;
std::atomic<RuntimeState> gState{RuntimeState::NotInitialized};

// Reason for the last failure; empty unless the state is Failed.
std::mutex gErrorMutex;
std::string gLastError;

struct ArchInfo {
    const char* abi;      // Android ABI name
    const char* display;  // Human readable name
};

// The architecture this binary was compiled for (decided at compile time).
constexpr ArchInfo compiledArch() {
#if defined(__aarch64__)
    return {"arm64-v8a", "ARM64"};
#elif defined(__arm__)
    return {"armeabi-v7a", "ARM32"};
#elif defined(__x86_64__)
    return {"x86_64", "x86-64"};
#elif defined(__i386__)
    return {"x86", "x86"};
#else
    return {"unknown", "Unknown"};
#endif
}

void setLastError(std::string message) {
    std::lock_guard<std::mutex> lock(gErrorMutex);
    gLastError = std::move(message);
}

std::string lastError() {
    std::lock_guard<std::mutex> lock(gErrorMutex);
    return gLastError;
}

InitResult fail(const std::string& reason) {
    setLastError(reason);
    gState.store(RuntimeState::Failed);
    logError(kTag, "Initialization failed: " + reason);
    return {false, reason};
}

const char* compilerDescription() {
#if defined(__clang__)
    return "clang " __clang_version__;
#elif defined(__GNUC__)
    return "gcc " __VERSION__;
#else
    return "unknown compiler";
#endif
}

}  // namespace

InitResult initializeRuntime() noexcept {
    try {
        std::lock_guard<std::mutex> lock(gTransitionMutex);

        if (gState.load() == RuntimeState::Ready) {
            logInfo(kTag, "initializeRuntime called while already initialized; nothing to do");
            return {true, "Runtime already initialized"};
        }

        gState.store(RuntimeState::Initializing);
        setLastError("");
        logInfo(kTag, "iLayer runtime " + std::string(ILAYER_VERSION) + " initializing");

        // 1. Architecture of this process.
        const ArchInfo arch = compiledArch();
        logInfo(kTag, "Compiled architecture: " + getArchitecture());
        if (std::string_view(arch.abi) != "arm64-v8a") {
            logWarning(kTag,
                       "Not running as arm64-v8a. iLayer targets ARM64 devices; "
                       "this configuration is not a supported target");
        }
        logInfo(kTag, "Pointer width: " + std::to_string(sizeof(void*) * 8) + " bit");

        // 2. Kernel / libc information (Linux + Bionic on Android, not Darwin).
        utsname un{};
        if (uname(&un) == 0) {
            logInfo(kTag, std::string("Kernel: ") + un.sysname + " " + un.release);
            logInfo(kTag, std::string("Machine: ") + un.machine);
        } else {
            logWarning(kTag, "uname() failed; kernel information unavailable");
        }

        // 3. Memory page size. Android 15+ devices may use 16 KB pages, so the
        //    native code must never assume 4 KB. A failure here is fatal because
        //    the future Mach-O loader depends on correct page geometry.
        const long pageSize = sysconf(_SC_PAGESIZE);
        if (pageSize <= 0) {
            return fail("sysconf(_SC_PAGESIZE) failed");
        }
        logInfo(kTag, "Page size: " + std::to_string(pageSize) + " bytes");

        // 4. Build information.
        logInfo(kTag, std::string("Compiler: ") + compilerDescription());
        logInfo(kTag, "C++ standard macro: " + std::to_string(__cplusplus));

        logInfo(kTag,
                "Stage 0 runtime: lifecycle and diagnostics only. IPA parsing, "
                "Mach-O loading and iOS APIs are not implemented yet");

        gState.store(RuntimeState::Ready);
        logInfo(kTag, "Runtime is ready");
        return {true, "Runtime initialized"};
    } catch (const std::exception& e) {
        return fail(e.what());
    } catch (...) {
        return fail("unknown error");
    }
}

bool shutdownRuntime() noexcept {
    try {
        std::lock_guard<std::mutex> lock(gTransitionMutex);

        const RuntimeState current = gState.load();
        if (current == RuntimeState::NotInitialized) {
            logInfo(kTag, "shutdownRuntime called while not initialized; nothing to do");
            return true;
        }

        gState.store(RuntimeState::ShuttingDown);
        logInfo(kTag, "Shutting down runtime");
        // Stage 0 holds no resources besides the state itself. Later stages
        // release loaders, linkers and runtimes here, in reverse init order.
        setLastError("");
        gState.store(RuntimeState::NotInitialized);
        logInfo(kTag, "Runtime shut down");
        return true;
    } catch (...) {
        // Logging allocates and could in theory throw; the state is still
        // consistent enough to report as not initialized.
        gState.store(RuntimeState::NotInitialized);
        return true;
    }
}

std::string getRuntimeVersion() {
    return ILAYER_VERSION;
}

RuntimeState getRuntimeState() noexcept {
    return gState.load();
}

std::string getRuntimeStatus() {
    switch (gState.load()) {
        case RuntimeState::NotInitialized: return "Not initialized";
        case RuntimeState::Initializing:   return "Initializing";
        case RuntimeState::Ready:          return "Ready";
        case RuntimeState::ShuttingDown:   return "Shutting down";
        case RuntimeState::Failed: {
            const std::string reason = lastError();
            return reason.empty() ? "Failed" : "Failed: " + reason;
        }
    }
    return "Unknown";
}

std::string getArchitecture() {
    const ArchInfo arch = compiledArch();
    return std::string(arch.display) + " (" + arch.abi + ")";
}

std::string getRuntimeLogs() {
    return Logger::instance().snapshot();
}

}  // namespace ilayer
