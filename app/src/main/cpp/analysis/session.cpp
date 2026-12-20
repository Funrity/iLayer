#include "session.h"

#include <unistd.h>

#include <cstdio>
#include <memory>
#include <mutex>

#include "analyzer.h"
#include "logger.h"

namespace ilayer::analysis {

namespace {
std::mutex gMutex;
std::shared_ptr<AnalysisContext> gCurrent;  // non-null while an analysis runs

std::string errorReport(const std::string& name, const std::string& message) {
    AnalysisReport r;
    r.title = name;
    r.block(message);
    return r.toJson();
}
}  // namespace

std::string runAnalysis(int fd, const std::string& displayName) {
    auto ctx = std::make_shared<AnalysisContext>();
    {
        std::lock_guard<std::mutex> lock(gMutex);
        if (gCurrent) {
            if (fd >= 0) close(fd);
            return errorReport(displayName, "Another analysis is already running.");
        }
        gCurrent = ctx;
    }

    std::string json;
    try {
        std::string error;
        auto source = FdSource::adopt(fd, &error);
        if (!source) {
            json = errorReport(displayName, "Cannot open the selected file: " + error);
        } else {
            logInfo("analysis", "analyzing '" + displayName + "' (" + humanSize(source->size()) + ")");
            ctx->setStage("Starting", 0.0);
            const AnalysisReport report = analyzeFile(source, displayName, *ctx);
            logInfo("analysis", "finished: " + report.kind + ", " + std::to_string(report.candidates.size()) + " candidates");
            json = report.toJson();
        }
    } catch (const std::exception& e) {
        json = errorReport(displayName, std::string("Analysis failed: ") + e.what());
    } catch (...) {
        json = errorReport(displayName, "Analysis failed with an unknown error.");
    }

    std::lock_guard<std::mutex> lock(gMutex);
    gCurrent.reset();
    return json;
}

std::string analysisProgress() {
    std::shared_ptr<AnalysisContext> ctx;
    {
        std::lock_guard<std::mutex> lock(gMutex);
        ctx = gCurrent;
    }
    if (!ctx) return "1|Idle";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.3f|", ctx->fraction());
    return buf + ctx->stage();
}

void cancelAnalysis() {
    std::lock_guard<std::mutex> lock(gMutex);
    if (gCurrent) gCurrent->cancel();
}

}  // namespace ilayer::analysis
