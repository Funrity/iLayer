// Stage 2: deep, read-only analysis of one Mach-O slice. Nothing is mapped or
// executed; the result says what the binary is made of and what it needs from
// the system (linked libraries, imported functions, Objective-C classes), which
// is exactly the list of things later stages have to provide.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "bytes.h"
#include "macho_peek.h"

namespace ilayer::analysis {

struct MachOSection {
    std::string name;  // "__text"
    uint64_t addr = 0;
    uint64_t size = 0;
    uint32_t offset = 0;
    uint32_t flags = 0;
};

struct MachOSegment {
    std::string name;  // "__TEXT"
    uint64_t vmAddr = 0;
    uint64_t vmSize = 0;
    uint64_t fileOff = 0;
    uint64_t fileSize = 0;
    std::string prot;  // "r-x"
    std::vector<MachOSection> sections;
};

struct MachODylib {
    std::string name;
    std::string kind;  // load, weak, reexport, upward, lazy
    uint32_t currentVersion = 0;
};

// Imported symbols grouped by the library that provides them.
struct MachOImportGroup {
    std::string library;  // install name, or "(flat lookup)" / "(main executable)"
    uint32_t count = 0;
    std::vector<std::string> sample;  // first names (capped)
};

struct MachODetail {
    bool valid = false;
    std::string error;

    std::string arch;
    std::string fileType;
    std::vector<std::string> flags;
    uint32_t loadCommandCount = 0;
    uint32_t loadCommandBytes = 0;
    std::vector<std::string> loadCommands;  // distinct names in file order

    std::string uuid;
    std::string sourceVersion;
    std::string platform;  // "iOS", ...
    std::string minOs;
    std::string sdk;
    bool hasEntry = false;
    uint64_t entryOffset = 0;
    uint64_t stackSize = 0;
    bool encrypted = false;
    bool hasCodeSignature = false;
    uint32_t codeSignatureSize = 0;
    bool chainedFixups = false;  // LC_DYLD_CHAINED_FIXUPS (iOS 15+ style)
    bool dyldInfo = false;       // LC_DYLD_INFO (classic bind / rebase opcodes)

    std::vector<MachOSegment> segments;
    uint64_t textSize = 0;  // sum of __text sections
    std::vector<MachODylib> dylibs;
    std::vector<std::string> rpaths;

    // Symbols.
    bool symbolsRead = false;
    uint32_t symbolCount = 0;
    uint32_t undefinedCount = 0;
    std::vector<MachOImportGroup> imports;     // sorted by count, descending
    std::vector<std::string> importedClasses;  // _OBJC_CLASS_$_X (names only, capped)
    uint32_t importedClassCount = 0;
    // Every distinct imported symbol (uncapped, bounded by kMaxImportedSymbols);
    // used for cross-app statistics, not serialized.
    std::vector<std::string> allImportedFunctions;
    std::vector<std::string> allImportedClasses;

    // Objective-C / Swift metadata (from section contents).
    uint32_t objcClassCount = 0;      // __objc_classlist entries
    uint32_t objcCategoryCount = 0;   // __objc_catlist entries
    uint32_t objcProtocolCount = 0;   // __objc_protolist entries
    uint32_t objcSelectorCount = 0;   // strings in __objc_methname
    std::vector<std::string> objcClassNames;  // __objc_classname (capped; may include protocol names)
    bool hasObjc = false;
    bool hasSwift = false;
    uint32_t swiftTypeCount = 0;      // __swift5_types entries (4 bytes each)
    uint32_t swiftProtocolCount = 0;  // __swift5_protos entries
    std::vector<std::string> swiftLibs;  // linked libswift*.dylib install names

    std::vector<std::string> notes;  // limits hit, things skipped
};

constexpr size_t kMaxImportedSymbols = 20000;

// Analyzes `slice` of `src`. Never throws; failures are described in `error`.
MachODetail analyzeMachO(const ByteSource& src, const MachOSlice& slice);

}  // namespace ilayer::analysis
