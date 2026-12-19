// Host-side tests for the platform-independent runtime (no JNI, no Android).
// A tiny self-contained harness is used to avoid external dependencies.
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "logger.h"
#include "runtime.h"

namespace {

int gFailures = 0;

#define CHECK(cond)                                                             \
    do {                                                                        \
        if (!(cond)) {                                                          \
            std::fprintf(stdout, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++gFailures;                                                        \
        }                                                                       \
    } while (false)

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

void testInitialState() {
    CHECK(ilayer::getRuntimeState() == ilayer::RuntimeState::NotInitialized);
    CHECK(ilayer::getRuntimeStatus() == "Not initialized");
    CHECK(ilayer::getRuntimeVersion() == ILAYER_VERSION);
}

void testArchitecture() {
    const std::string arch = ilayer::getArchitecture();
    CHECK(!arch.empty());
#if defined(__aarch64__)
    CHECK(arch == "ARM64 (arm64-v8a)");
#elif defined(__x86_64__)
    CHECK(arch == "x86-64 (x86_64)");
#endif
}

void testInitializeShutdownCycle() {
    const ilayer::InitResult first = ilayer::initializeRuntime();
    CHECK(first.ok);
    CHECK(ilayer::getRuntimeState() == ilayer::RuntimeState::Ready);
    CHECK(ilayer::getRuntimeStatus() == "Ready");

    const std::string logs = ilayer::getRuntimeLogs();
    CHECK(contains(logs, "initializing"));
    CHECK(contains(logs, "Compiled architecture"));
    CHECK(contains(logs, "Page size"));
    CHECK(contains(logs, "Runtime is ready"));

    // Repeated initialization must be a harmless no-op.
    CHECK(ilayer::initializeRuntime().ok);
    CHECK(ilayer::getRuntimeState() == ilayer::RuntimeState::Ready);

    CHECK(ilayer::shutdownRuntime());
    CHECK(ilayer::getRuntimeState() == ilayer::RuntimeState::NotInitialized);

    // Repeated shutdown must be a harmless no-op.
    CHECK(ilayer::shutdownRuntime());
    CHECK(ilayer::getRuntimeState() == ilayer::RuntimeState::NotInitialized);

    // Re-initialization after shutdown.
    CHECK(ilayer::initializeRuntime().ok);
    CHECK(ilayer::getRuntimeState() == ilayer::RuntimeState::Ready);
    CHECK(ilayer::shutdownRuntime());
}

void testLoggerRingBuffer() {
    auto& logger = ilayer::Logger::instance();
    logger.clear();
    CHECK(logger.size() == 0);
    CHECK(logger.snapshot().empty());

    for (std::size_t i = 0; i < ilayer::Logger::kMaxEntries + 50; ++i) {
        logger.log(ilayer::LogLevel::Debug, "test", "entry " + std::to_string(i));
    }
    CHECK(logger.size() == ilayer::Logger::kMaxEntries);
    const std::string snap = logger.snapshot();
    CHECK(!contains(snap, "entry 0\n"));  // oldest entries were dropped
    CHECK(contains(snap, "entry " + std::to_string(ilayer::Logger::kMaxEntries + 49)));

    // Embedded newlines are flattened so one entry stays one line.
    logger.clear();
    logger.log(ilayer::LogLevel::Info, "test", "a\nb");
    CHECK(logger.size() == 1);
    CHECK(contains(logger.snapshot(), "a b"));
}

void testConcurrentUse() {
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&go, t] {
            while (!go.load()) {
            }
            for (int i = 0; i < 100; ++i) {
                if ((i + t) % 2 == 0) {
                    ilayer::initializeRuntime();
                } else {
                    ilayer::shutdownRuntime();
                }
                (void)ilayer::getRuntimeStatus();
                (void)ilayer::getRuntimeLogs();
            }
        });
    }
    go.store(true);
    for (auto& th : threads) {
        th.join();
    }
    // Whatever the interleaving, the final state must be a stable one.
    const auto state = ilayer::getRuntimeState();
    CHECK(state == ilayer::RuntimeState::Ready ||
          state == ilayer::RuntimeState::NotInitialized);
    CHECK(ilayer::shutdownRuntime());
    CHECK(ilayer::getRuntimeState() == ilayer::RuntimeState::NotInitialized);
}

}  // namespace

int main() {
    testInitialState();
    testArchitecture();
    testInitializeShutdownCycle();
    testLoggerRingBuffer();
    testConcurrentUse();

    if (gFailures == 0) {
        std::printf("All native runtime tests passed\n");
        return EXIT_SUCCESS;
    }
    std::printf("%d check(s) failed\n", gFailures);
    return EXIT_FAILURE;
}
