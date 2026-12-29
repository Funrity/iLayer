#include "macho_detail.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>

namespace ilayer::analysis {

namespace {

constexpr size_t kMaxLoadCommandBytes = 1u << 20;
constexpr uint32_t kMaxSegments = 64;
constexpr uint32_t kMaxSectionsPerSegment = 128;
constexpr size_t kMaxSampleNames = 40;
constexpr size_t kMaxClassNames = 60;
constexpr size_t kMaxImportedClassNames = 80;
constexpr uint32_t kMaxSymbolsScanned = 600000;
constexpr uint64_t kMaxStrtabBytes = 16u << 20;
constexpr uint64_t kMaxSectionScan = 16u << 20;
constexpr size_t kMaxNameLen = 512;

const char* lcName(uint32_t cmd, char* buf, size_t n) {
    switch (cmd) {
        case 0x1: return "LC_SEGMENT";
        case 0x2: return "LC_SYMTAB";
        case 0x5: return "LC_UNIXTHREAD";
        case 0xB: return "LC_DYSYMTAB";
        case 0xC: return "LC_LOAD_DYLIB";
        case 0xD: return "LC_ID_DYLIB";
        case 0xE: return "LC_LOAD_DYLINKER";
        case 0x19: return "LC_SEGMENT_64";
        case 0x1B: return "LC_UUID";
        case 0x1D: return "LC_CODE_SIGNATURE";
        case 0x1E: return "LC_SEGMENT_SPLIT_INFO";
        case 0x20: return "LC_LAZY_LOAD_DYLIB";
        case 0x21: return "LC_ENCRYPTION_INFO";
        case 0x22: return "LC_DYLD_INFO";
        case 0x80000022: return "LC_DYLD_INFO_ONLY";
        case 0x24: return "LC_VERSION_MIN_MACOSX";
        case 0x25: return "LC_VERSION_MIN_IPHONEOS";
        case 0x26: return "LC_FUNCTION_STARTS";
        case 0x27: return "LC_DYLD_ENVIRONMENT";
        case 0x80000028: return "LC_MAIN";
        case 0x29: return "LC_DATA_IN_CODE";
        case 0x2A: return "LC_SOURCE_VERSION";
        case 0x2B: return "LC_DYLIB_CODE_SIGN_DRS";
        case 0x2C: return "LC_ENCRYPTION_INFO_64";
        case 0x2D: return "LC_LINKER_OPTION";
        case 0x2E: return "LC_LINKER_OPTIMIZATION_HINT";
        case 0x2F: return "LC_VERSION_MIN_TVOS";
        case 0x30: return "LC_VERSION_MIN_WATCHOS";
        case 0x31: return "LC_NOTE";
        case 0x32: return "LC_BUILD_VERSION";
        case 0x80000018: return "LC_LOAD_WEAK_DYLIB";
        case 0x8000001C: return "LC_RPATH";
        case 0x8000001F: return "LC_REEXPORT_DYLIB";
        case 0x80000023: return "LC_LOAD_UPWARD_DYLIB";
        case 0x80000033: return "LC_DYLD_EXPORTS_TRIE";
        case 0x80000034: return "LC_DYLD_CHAINED_FIXUPS";
        default:
            std::snprintf(buf, n, "LC_0x%X", cmd);
            return buf;
    }
}

std::string protString(uint32_t p) {
    std::string s = "---";
    if (p & 1) s[0] = 'r';
    if (p & 2) s[1] = 'w';
    if (p & 4) s[2] = 'x';
    return s;
}

std::string fixedString(const uint8_t* p, size_t max) { return std::string(reinterpret_cast<const char*>(p), strnlen(reinterpret_cast<const char*>(p), max)); }

std::string platformName(uint32_t p) {
    switch (p) {
        case 1: return "macOS";
        case 2: return "iOS";
        case 3: return "tvOS";
        case 4: return "watchOS";
        case 5: return "bridgeOS";
        case 6: return "Mac Catalyst";
        case 7: return "iOS Simulator";
        case 8: return "tvOS Simulator";
        case 9: return "watchOS Simulator";
        case 11: return "visionOS";
        default: return "platform " + std::to_string(p);
    }
}

// Copies a C string at the load-command offset `off`, bounds-checked against cmdSize.
std::string lcString(const uint8_t* c, uint32_t cmdSize, uint32_t off) {
    if (off >= cmdSize) return {};
    return fixedString(c + off, cmdSize - off);
}

// Splits a section made of NUL-terminated strings; calls f for each (stops if f returns false).
template <typename F>
bool forEachCString(const ByteSource& src, uint64_t offset, uint64_t size, F f) {
    constexpr size_t kChunk = 1u << 16;
    std::vector<uint8_t> buf;
    std::string cur;
    uint64_t done = 0;
    const uint64_t limit = std::min<uint64_t>(size, kMaxSectionScan);
    while (done < limit) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(kChunk, limit - done));
        buf.resize(n);
        if (!src.read(offset + done, buf.data(), n)) return false;
        for (size_t i = 0; i < n; ++i) {
            if (buf[i] == 0) {
                if (!cur.empty() && !f(cur)) return true;
                cur.clear();
            } else if (cur.size() < kMaxNameLen) {
                cur.push_back(static_cast<char>(buf[i]));
            }
        }
        done += n;
    }
    return true;
}

}  // namespace

