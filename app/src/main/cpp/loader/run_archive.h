// Runs a program found by the analysis: extracts its main executable from an IPA
// or IPSW, loads it with the Objective-C / Foundation shims and runs main().
#pragma once

#include <string>

namespace ilayer::loader {

// Takes ownership of `fd` (a seekable .ipa / .ipsw file). `kind` is "ipa" or "ipsw",
// `path` is the candidate's path from the analysis report. Blocking; call from a
// worker thread. Returns JSON {"ok":bool,"started":bool,"text":"..."}.
std::string runFromArchive(int fd, const std::string& kind, const std::string& path);

}  // namespace ilayer::loader
