// Data model of an analysis result and its JSON form (consumed by Kotlin).
#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "macho_detail.h"

namespace ilayer::analysis {

enum class Severity { Info, Warning, Blocker };

struct Fact {
    std::string label;
    std::string value;
};

struct Finding {
    Severity severity = Severity::Info;
    std::string text;
};

// Something found in the file that iLayer could try to run in a later stage.
// Stage 1 only analyzes: nothing is launchable yet, and the report says what
// each candidate would need.
struct Candidate {
    std::string title;      // display name
    std::string subtitle;   // bundle id / label
    std::string path;       // path inside the IPA / rootfs
    std::string kind;       // "app", "daemon", "tool"
    std::string arch;       // "arm64", "arm64e", ...
    int requiresStage = 0;  // first roadmap stage that could run it (3..7)
    std::string requirement;               // plain-language reason for requiresStage
    int dylibCount = 0;
    std::vector<std::string> blockers;     // hard problems (encrypted, wrong CPU, ...)
    std::vector<std::string> notes;
    std::shared_ptr<const MachODetail> detail;  // Stage 2: deep Mach-O analysis (may be null)
};

// How many analyzed programs import a given function / Objective-C class.
struct ImportStat {
    std::string name;
    std::string kind;  // "function" or "class"
    int apps = 0;
};

struct AnalysisReport {
    std::string kind = "unknown";  // "ipa", "ipsw", "unknown"
    bool cancelled = false;
    std::string title;
    std::string subtitle;
    std::vector<Fact> facts;
    std::vector<Finding> findings;
    std::vector<Candidate> candidates;
    std::vector<ImportStat> importStats;  // most needed imports across all candidates (Stage 2)
    std::vector<std::string> log;

    void info(std::string text) { findings.push_back({Severity::Info, std::move(text)}); }
    void warn(std::string text) { findings.push_back({Severity::Warning, std::move(text)}); }
    void block(std::string text) { findings.push_back({Severity::Blocker, std::move(text)}); }
    void fact(std::string label, std::string value) { facts.push_back({std::move(label), std::move(value)}); }

    std::string toJson() const;
};

// Progress / cancellation channel shared between the analysis thread and the
// UI (through JNI). All members are thread-safe.
class AnalysisContext {
public:
    void setStage(std::string stage, double fraction) {
        std::lock_guard<std::mutex> lock(mutex_);
        stage_ = std::move(stage);
        fraction_ = fraction;
    }
    std::string stage() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stage_;
    }
    double fraction() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return fraction_;
    }
    void cancel() { cancelled_.store(true); }
    bool cancelled() const { return cancelled_.load(); }

private:
    mutable std::mutex mutex_;
    std::string stage_;
    double fraction_ = 0;
    std::atomic<bool> cancelled_{false};
};

std::string jsonEscape(const std::string& s);

}  // namespace ilayer::analysis
