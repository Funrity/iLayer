// iLayer runtime logger.
//
// A small thread-safe logger that (a) keeps the most recent entries in an
// in-memory ring buffer so the Android UI can display them, and (b) forwards
// every entry to logcat on Android (stderr on other platforms, which is used
// by host-side tests).
#pragma once

#include <cstddef>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>

namespace ilayer {

enum class LogLevel { Debug, Info, Warning, Error };

class Logger {
public:
    // Maximum number of entries kept in memory; older entries are dropped.
    static constexpr std::size_t kMaxEntries = 1000;

    static Logger& instance();

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    void log(LogLevel level, std::string_view tag, std::string_view message);

    // Returns all buffered entries joined with '\n' (no trailing newline).
    std::string snapshot() const;

    std::size_t size() const;
    void clear();

private:
    Logger() = default;

    mutable std::mutex mutex_;
    std::deque<std::string> entries_;
};

// Convenience helpers.
void logDebug(std::string_view tag, std::string_view message);
void logInfo(std::string_view tag, std::string_view message);
void logWarning(std::string_view tag, std::string_view message);
void logError(std::string_view tag, std::string_view message);

}  // namespace ilayer
