// Stage 3: maps an ARM64 Mach-O image into memory and applies its fixups.
//
// What this does: reserves address space, copies the segments, performs rebases
// and binds (classic dyld opcode streams and chained fixups), resolves imports
// through a SymbolResolver, and sets final page protections. Imports nobody can
// provide are bound to addresses inside a PROT_NONE "trap" region, so loading
// always succeeds and a call to a missing function faults with a clear name.
//
// What this does not do: run initializers, load dependent libraries, support
// arm64e (pointer authentication), thread-local variables or Objective-C setup.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "../analysis/bytes.h"
#include "../analysis/macho_peek.h"

namespace ilayer::loader {

class SymbolResolver {
public:
    virtual ~SymbolResolver() = default;
    // Returns the address to bind for `symbol` (e.g. "_puts") imported from `library`
    // (install name, or "" for flat lookups), or nullptr when it is not provided.
    virtual void* resolve(const std::string& library, const std::string& symbol) = 0;
};

struct UnresolvedImport {
    std::string library;
    std::string symbol;
    uintptr_t trapAddress = 0;
};

struct LoadStats {
    size_t segments = 0;
    size_t rebases = 0;
    size_t binds = 0;
    size_t lazyBinds = 0;
    bool chained = false;
    size_t resolvedImports = 0;    // distinct symbols bound to real code
    size_t unresolvedImports = 0;  // distinct symbols bound to traps
};

class LoadedImage {
public:
    ~LoadedImage();
    LoadedImage(const LoadedImage&) = delete;
    LoadedImage& operator=(const LoadedImage&) = delete;

    uintptr_t base() const { return base_; }          // address of the first mapped segment
    uint64_t slide() const { return slide_; }         // base - preferred vmaddr
    size_t mappedSize() const { return span_; }
    bool hasMain() const { return hasMain_; }
    void* entryPoint() const { return hasMain_ ? reinterpret_cast<void*>(base_ + entryOffset_) : nullptr; }
    const LoadStats& stats() const { return stats_; }
    const std::vector<UnresolvedImport>& unresolved() const { return unresolved_; }
    const std::vector<std::string>& dylibs() const { return dylibs_; }

    // Address of a defined symbol (e.g. "_main", "_gptr"), or nullptr.
    void* findSymbol(const std::string& name) const;

    // Describes an address for crash reports: "unresolved import _foo",
    // "image+0x1234" or "" when it is not inside this image.
    std::string describeAddress(uintptr_t addr) const;

private:
    friend std::unique_ptr<LoadedImage> loadImage(const analysis::ByteSource&, const analysis::MachOSlice&, SymbolResolver&, std::string*);
    LoadedImage() = default;

    uintptr_t mapStart_ = 0;
    size_t mapLen_ = 0;
    uintptr_t base_ = 0;
    size_t span_ = 0;
    uint64_t slide_ = 0;
    bool hasMain_ = false;
    uint64_t entryOffset_ = 0;
    uintptr_t trapBase_ = 0;
    size_t trapLen_ = 0;
    LoadStats stats_;
    std::vector<UnresolvedImport> unresolved_;
    std::vector<std::string> dylibs_;
    std::map<std::string, uint64_t> symbols_;  // unslid addresses
};

// Loads `slice` of `src`. On failure returns nullptr and describes the problem in `error`.
std::unique_ptr<LoadedImage> loadImage(const analysis::ByteSource& src, const analysis::MachOSlice& slice, SymbolResolver& resolver,
                                       std::string* error);

}  // namespace ilayer::loader
