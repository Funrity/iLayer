// Loader self-test: loads three embedded arm64 Mach-O programs (classic dyld
// info, chained fixups, an unresolved import), checks that every rebase and bind
// landed where it should and, on ARM64 hosts, runs them.
#pragma once

#include <string>
#include <vector>

namespace ilayer::loader {

struct SelfTestCase {
    std::string name;
    bool passed = false;
    bool executed = false;
    std::vector<std::string> lines;  // human-readable details
};

struct SelfTestResult {
    bool allPassed = false;
    bool executionAvailable = false;
    std::string hostInfo;  // e.g. CPU features relevant to running iOS code
    std::vector<SelfTestCase> cases;
    std::string toText() const;
    std::string toJson() const;
};

SelfTestResult runLoaderSelfTest();

}  // namespace ilayer::loader
