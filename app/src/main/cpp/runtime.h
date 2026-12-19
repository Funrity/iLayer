// iLayer native runtime: public C++ interface.
//
// This header is independent of JNI and of the Android UI. Stage 0 only
// provides lifecycle management and diagnostics; it cannot load or run any
// iOS binary yet.
#pragma once

#include <string>

#ifndef ILAYER_VERSION
#define ILAYER_VERSION "0.1.0"
#endif

namespace ilayer {

enum class RuntimeState : int {
    NotInitialized = 0,
    Initializing = 1,
    Ready = 2,
    ShuttingDown = 3,
    Failed = 4,
};

struct InitResult {
    bool ok;
    std::string message;
};

// Initializes the runtime. Idempotent: calling it while Ready is a no-op that
// reports success. Can be retried after a failure. Never throws.
InitResult initializeRuntime() noexcept;

// Shuts the runtime down. Idempotent. Returns true when the runtime is in the
// NotInitialized state after the call. Never throws.
bool shutdownRuntime() noexcept;

std::string getRuntimeVersion();

RuntimeState getRuntimeState() noexcept;

// Human readable status, e.g. "Ready" or "Failed: <reason>".
std::string getRuntimeStatus();

// Architecture this binary was compiled for, e.g. "ARM64 (arm64-v8a)".
std::string getArchitecture();

// Buffered diagnostic log, one entry per line.
std::string getRuntimeLogs();

}  // namespace ilayer
