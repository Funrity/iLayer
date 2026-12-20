#include "macho_peek.h"

#include <algorithm>

namespace ilayer::analysis {

namespace {

constexpr uint32_t kMhMagic = 0xFEEDFACE;
constexpr uint32_t kMhMagic64 = 0xFEEDFACF;
constexpr uint32_t kFatMagic = 0xCAFEBABE;
constexpr uint32_t kFatMagic64 = 0xCAFEBABF;

constexpr uint32_t kLcUnixThread = 0x5;
constexpr uint32_t kLcLoadDylib = 0xC;
constexpr uint32_t kLcEncryptionInfo = 0x21;
constexpr uint32_t kLcVersionMinIphoneOs = 0x25;
constexpr uint32_t kLcEncryptionInfo64 = 0x2C;
constexpr uint32_t kLcBuildVersion = 0x32;
constexpr uint32_t kLcMain = 0x80000028;
constexpr uint32_t kLcLoadWeakDylib = 0x80000018;
constexpr uint32_t kLcReexportDylib = 0x8000001F;
constexpr uint32_t kLcLoadUpwardDylib = 0x80000023;
constexpr uint32_t kLcLazyLoadDylib = 0x20;

constexpr size_t kMaxLoadCommandBytes = 1u << 20;
constexpr size_t kMaxDylibs = 48;
constexpr uint32_t kMaxFatArchs = 16;

bool parseSlice(const ByteSource& src, uint64_t base, uint64_t length, MachOSlice& out,
                std::string* error) {
    uint8_t hdr[32];
    if (length < 28 || !src.read(base, hdr, 28)) {
        *error = "file is too small for a Mach-O header";
        return false;
    }
    const uint32_t magic = le32(hdr);
    if (magic != kMhMagic && magic != kMhMagic64) {
        *error = "not a little-endian Mach-O image";
        return false;
    }
    out.is64 = magic == kMhMagic64;
    out.offset = base;
    out.cpuType = le32(hdr + 4);
    out.cpuSubType = le32(hdr + 8);
    out.fileType = le32(hdr + 12);
    out.loadCommandCount = le32(hdr + 16);
    const uint32_t sizeOfCmds = le32(hdr + 20);
    const size_t headerSize = out.is64 ? 32 : 28;

    if (sizeOfCmds > kMaxLoadCommandBytes || headerSize + sizeOfCmds > length) {
        *error = "load commands are out of range";
        return false;
    }
    auto cmds = readVector(src, base + headerSize, sizeOfCmds);
    if (!cmds) {
        *error = "cannot read load commands";
        return false;
    }

    size_t pos = 0;
    for (uint32_t i = 0; i < out.loadCommandCount; ++i) {
        if (pos + 8 > cmds->size()) break;
        const uint8_t* c = cmds->data() + pos;
        const uint32_t cmd = le32(c);
        const uint32_t cmdSize = le32(c + 4);
        if (cmdSize < 8 || pos + cmdSize > cmds->size()) break;

        switch (cmd) {
            case kLcMain:
            case kLcUnixThread:
                out.hasEntryPoint = true;
                break;
            case kLcEncryptionInfo:
            case kLcEncryptionInfo64:
                if (cmdSize >= 20) {
                    out.hasEncryptionInfo = true;
                    if (le32(c + 16) != 0) out.encrypted = true;
                }
                break;
            case kLcBuildVersion:
                if (cmdSize >= 16 && !out.hasPlatform) {
                    out.hasPlatform = true;
                    out.platform = le32(c + 8);
                    out.minOs = le32(c + 12);
                }
                break;
            case kLcVersionMinIphoneOs:
                if (cmdSize >= 12 && !out.hasPlatform) {
                    out.hasPlatform = true;
                    out.platform = 2;
                    out.minOs = le32(c + 8);
                }
                break;
            case kLcLoadDylib:
            case kLcLoadWeakDylib:
            case kLcReexportDylib:
            case kLcLoadUpwardDylib:
            case kLcLazyLoadDylib:
                if (cmdSize >= 24 && out.dylibs.size() < kMaxDylibs) {
                    const uint32_t nameOff = le32(c + 8);
                    if (nameOff < cmdSize) {
                        const char* s = reinterpret_cast<const char*>(c + nameOff);
                        const size_t maxLen = cmdSize - nameOff;
                        out.dylibs.emplace_back(s, strnlen(s, maxLen));
                    }
                }
                break;
            default:
                break;
        }
        pos += cmdSize;
    }
    return true;
}

}  // namespace

const MachOSlice* MachOInfo::preferred() const {
    const MachOSlice* best = nullptr;
    for (const auto& s : slices) {
        if (s.isArm64e()) return &s;
        if (s.isArm64() && !best) best = &s;
    }
    if (best) return best;
    return slices.empty() ? nullptr : &slices.front();
}

MachOInfo peekMachO(const ByteSource& src) {
    MachOInfo info;
    const uint64_t total = src.size();
    uint8_t head[8];
    if (total < 8 || !src.read(0, head, 8)) {
        info.error = "file is too small";
        return info;
    }

    const uint32_t beMagic = be32(head);
    const uint32_t beCount = be32(head + 4);
    // 0xCAFEBABE is also the Java class-file magic; real fat headers have few archs.
    if ((beMagic == kFatMagic || beMagic == kFatMagic64) && beCount >= 1 && beCount <= kMaxFatArchs) {
        info.fat = true;
        const bool is64 = beMagic == kFatMagic64;
        const size_t entrySize = is64 ? 32 : 20;
        auto table = readVector(src, 8, entrySize * beCount);
        if (!table) {
            info.error = "truncated fat header";
            return info;
        }
        for (uint32_t i = 0; i < beCount; ++i) {
            const uint8_t* e = table->data() + i * entrySize;
            const uint64_t off = is64 ? be64(e + 8) : be32(e + 8);
            const uint64_t size = is64 ? be64(e + 16) : be32(e + 12);
            if (off > total || size > total - off) continue;
            MachOSlice slice;
            std::string err;
            if (parseSlice(src, off, size, slice, &err)) {
                info.slices.push_back(std::move(slice));
            }
        }
        info.valid = !info.slices.empty();
        if (!info.valid) info.error = "no readable Mach-O slice in the fat file";
        return info;
    }

    MachOSlice slice;
    if (parseSlice(src, 0, total, slice, &info.error)) {
        info.slices.push_back(std::move(slice));
        info.valid = true;
        info.error.clear();
    }
    return info;
}

const char* cpuName(uint32_t cpuType, uint32_t cpuSubType) {
    switch (cpuType) {
        case kCpuTypeArm64:
            return (cpuSubType & 0x00FFFFFF) == 2 ? "arm64e" : "arm64";
        case kCpuTypeArm:
            return "armv7";
        case kCpuTypeX86_64:
            return "x86_64";
        case 7:
            return "i386";
        default:
            return "unknown";
    }
}

const char* fileTypeName(uint32_t fileType) {
    switch (fileType) {
        case 1: return "object";
        case 2: return "executable";
        case 3: return "fvmlib";
        case 4: return "core";
        case 5: return "preload";
        case 6: return "dylib";
        case 7: return "dylinker";
        case 8: return "bundle";
        case 9: return "dylib stub";
        case 10: return "dsym";
        case 11: return "kext bundle";
        case 12: return "fileset (kernelcache)";
        default: return "unknown";
    }
}

std::string formatVersion(uint32_t encoded) {
    const uint32_t major = encoded >> 16;
    const uint32_t minor = (encoded >> 8) & 0xFF;
    const uint32_t patch = encoded & 0xFF;
    std::string s = std::to_string(major) + "." + std::to_string(minor);
    if (patch != 0) s += "." + std::to_string(patch);
    return s;
}

}  // namespace ilayer::analysis