MachODetail analyzeMachO(const ByteSource& src, const MachOSlice& slice) {
    MachODetail d;
    d.arch = cpuName(slice.cpuType, slice.cpuSubType);
    d.fileType = fileTypeName(slice.fileType);
    if (!slice.is64) {
        d.error = "32-bit Mach-O: detailed analysis supports 64-bit slices only";
        return d;
    }
    const uint64_t base = slice.offset;
    uint8_t hdr[32];
    if (!src.read(base, hdr, 32)) {
        d.error = "cannot read the Mach-O header";
        return d;
    }
    d.loadCommandCount = le32(hdr + 16);
    d.loadCommandBytes = le32(hdr + 20);
    const uint32_t flags = le32(hdr + 24);
    static const std::pair<uint32_t, const char*> kFlags[] = {
        {0x1, "NOUNDEFS"},          {0x4, "DYLDLINK"},      {0x80, "TWOLEVEL"},          {0x8000, "WEAK_DEFINES"},
        {0x10000, "BINDS_TO_WEAK"}, {0x20000, "ALLOW_STACK_EXECUTION"}, {0x200000, "PIE"},
        {0x1000000, "NO_HEAP_EXECUTION"}, {0x2000000, "APP_EXTENSION_SAFE"}};
    for (const auto& f : kFlags)
        if (flags & f.first) d.flags.push_back(f.second);

    if (d.loadCommandBytes > kMaxLoadCommandBytes) {
        d.error = "load commands are too large";
        return d;
    }
    auto cmds = readVector(src, base + 32, d.loadCommandBytes);
    if (!cmds) {
        d.error = "cannot read the load commands";
        return d;
    }

    // Symbol table location, filled while walking the load commands.
    uint32_t symoff = 0, nsyms = 0, stroff = 0, strsize = 0;
    bool haveDysym = false;
    uint32_t iundef = 0, nundef = 0;
    std::vector<std::string> libraryByOrdinal;  // index 0 = ordinal 1
    std::set<std::string> lcSeen;

    size_t pos = 0;
    for (uint32_t i = 0; i < d.loadCommandCount; ++i) {
        if (pos + 8 > cmds->size()) {
            d.notes.push_back("load command table ends early");
            break;
        }
        const uint8_t* c = cmds->data() + pos;
        const uint32_t cmd = le32(c);
        const uint32_t sz = le32(c + 4);
        if (sz < 8 || pos + sz > cmds->size()) {
            d.notes.push_back("a load command has an invalid size");
            break;
        }
        char nb[24];
        const std::string name = lcName(cmd, nb, sizeof(nb));
        if (lcSeen.insert(name).second && d.loadCommands.size() < 64) d.loadCommands.push_back(name);

        switch (cmd) {
            case 0x19: {  // LC_SEGMENT_64
                if (sz < 72 || d.segments.size() >= kMaxSegments) break;
                MachOSegment seg;
                seg.name = fixedString(c + 8, 16);
                seg.vmAddr = le64(c + 24);
                seg.vmSize = le64(c + 32);
                seg.fileOff = le64(c + 40);
                seg.fileSize = le64(c + 48);
                seg.prot = protString(le32(c + 60));
                const uint32_t nsects = le32(c + 64);
                for (uint32_t s = 0; s < nsects && s < kMaxSectionsPerSegment; ++s) {
                    const size_t so = 72 + static_cast<size_t>(s) * 80;
                    if (so + 80 > sz) break;
                    const uint8_t* p = c + so;
                    MachOSection sec;
                    sec.name = fixedString(p, 16);
                    sec.addr = le64(p + 32);
                    sec.size = le64(p + 40);
                    sec.offset = le32(p + 48);
                    sec.flags = le32(p + 64);
                    const std::string segOfSec = fixedString(p + 16, 16);
                    if (sec.name == "__text" && segOfSec == "__TEXT") d.textSize += sec.size;
                    if (sec.name.rfind("__swift", 0) == 0) d.hasSwift = true;
                    seg.sections.push_back(std::move(sec));
                }
                d.segments.push_back(std::move(seg));
                break;
            }
            case 0x2:  // LC_SYMTAB
                if (sz >= 24) {
                    symoff = le32(c + 8);
                    nsyms = le32(c + 12);
                    stroff = le32(c + 16);
                    strsize = le32(c + 20);
                }
                break;
            case 0xB:  // LC_DYSYMTAB
                if (sz >= 64) {
                    haveDysym = true;
                    iundef = le32(c + 24);
                    nundef = le32(c + 28);
                }
                break;
            case 0x1B:  // LC_UUID
                if (sz >= 24) {
                    char buf[48];
                    const uint8_t* u = c + 8;
                    std::snprintf(buf, sizeof(buf), "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", u[0], u[1], u[2], u[3],
                                  u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
                    d.uuid = buf;
                }
                break;
            case 0x2A:  // LC_SOURCE_VERSION (A.B.C.D.E packed 24.10.10.10.10)
                if (sz >= 16) {
                    const uint64_t v = le64(c + 8);
                    d.sourceVersion = std::to_string(v >> 40) + "." + std::to_string((v >> 30) & 0x3FF) + "." + std::to_string((v >> 20) & 0x3FF) +
                                      "." + std::to_string((v >> 10) & 0x3FF) + "." + std::to_string(v & 0x3FF);
                }
                break;
            case 0x80000028:  // LC_MAIN
                if (sz >= 24) {
                    d.hasEntry = true;
                    d.entryOffset = le64(c + 8);
                    d.stackSize = le64(c + 16);
                }
                break;
            case 0x5:  // LC_UNIXTHREAD
                d.hasEntry = true;
                break;
            case 0x32:  // LC_BUILD_VERSION
                if (sz >= 20) {
                    d.platform = platformName(le32(c + 8));
                    d.minOs = formatVersion(le32(c + 12));
                    d.sdk = formatVersion(le32(c + 16));
                }
                break;
            case 0x25:  // LC_VERSION_MIN_IPHONEOS
                if (sz >= 16 && d.platform.empty()) {
                    d.platform = "iOS";
                    d.minOs = formatVersion(le32(c + 8));
                    d.sdk = formatVersion(le32(c + 12));
                }
                break;
            case 0x21:
            case 0x2C:
                if (sz >= 20 && le32(c + 16) != 0) d.encrypted = true;
                break;
            case 0x1D:  // LC_CODE_SIGNATURE
                if (sz >= 16) {
                    d.hasCodeSignature = true;
                    d.codeSignatureSize = le32(c + 12);
                }
                break;
            case 0x22:
            case 0x80000022:
                d.dyldInfo = true;
                break;
            case 0x80000034:
                d.chainedFixups = true;
                break;
            case 0x8000001C:  // LC_RPATH
                if (sz >= 12 && d.rpaths.size() < 16) d.rpaths.push_back(lcString(c, sz, le32(c + 8)));
                break;
            case 0xC:
            case 0x80000018:
            case 0x8000001F:
            case 0x80000023:
            case 0x20:
                if (sz >= 24) {
                    MachODylib lib;
                    lib.name = lcString(c, sz, le32(c + 8));
                    lib.currentVersion = le32(c + 16);
                    lib.kind = cmd == 0xC ? "load" : cmd == 0x80000018 ? "weak" : cmd == 0x8000001F ? "reexport" : cmd == 0x20 ? "lazy" : "upward";
                    libraryByOrdinal.push_back(lib.name);  // ordinals count every dylib command
                    if (d.dylibs.size() < 128) d.dylibs.push_back(std::move(lib));
                }
                break;
            default:
                break;
        }
        pos += sz;
    }
    d.valid = true;

    // ---------------------------------------------------------------- symbols --
    if (nsyms > 0 && symoff != 0 && stroff != 0) {
        d.symbolCount = nsyms;
        uint32_t first = 0, count = nsyms;
        if (haveDysym && nundef > 0 && iundef <= nsyms && nundef <= nsyms - iundef) {
            first = iundef;
            count = nundef;
        } else if (haveDysym) {
            count = 0;  // dysymtab says there are no undefined symbols
        } else if (count > kMaxSymbolsScanned) {
            count = kMaxSymbolsScanned;
            d.notes.push_back("symbol table is large; only the first " + std::to_string(kMaxSymbolsScanned) + " symbols were scanned");
        }
        constexpr uint32_t kMaxUndef = 200000;
        if (count > kMaxUndef) {
            count = kMaxUndef;
            d.notes.push_back("more than " + std::to_string(kMaxUndef) + " imported symbols; the list is truncated");
        }
        std::optional<std::vector<uint8_t>> nl;
        if (count > 0) nl = readVector(src, base + symoff + static_cast<uint64_t>(first) * 16, static_cast<size_t>(count) * 16);
        std::vector<uint8_t> strtab;
        bool haveStr = false;
        if (strsize > 0 && strsize <= kMaxStrtabBytes) {
            if (auto st = readVector(src, base + stroff, strsize)) {
                strtab = std::move(*st);
                haveStr = true;
            }
        }
        auto nameAt = [&](uint32_t strx) -> std::string {
            if (strx >= strsize) return {};
            if (haveStr) return fixedString(strtab.data() + strx, std::min<size_t>(kMaxNameLen, strtab.size() - strx));
            uint8_t tmp[kMaxNameLen];
            const size_t n = std::min<uint64_t>(kMaxNameLen, strsize - strx);
            if (!src.read(base + stroff + strx, tmp, n)) return {};
            return fixedString(tmp, n);
        };

        if (count > 0 && !nl) {
            d.notes.push_back("the symbol table could not be read");
        } else if (count > 0 || haveDysym) {
            d.symbolsRead = true;
            std::map<uint32_t, MachOImportGroup> groups;  // key: ordinal
            std::set<std::string> funcs, classes;
            for (uint32_t i = 0; i < count; ++i) {
                const uint8_t* e = nl->data() + static_cast<size_t>(i) * 16;
                const uint8_t type = e[4];
                if ((type & 0xE0) != 0 || (type & 0x0E) != 0 || !(type & 0x01)) continue;  // stab / not undefined external
                const std::string sym = nameAt(le32(e));
                if (sym.empty()) continue;
                ++d.undefinedCount;
                const uint32_t ordinal = (le16(e + 6) >> 8) & 0xFF;
                auto& g = groups[ordinal];
                if (g.library.empty()) {
                    if (ordinal == 0xFE) g.library = "(flat lookup)";
                    else if (ordinal == 0xFF) g.library = "(main executable)";
                    else if (ordinal == 0) g.library = "(this image)";
                    else if (ordinal <= libraryByOrdinal.size()) g.library = libraryByOrdinal[ordinal - 1];
                    else g.library = "(unknown library " + std::to_string(ordinal) + ")";
                }
                if (sym.rfind("_OBJC_CLASS_$_", 0) == 0) {
                    const std::string cls = sym.substr(14);
                    if (classes.insert(cls).second) {
                        ++d.importedClassCount;
                        if (d.importedClasses.size() < kMaxImportedClassNames) d.importedClasses.push_back(cls);
                    }
                    ++g.count;
                    continue;
                }
                ++g.count;
                if (g.sample.size() < kMaxSampleNames) g.sample.push_back(sym);
                if (sym.rfind("_OBJC_METACLASS_$_", 0) != 0 && sym.rfind("_OBJC_EHTYPE_$_", 0) != 0 && funcs.size() < kMaxImportedSymbols) funcs.insert(sym);
            }
            for (auto& [ord, g] : groups) d.imports.push_back(std::move(g));
            std::stable_sort(d.imports.begin(), d.imports.end(), [](const MachOImportGroup& a, const MachOImportGroup& b) { return a.count > b.count; });
            d.allImportedFunctions.assign(funcs.begin(), funcs.end());
            d.allImportedClasses.assign(classes.begin(), classes.end());
        }
    } else {
        d.notes.push_back("no symbol table (fully stripped binary)");
    }

    // ------------------------------------------------------- ObjC / Swift data --
    auto findSection = [&](const char* name) -> const MachOSection* {
        for (const auto& seg : d.segments)
            for (const auto& sec : seg.sections)
                if (sec.name == name) return &sec;
        return nullptr;
    };
    auto pointerCount = [&](const char* name) -> uint32_t {
        const MachOSection* s = findSection(name);
        if (!s) return 0;
        d.hasObjc = true;
        return static_cast<uint32_t>(std::min<uint64_t>(s->size / 8, 0xFFFFFFFFu));
    };
    d.objcClassCount = pointerCount("__objc_classlist");
    d.objcCategoryCount = pointerCount("__objc_catlist");
    d.objcProtocolCount = pointerCount("__objc_protolist");
    if (const MachOSection* s = findSection("__objc_classname"); s && s->offset != 0) {
        d.hasObjc = true;
        forEachCString(src, base + s->offset, s->size, [&](const std::string& n) {
            d.objcClassNames.push_back(n);
            return d.objcClassNames.size() < kMaxClassNames;
        });
    }
    if (const MachOSection* s = findSection("__objc_methname"); s && s->offset != 0) {
        d.hasObjc = true;
        if (s->size > kMaxSectionScan) d.notes.push_back("selector list is large; the selector count is a lower bound");
        forEachCString(src, base + s->offset, s->size, [&](const std::string&) {
            ++d.objcSelectorCount;
            return true;
        });
    }
    if (const MachOSection* s = findSection("__swift5_types")) d.swiftTypeCount = static_cast<uint32_t>(std::min<uint64_t>(s->size / 4, 0xFFFFFFFFu));
    if (const MachOSection* s = findSection("__swift5_protos")) d.swiftProtocolCount = static_cast<uint32_t>(std::min<uint64_t>(s->size / 4, 0xFFFFFFFFu));
    for (const auto& lib : d.dylibs) {
        if (lib.name.find("libswift") != std::string::npos && d.swiftLibs.size() < 32) d.swiftLibs.push_back(lib.name);
        if (lib.name.find("libobjc") != std::string::npos) d.hasObjc = true;
        if (lib.name.find("libswift") != std::string::npos) d.hasSwift = true;
    }
    return d;
}

}  // namespace ilayer::analysis
