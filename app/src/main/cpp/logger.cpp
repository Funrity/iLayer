#include "logger.h"

#include <chrono>
#include <cstdio>
#include <ctime>

#if defined(__ANDROID__)
#include <android/log.h>
#endif

namespace ilayer {

namespace {

constexpr const char* kLogcatTag = "iLayer";

char levelChar(LogLevel level) {
    switch (level) {
        case LogLevel::Debug:   return 'D';
        case LogLevel::Info:    return 'I';
        case LogLevel::Warning: return 'W';
        case LogLevel::Error:   return 'E';
    }
    return '?';
}

// Local wall-clock time, "HH:MM:SS.mmm". localtime_r is thread-safe.
std::string timestamp() {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    const std::time_t secs = system_clock::to_time_t(now);

    std::tm tm{};
    localtime_r(&secs, &tm);

    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%02d:%02d:%02d.%03d", tm.tm_hour,
                  tm.tm_min, tm.tm_sec, static_cast<int>(ms.count()));
    return buffer;
}

void emitToSystemLog(LogLevel level, const std::string& text) {
#if defined(__ANDROID__)
    int priority = ANDROID_LOG_INFO;
    switch (level) {
        case LogLevel::Debug:   priority = ANDROID_LOG_DEBUG; break;
        case LogLevel::Info:    priority = ANDROID_LOG_INFO; break;
        case LogLevel::Warning: priority = ANDROID_LOG_WARN; break;
        case LogLevel::Error:   priority = ANDROID_LOG_ERROR; break;
    }
    __android_log_write(priority, kLogcatTag, text.c_str());
#else
    (void)level;
    std::fprintf(stderr, "[%s] %s\n", kLogcatTag, text.c_str());
#endif
}

}  // namespace

Logger& Logger::instance() {
    // Function-local static: initialization is thread-safe since C++11.
    static Logger logger;
    return logger;
}

void Logger::log(LogLevel level, std::string_view tag, std::string_view message) {
    // Entries are single lines: flatten embedded line breaks.
    std::string text;
    text.reserve(tag.size() + message.size() + 2);
    text.append(tag).append(": ");
    for (const char c : message) {
        text.push_back((c == '\n' || c == '\r') ? ' ' : c);
    }

    std::string line;
    line.reserve(text.size() + 20);
    line.append(timestamp()).push_back(' ');
    line.push_back(levelChar(level));
    line.append("/").append(text);

    {
        std::lock_guard<std::mutex> lock(mutex_);
        entries_.push_back(std::move(line));
        while (entries_.size() > kMaxEntries) {
            entries_.pop_front();
        }
    }

    // Outside the lock: the system logger may be slow and must not block readers.
    emitToSystemLog(level, text);
}

std::string Logger::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::string out;
    for (const auto& entry : entries_) {
        if (!out.empty()) {
            out.push_back('\n');
        }
        out.append(entry);
    }
    return out;
}

std::size_t Logger::size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entries_.size();
}

void Logger::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entries_.clear();
}

void logDebug(std::string_view tag, std::string_view message) {
    Logger::instance().log(LogLevel::Debug, tag, message);
}
void logInfo(std::string_view tag, std::string_view message) {
    Logger::instance().log(LogLevel::Info, tag, message);
}
void logWarning(std::string_view tag, std::string_view message) {
    Logger::instance().log(LogLevel::Warning, tag, message);
}
void logError(std::string_view tag, std::string_view message) {
    Logger::instance().log(LogLevel::Error, tag, message);
}

}  // namespace ilayer
