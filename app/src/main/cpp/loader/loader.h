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
#include <functional>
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
    bool dataZero = false;  // bound to a zero-filled page (looks like a data symbol) instead of a call trap
};

struct LoadStats {
    size_t segments = 0;
    size_t rebases = 0;
    size_t binds = 0;
    size_t lazyBinds = 0;
    bool chained = false;
    size_t resolvedImports = 0;    // distinct symbols bound to real code
    size_t unresolvedImports = 0;  // distinct symbols bound to traps
    size_t pacPatched = 0;         // arm64e: PAuth instructions rewritten into plain ones
    size_t pacUnpatchable = 0;
    std::string firstUnpatchable;
};

extern uintptr_t g_tlvInit;
extern size_t g_tlvInitSize, g_tlvTotal;
extern uint8_t* g_tlvBlock;
extern unsigned g_tlvGen;

struct SectionInfo {
    std::string segment;  // "__DATA"
    std::string name;     // "__objc_classlist"
    uintptr_t addr = 0;   // address in this process
    uint64_t size = 0;
};

class LoadedImage;

// Called after all fixups are applied and before the final page protections are
// set, i.e. while every segment is still writable. Return false to abort the load.
using FixupHook = std::function<bool(LoadedImage&, std::string&)>;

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

    const std::vector<SectionInfo>& sections() const { return sections_; }
    const SectionInfo* findSection(const std::string& segment, const std::string& name) const;
    // Section by name in any segment (the first match).
    const SectionInfo* findSection(const std::string& name) const;
    bool contains(const void* p, size_t n) const {
        const uintptr_t a = reinterpret_cast<uintptr_t>(p);
        return a >= base_ && a - base_ <= span_ && n <= span_ - (a - base_);
    }
    uint64_t id() const { return id_; }
    // Runs `fn` when the image is unmapped (before the memory goes away).
    void addUnloadCallback(std::function<void()> fn) { unload_.push_back(std::move(fn)); }
    // Runs on the guest thread right before main (for example Objective-C +load).
    void addStartupHook(std::function<void()> fn) { startup_.push_back(std::move(fn)); }
    // Same, but before the hooks added so far (initializers of the libraries this program depends on).
    void addStartupHookFirst(std::function<void()> fn) { startup_.insert(startup_.begin(), std::move(fn)); }
    void runStartupHooks() const { for (const auto& f : startup_) f(); }

    // Address of a defined symbol (e.g. "_main", "_gptr"), or nullptr.
    void* findSymbol(const std::string& name) const;

    // Describes an address for crash reports: "unresolved import _foo",
    // "image+0x1234" or "" when it is not inside this image.
    std::string describeAddress(uintptr_t addr) const;
    // Same, but only for addresses inside this image (no lookup in other images).
    std::string describeOwn(uintptr_t addr) const;

private:
    friend std::unique_ptr<LoadedImage> loadImage(const analysis::ByteSource&, const analysis::MachOSlice&, SymbolResolver&, std::string*, FixupHook);
    LoadedImage() = default;

    uintptr_t mapStart_ = 0;
    size_t mapLen_ = 0;
    uintptr_t base_ = 0;
    size_t span_ = 0;
    uint64_t slide_ = 0;
    bool hasMain_ = false;
    uint64_t entryOffset_ = 0;
    uintptr_t zeroBase_ = 0;  // readable, zero-filled page that unresolved non-lazy (data) imports point to
    uintptr_t trapBase_ = 0;
    size_t trapLen_ = 0;
    LoadStats stats_;
    std::vector<UnresolvedImport> unresolved_;
    std::vector<std::string> dylibs_;
    std::map<std::string, uint64_t> symbols_;  // unslid addresses
    std::vector<SectionInfo> sections_;
    std::vector<std::function<void()>> unload_;
    std::vector<std::function<void()>> startup_;
    uint64_t id_ = 0;
};

// Loads `slice` of `src`. On failure returns nullptr and describes the problem in `error`.
std::unique_ptr<LoadedImage> loadImage(const analysis::ByteSource& src, const analysis::MachOSlice& slice, SymbolResolver& resolver,
                                       std::string* error, FixupHook hook = {});

}  // namespace ilayer::loader
