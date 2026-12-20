// Process-wide analysis session: at most one analysis runs at a time. This is
// the layer the JNI bridge talks to; it has no JNI dependency itself.
#pragma once

#include <string>

namespace ilayer::analysis {

// Takes ownership of `fd` (a seekable file), analyzes it and returns the
// report as JSON. Blocks until done. If another analysis is running, returns a
// JSON report with a blocker saying so (and closes `fd`).
std::string runAnalysis(int fd, const std::string& displayName);

// "<fraction 0..1>|<stage text>" of the running analysis ("1|Idle" if none).
std::string analysisProgress();

// Requests cancellation of the running analysis (no-op if none).
void cancelAnalysis();

}  // namespace ilayer::analysis
