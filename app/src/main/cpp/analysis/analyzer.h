// Entry points of the Stage 1 file analysis.
#pragma once

#include <string>

#include "bytes.h"
#include "report.h"
#include "zip.h"

namespace ilayer::analysis {

// Analyzes an .ipa or .ipsw (or reports that the file is neither). Never
// throws; every problem ends up in the report. Blocking and potentially slow
// for IPSW files: call it from a worker thread and use `ctx` for progress and
// cancellation.
AnalysisReport analyzeFile(SourcePtr source, const std::string& displayName, AnalysisContext& ctx);

// Internal: format-specific analyzers (exposed for tests).
void analyzeIpa(const ZipArchive& zip, AnalysisReport& report, AnalysisContext& ctx);
void analyzeIpsw(const ZipArchive& zip, AnalysisReport& report, AnalysisContext& ctx);

std::string humanSize(uint64_t bytes);

}  // namespace ilayer::analysis
