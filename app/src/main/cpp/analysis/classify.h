// Turns a parsed Mach-O header into the "what would it take to run this"
// summary shown to the user.
#pragma once

#include <string>
#include <vector>

#include "macho_peek.h"
#include "report.h"

namespace ilayer::analysis {

struct Classification {
    int requiresStage = 3;
    std::string requirement;
    std::vector<std::string> blockers;
    std::vector<std::string> notes;
    std::string arch;
    int dylibCount = 0;
};

// `isSystemImage`: the binary comes from an iOS rootfs (its libraries live in
// the dyld shared cache, not on disk).
Classification classifyMachO(const MachOInfo& info, bool isSystemImage);

}  // namespace ilayer::analysis
