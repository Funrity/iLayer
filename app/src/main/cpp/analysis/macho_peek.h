// Minimal Mach-O header reader. It answers the questions Stage 1 needs
// ("what is this file, which CPU, is it encrypted, what does it link
// against") without loading anything. Full Mach-O analysis is Stage 2.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "bytes.h"

namespace ilayer::analysis {

constexpr uint32_t kCpuTypeArm64 = 0x0100000C;
constexpr uint32_t kCpuTypeArm = 12;
constexpr uint32_t kCpuTypeX86_64 = 0x01000007;

struct MachOSlice {
    uint64_t offset = 0;  // slice offset inside the file (non-zero for fat files)
    bool is64 = false;
    uint32_t cpuType = 0;
    uint32_t cpuSubType = 0;
    uint32_t fileType = 0;
    uint32_t loadCommandCount = 0;
    bool hasEntryPoint = false;     // LC_MAIN or LC_UNIXTHREAD
    bool hasEncryptionInfo = false;
    bool encrypted = false;         // cryptid != 0 (FairPlay)
    bool hasPlatform = false;
    uint32_t platform = 0;          // 2 = iOS
    uint32_t minOs = 0;             // encoded xxxx.yy.zz
    std::vector<std::string> dylibs;  // install names of linked libraries (capped)

    bool isArm64() const { return cpuType == kCpuTypeArm64; }
    bool isArm64e() const { return isArm64() && (cpuSubType & 0x00FFFFFF) == 2; }
};

struct MachOInfo {
    bool valid = false;
    bool fat = false;
    std::vector<MachOSlice> slices;
    std::string error;

    // The slice iLayer would use: arm64e/arm64 preferred, otherwise the first.
    const MachOSlice* preferred() const;
};

// Parses the header(s) of the Mach-O file in `src`. Reads at most a few
// hundred KiB. Never throws.
MachOInfo peekMachO(const ByteSource& src);

const char* cpuName(uint32_t cpuType, uint32_t cpuSubType);
const char* fileTypeName(uint32_t fileType);
std::string formatVersion(uint32_t encoded);  // 0x000C0100 -> "12.1"

}  // namespace ilayer::analysis
