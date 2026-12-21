#include "loader.h"

#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace ilayer::loader {

using analysis::ByteSource;
using analysis::MachOSlice;

namespace {

constexpr uint64_t kPage = 16384;  // Darwin arm64 page size: segments are aligned to this
constexpr uint64_t kMaxSpan = 1ull << 30;
constexpr size_t kMaxTraps = 4096;
constexpr size_t kTrapStride = 16;
constexpr size_t kMaxSymbols = 200000;

uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
uint64_t rd64(const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
uint16_t rd16(const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; }

uint64_t alignUp(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

struct RawSection {
    std::string segment, name;
    uint64_t addr = 0, size = 0;
};

struct Segment {
    std::string name;
    uint64_t vmAddr = 0, vmSize = 0, fileOff = 0, fileSize = 0;
    uint32_t initProt = 0;
    bool mapped = false;
};

struct Ctx {
    const ByteSource* src = nullptr;
    SymbolResolver* resolver = nullptr;
    LoadedImage* img = nullptr;
    uint8_t* mem = nullptr;  // == base
    uint64_t lowAddr = 0;    // vmaddr of the first mapped segment
    uint64_t span = 0;
    std::vector<Segment> segs;
    std::vector<RawSection> rawSections;
    std::vector<std::string> dylibs;
    std::string error;
    std::map<std::string, uintptr_t> traps;
    std::vector<UnresolvedImport>* unresolved = nullptr;
    uintptr_t trapBase = 0;
    LoadStats* stats = nullptr;
    std::map<std::string, void*> resolvedCache;
    uint64_t slide = 0;

    bool fail(const std::string& m) { if (error.empty()) error = m; return false; }

    // Pointer to guest memory for [vmaddr, vmaddr + n), or nullptr when out of range.
    uint8_t* at(uint64_t vmaddr, size_t n) const {
        if (vmaddr < lowAddr) return nullptr;
        const uint64_t off = vmaddr - lowAddr;
        if (off > span || n > span - off) return nullptr;
        return mem + off;
    }
    uint8_t* atOffset(uint64_t off, size_t n) const {  // offset from the image base
        if (off > span || n > span - off) return nullptr;
        return mem + off;
    }

    std::string libraryName(int64_t ordinal) const {
        if (ordinal >= 1 && static_cast<size_t>(ordinal) <= dylibs.size()) return dylibs[static_cast<size_t>(ordinal) - 1];
        return "";
    }

    // Address to store for an import; unknown symbols get a unique trap address.
    bool importAddress(int64_t ordinal, const std::string& sym, bool weak, uint64_t* out) {
        const std::string lib = libraryName(ordinal);
        const std::string key = lib + "\x01" + sym;
        void* p = nullptr;
        auto it = resolvedCache.find(key);
        if (it != resolvedCache.end()) {
            p = it->second;
        } else {
            p = resolver->resolve(lib, sym);
            resolvedCache[key] = p;
            if (p) ++stats->resolvedImports;
        }
        if (p) { *out = reinterpret_cast<uintptr_t>(p); return true; }
        if (weak) { *out = 0; return true; }  // dyld semantics: unresolved weak imports become null
        auto t = traps.find(key);
        if (t == traps.end()) {
            if (traps.size() >= kMaxTraps) return fail("too many unresolved imports");
            const uintptr_t addr = trapBase + traps.size() * kTrapStride;
            t = traps.emplace(key, addr).first;
            unresolved->push_back({lib, sym, addr});
            ++stats->unresolvedImports;
        }
        *out = t->second;
        return true;
    }
};

// ------------------------------------------------------------ opcode streams --

struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    bool more() const { return p < end; }
    uint8_t u8() { if (p >= end) { ok = false; return 0; } return *p++; }
    uint64_t uleb() {
        uint64_t r = 0;
        int shift = 0;
        for (;;) {
            if (p >= end) { ok = false; return r; }
            const uint8_t b = *p++;
            if (shift < 64) r |= static_cast<uint64_t>(b & 0x7F) << shift;
            shift += 7;
            if (!(b & 0x80)) break;
            if (shift > 70) { ok = false; return r; }
        }
        return r;
    }
    int64_t sleb() {
        int64_t r = 0;
        int shift = 0;
        uint8_t b;
        do {
            if (p >= end) { ok = false; return r; }
            b = *p++;
            if (shift < 64) r |= static_cast<int64_t>(b & 0x7F) << shift;
            shift += 7;
        } while ((b & 0x80) && shift < 70);
        if (shift < 64 && (b & 0x40)) r |= -(static_cast<int64_t>(1) << shift);
        return r;
    }
    std::string cstr() {
        std::string s;
        while (p < end && *p) s.push_back(static_cast<char>(*p++));
        if (p < end) ++p; else ok = false;
        return s;
    }
};

bool segAddress(Ctx& c, int seg, uint64_t off, uint64_t* vmaddr) {
    if (seg < 0 || static_cast<size_t>(seg) >= c.segs.size()) return c.fail("fixup refers to a missing segment");
    *vmaddr = c.segs[static_cast<size_t>(seg)].vmAddr + off;
    return true;
}

bool storePointer(Ctx& c, uint64_t vmaddr, uint64_t value) {
    uint8_t* p = c.at(vmaddr, 8);
    if (!p) return c.fail("fixup address is outside the image");
    std::memcpy(p, &value, 8);
    return true;
}

bool addToPointer(Ctx& c, uint64_t vmaddr, uint64_t delta) {
    uint8_t* p = c.at(vmaddr, 8);
    if (!p) return c.fail("rebase address is outside the image");
    uint64_t v;
    std::memcpy(&v, p, 8);
    v += delta;
    std::memcpy(p, &v, 8);
    return true;
}

bool runRebase(Ctx& c, const uint8_t* data, size_t size) {
    Reader r{data, data + size};
    int seg = 0;
    uint64_t off = 0;
    int type = 1;
    uint64_t addr = 0;
    auto doRebase = [&]() -> bool {
        if (type != 1) return c.fail("unsupported rebase type");
        if (!segAddress(c, seg, off, &addr)) return false;
        if (!addToPointer(c, addr, c.slide)) return false;
        ++c.stats->rebases;
        return true;
    };
    while (r.more() && r.ok) {
        const uint8_t byte = r.u8();
        const uint8_t op = byte & 0xF0, imm = byte & 0x0F;
        switch (op) {
            case 0x00: return true;
            case 0x10: type = imm; break;
            case 0x20: seg = imm; off = r.uleb(); break;
            case 0x30: off += r.uleb(); break;
            case 0x40: off += static_cast<uint64_t>(imm) * 8; break;
            case 0x50:
                for (uint8_t i = 0; i < imm; ++i) { if (!doRebase()) return false; off += 8; }
                break;
            case 0x60: {
                const uint64_t n = r.uleb();
                for (uint64_t i = 0; i < n; ++i) { if (!doRebase()) return false; off += 8; }
                break;
            }
            case 0x70:
                if (!doRebase()) return false;
                off += 8 + r.uleb();
                break;
            case 0x80: {
                const uint64_t n = r.uleb(), skip = r.uleb();
                for (uint64_t i = 0; i < n; ++i) { if (!doRebase()) return false; off += 8 + skip; }
                break;
            }
            default: return c.fail("unknown rebase opcode");
        }
    }
    return r.ok || c.fail("truncated rebase stream");
}

// `lazy`: a lazy stream is a list of independent records separated by BIND_OPCODE_DONE.
bool runBind(Ctx& c, const uint8_t* data, size_t size, bool lazy) {
    Reader r{data, data + size};
    int64_t ordinal = 0;
    std::string sym;
    bool weakImport = false;
    int type = 1;
    int64_t addend = 0;
    int seg = 0;
    uint64_t off = 0;
    auto doBind = [&]() -> bool {
        uint64_t addr, target;
        if (!segAddress(c, seg, off, &addr)) return false;
        if (type != 1) return c.fail("unsupported bind type");
        if (ordinal == 0 && sym.empty()) return c.fail("bind without a symbol");
        if (!c.importAddress(ordinal, sym, weakImport, &target)) return false;
        if (!storePointer(c, addr, target + static_cast<uint64_t>(addend))) return false;
        lazy ? ++c.stats->lazyBinds : ++c.stats->binds;
        return true;
    };
    while (r.more() && r.ok) {
        const uint8_t byte = r.u8();
        const uint8_t op = byte & 0xF0, imm = byte & 0x0F;
        switch (op) {
            case 0x00:
                if (!lazy) return true;
                break;
            case 0x10: ordinal = imm; break;
            case 0x20: ordinal = static_cast<int64_t>(r.uleb()); break;
            case 0x30: ordinal = imm == 0 ? 0 : static_cast<int64_t>(static_cast<int8_t>(0xF0 | imm)); break;  // 0 self, -1 exe, -2 flat
            case 0x40: weakImport = (imm & 1) != 0; sym = r.cstr(); break;
            case 0x50: type = imm; break;
            case 0x60: addend = r.sleb(); break;
            case 0x70: seg = imm; off = r.uleb(); break;
            case 0x80: off += r.uleb(); break;
            case 0x90: if (!doBind()) return false; off += 8; break;
            case 0xA0: {
                if (!doBind()) return false;
                off += 8 + r.uleb();
                break;
            }
            case 0xB0:
                if (!doBind()) return false;
                off += 8 + static_cast<uint64_t>(imm) * 8;
                break;
            case 0xC0: {
                const uint64_t n = r.uleb(), skip = r.uleb();
                for (uint64_t i = 0; i < n; ++i) { if (!doBind()) return false; off += 8 + skip; }
                break;
            }
            default: return c.fail("unsupported bind opcode (threaded binds are arm64e only)");
        }
    }
    return r.ok || c.fail("truncated bind stream");
}

// ------------------------------------------------------------ chained fixups --

bool runChained(Ctx& c, const std::vector<uint8_t>& blob) {
    if (blob.size() < 28) return c.fail("chained fixups blob is too small");
    const uint8_t* b = blob.data();
    const uint32_t startsOff = rd32(b + 4), importsOff = rd32(b + 8), symbolsOff = rd32(b + 12);
    const uint32_t importsCount = rd32(b + 16), importsFormat = rd32(b + 20);
    if (rd32(b) != 0) return c.fail("unknown chained fixups version");
    if (startsOff > blob.size() - 4 || importsOff > blob.size() || symbolsOff > blob.size()) return c.fail("chained fixups header is invalid");

    // Import table -> resolved addresses.
    const size_t entrySize = importsFormat == 1 ? 4 : importsFormat == 2 ? 8 : importsFormat == 3 ? 16 : 0;
    if (entrySize == 0) return c.fail("unsupported chained imports format");
    if (importsCount > 100000 || static_cast<uint64_t>(importsOff) + static_cast<uint64_t>(importsCount) * entrySize > blob.size())
        return c.fail("chained imports table is out of range");
    std::vector<uint64_t> targets(importsCount);
    for (uint32_t i = 0; i < importsCount; ++i) {
        const uint8_t* e = b + importsOff + static_cast<size_t>(i) * entrySize;
        int64_t ordinal;
        bool weak;
        uint64_t nameOff, addend = 0;
        if (importsFormat == 3) {
            const uint64_t v = rd64(e);
            ordinal = static_cast<int16_t>(v & 0xFFFF);
            weak = (v >> 16) & 1;
            nameOff = v >> 32;
            addend = rd64(e + 8);
        } else {
            const uint32_t v = rd32(e);
            int64_t o = v & 0xFF;
            if (o > 0xF0) o -= 256;
            ordinal = o;
            weak = (v >> 8) & 1;
            nameOff = v >> 9;
            if (importsFormat == 2) addend = static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(rd32(e + 4))));
        }
        if (symbolsOff + nameOff >= blob.size()) return c.fail("chained import name is out of range");
        const char* name = reinterpret_cast<const char*>(b + symbolsOff + nameOff);
        const size_t maxLen = blob.size() - (symbolsOff + nameOff);
        std::string sym(name, strnlen(name, maxLen));
        uint64_t target;
        if (!c.importAddress(ordinal, sym, weak, &target)) return false;
        targets[i] = target + addend;
    }

    // Walk every chain.
    const uint8_t* starts = b + startsOff;
    const uint32_t segCount = rd32(starts);
    if (segCount > 256 || startsOff + 4 + static_cast<uint64_t>(segCount) * 4 > blob.size()) return c.fail("chained starts are out of range");
    for (uint32_t s = 0; s < segCount; ++s) {
        const uint32_t segInfoOff = rd32(starts + 4 + static_cast<size_t>(s) * 4);
        if (segInfoOff == 0) continue;
        if (static_cast<uint64_t>(startsOff) + segInfoOff + 22 > blob.size()) return c.fail("chained segment info is out of range");
        const uint8_t* si = starts + segInfoOff;
        const uint16_t pageSize = rd16(si + 4), format = rd16(si + 6);
        const uint64_t segOffset = rd64(si + 8);
        const uint16_t pageCount = rd16(si + 20);
        if (format != 2 && format != 6) return c.fail("chained fixup pointer format " + std::to_string(format) + " is not supported (arm64e formats need pointer authentication)");
        if (pageSize == 0 || static_cast<uint64_t>(startsOff) + segInfoOff + 22 + static_cast<uint64_t>(pageCount) * 2 > blob.size())
            return c.fail("chained page starts are out of range");
        for (uint16_t pg = 0; pg < pageCount; ++pg) {
            const uint16_t start = rd16(si + 22 + static_cast<size_t>(pg) * 2);
            if (start == 0xFFFF) continue;
            if (start & 0x8000) return c.fail("multi-start chained pages are not supported");
            uint64_t off = segOffset + static_cast<uint64_t>(pg) * pageSize + start;
            for (size_t guard = 0; guard < (1u << 24); ++guard) {
                uint8_t* p = c.atOffset(off, 8);
                if (!p) return c.fail("chained fixup address is outside the image");
                const uint64_t v = rd64(p);
                const uint64_t next = (v >> 51) & 0xFFF;
                uint64_t out;
                if (v >> 63) {  // bind
                    const uint64_t ord = v & 0xFFFFFF, add = (v >> 24) & 0xFF;
                    if (ord >= importsCount) return c.fail("chained bind ordinal is out of range");
                    out = targets[ord] + add;
                    ++c.stats->binds;
                } else {  // rebase
                    const uint64_t target = v & 0xFFFFFFFFFull, high8 = (v >> 36) & 0xFF;
                    out = (high8 << 56) | (format == 2 ? target + c.slide : target + reinterpret_cast<uintptr_t>(c.mem));
                    ++c.stats->rebases;
                }
                std::memcpy(p, &out, 8);
                if (next == 0) break;
                off += next * 4;
            }
        }
    }
    return true;
}

}  // namespace

LoadedImage::~LoadedImage() {
    for (auto it = unload_.rbegin(); it != unload_.rend(); ++it) (*it)();
    if (mapStart_) munmap(reinterpret_cast<void*>(mapStart_), mapLen_);
    if (trapBase_) munmap(reinterpret_cast<void*>(trapBase_), trapLen_);
}

const SectionInfo* LoadedImage::findSection(const std::string& segment, const std::string& name) const {
    for (const auto& s : sections_)
        if (s.segment == segment && s.name == name) return &s;
    return nullptr;
}

const SectionInfo* LoadedImage::findSection(const std::string& name) const {
    for (const auto& s : sections_)
        if (s.name == name) return &s;
    return nullptr;
}

void* LoadedImage::findSymbol(const std::string& name) const {
    const auto it = symbols_.find(name);
    return it == symbols_.end() ? nullptr : reinterpret_cast<void*>(static_cast<uintptr_t>(it->second + slide_));
}

std::string LoadedImage::describeAddress(uintptr_t addr) const {
    if (trapBase_ && addr >= trapBase_ && addr < trapBase_ + trapLen_) {
        const size_t i = (addr - trapBase_) / kTrapStride;
        if (i < unresolved_.size()) return "unresolved import " + unresolved_[i].symbol +
                                           (unresolved_[i].library.empty() ? "" : " (" + unresolved_[i].library + ")");
    }
    if (addr >= base_ && addr < base_ + span_) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "image+0x%llx", static_cast<unsigned long long>(addr - base_));
        return buf;
    }
    return "";
}

std::unique_ptr<LoadedImage> loadImage(const ByteSource& src, const MachOSlice& slice, SymbolResolver& resolver, std::string* error,
                                       FixupHook hook) {
    static std::atomic<uint64_t> nextId{1};
    auto fail = [&](const std::string& m) -> std::unique_ptr<LoadedImage> {
        if (error) *error = m;
        return nullptr;
    };
    if (!slice.is64 || !slice.isArm64()) return fail("only 64-bit ARM Mach-O images can be loaded");
    if (slice.isArm64e()) return fail("arm64e image: needs pointer authentication, which this loader does not support");
    if (slice.fileType != 2 && slice.fileType != 6 && slice.fileType != 8) return fail("only executables, dylibs and bundles can be loaded");

    const uint64_t base0 = slice.offset;
    const uint64_t sliceSize = src.size() > base0 ? src.size() - base0 : 0;
    uint8_t hdr[32];
    if (!src.read(base0, hdr, 32)) return fail("cannot read the Mach-O header");
    const uint32_t ncmds = rd32(hdr + 16), sizeofcmds = rd32(hdr + 20);
    if (sizeofcmds > (1u << 20)) return fail("load commands are too large");
    std::vector<uint8_t> cmds(sizeofcmds);
    if (sizeofcmds && !src.read(base0 + 32, cmds.data(), sizeofcmds)) return fail("cannot read the load commands");

    Ctx c;
    c.src = &src;
    c.resolver = &resolver;
    std::vector<UnresolvedImport> unresolved;
    LoadStats stats;
    c.unresolved = &unresolved;
    c.stats = &stats;

    uint32_t ropOff = 0, ropSize = 0, bindOff = 0, bindSize = 0, lazyOff = 0, lazySize = 0;
    uint32_t chainOff = 0, chainSize = 0, symOff = 0, nsyms = 0, strOff = 0, strSize = 0;
    bool hasMain = false, encrypted = false;
    uint64_t entryOff = 0;
    size_t pos = 0;
    for (uint32_t i = 0; i < ncmds; ++i) {
        if (pos + 8 > cmds.size()) return fail("load command table is truncated");
        const uint8_t* lc = cmds.data() + pos;
        const uint32_t cmd = rd32(lc), sz = rd32(lc + 4);
        if (sz < 8 || pos + sz > cmds.size()) return fail("a load command has an invalid size");
        switch (cmd) {
            case 0x19:
                if (sz >= 72) {
                    Segment s;
                    s.name.assign(reinterpret_cast<const char*>(lc + 8), strnlen(reinterpret_cast<const char*>(lc + 8), 16));
                    s.vmAddr = rd64(lc + 24); s.vmSize = rd64(lc + 32); s.fileOff = rd64(lc + 40); s.fileSize = rd64(lc + 48);
                    s.initProt = rd32(lc + 60);
                    s.mapped = s.name != "__PAGEZERO" && s.vmSize > 0;
                    const uint32_t nsects = rd32(lc + 64);
                    for (uint32_t k = 0; k < nsects && k < 256 && 72 + (k + 1) * 80ull <= sz; ++k) {
                        const uint8_t* sp = lc + 72 + static_cast<size_t>(k) * 80;
                        RawSection rs;
                        rs.name.assign(reinterpret_cast<const char*>(sp), strnlen(reinterpret_cast<const char*>(sp), 16));
                        rs.segment.assign(reinterpret_cast<const char*>(sp + 16), strnlen(reinterpret_cast<const char*>(sp + 16), 16));
                        rs.addr = rd64(sp + 32);
                        rs.size = rd64(sp + 40);
                        c.rawSections.push_back(std::move(rs));
                    }
                    c.segs.push_back(std::move(s));
                }
                break;
            case 0x22: case 0x80000022:
                if (sz >= 48) {
                    ropOff = rd32(lc + 8); ropSize = rd32(lc + 12); bindOff = rd32(lc + 16); bindSize = rd32(lc + 20);
                    lazyOff = rd32(lc + 32); lazySize = rd32(lc + 36);
                }
                break;
            case 0x80000034: if (sz >= 16) { chainOff = rd32(lc + 8); chainSize = rd32(lc + 12); } break;
            case 0x2: if (sz >= 24) { symOff = rd32(lc + 8); nsyms = rd32(lc + 12); strOff = rd32(lc + 16); strSize = rd32(lc + 20); } break;
            case 0x80000028: if (sz >= 24) { hasMain = true; entryOff = rd64(lc + 8); } break;
            case 0x5: return fail("LC_UNIXTHREAD images are not supported");
            case 0x2C: case 0x21: if (sz >= 20 && rd32(lc + 16) != 0) encrypted = true; break;
            case 0xC: case 0x80000018: case 0x8000001F: case 0x80000023: case 0x20:
                if (sz >= 24) {
                    const uint32_t no = rd32(lc + 8);
                    std::string n;
                    if (no < sz) n.assign(reinterpret_cast<const char*>(lc + no), strnlen(reinterpret_cast<const char*>(lc + no), sz - no));
                    c.dylibs.push_back(n);
                }
                break;
            default: break;
        }
        pos += sz;
    }
    if (encrypted) return fail("the image is encrypted (FairPlay); iLayer never decrypts anything");

    // Address space layout.
    uint64_t lo = UINT64_MAX, hi = 0;
    for (const auto& s : c.segs) {
        if (!s.mapped) continue;
        if (s.fileSize > s.vmSize) return fail("segment " + s.name + " has more file data than memory");
        if (s.fileSize && (s.fileOff > sliceSize || s.fileSize > sliceSize - s.fileOff)) return fail("segment " + s.name + " lies outside the file");
        if (s.vmAddr + s.vmSize < s.vmAddr) return fail("segment address overflow");
        lo = std::min(lo, s.vmAddr);
        hi = std::max(hi, s.vmAddr + s.vmSize);
    }
    if (lo == UINT64_MAX) return fail("the image has no loadable segments");
    for (const auto& a : c.segs)
        for (const auto& b : c.segs)
            if (&a != &b && a.mapped && b.mapped && a.vmAddr < b.vmAddr + b.vmSize && b.vmAddr < a.vmAddr + a.vmSize) return fail("segments overlap");
    const uint64_t span = alignUp(hi - lo, kPage);
    if (span > kMaxSpan) return fail("the image is larger than 1 GiB");
    if (lo & (kPage - 1)) return fail("the first segment is not page aligned");

    auto img = std::unique_ptr<LoadedImage>(new LoadedImage());
    img->id_ = nextId++;
    img->mapLen_ = static_cast<size_t>(span + kPage);
    void* m = mmap(nullptr, img->mapLen_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return fail("cannot reserve " + std::to_string(span >> 10) + " KiB of address space");
    img->mapStart_ = reinterpret_cast<uintptr_t>(m);
    img->base_ = static_cast<uintptr_t>(alignUp(img->mapStart_, kPage));
    img->span_ = static_cast<size_t>(span);
    img->slide_ = img->base_ - lo;
    img->hasMain_ = hasMain;
    img->entryOffset_ = entryOff;
    img->dylibs_ = c.dylibs;

    c.mem = reinterpret_cast<uint8_t*>(img->base_);
    c.lowAddr = lo;
    c.span = span;
    c.slide = img->slide_;

    // Trap region for unresolved imports.
    void* t = mmap(nullptr, kMaxTraps * kTrapStride, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (t == MAP_FAILED) return fail("cannot reserve the trap region");
    img->trapBase_ = reinterpret_cast<uintptr_t>(t);
    img->trapLen_ = kMaxTraps * kTrapStride;
    c.trapBase = img->trapBase_;

    for (const auto& s : c.segs) {
        if (!s.mapped) continue;
        ++stats.segments;
        if (s.fileSize && !src.read(base0 + s.fileOff, c.mem + (s.vmAddr - lo), static_cast<size_t>(s.fileSize))) return fail("cannot read segment " + s.name);
    }

    auto blob = [&](uint32_t off, uint32_t size, std::vector<uint8_t>& out) -> bool {
        if (size == 0) return true;
        if (size > (64u << 20) || off > sliceSize || size > sliceSize - off) return false;
        out.resize(size);
        return src.read(base0 + off, out.data(), size);
    };

    bool ok = true;
    if (chainOff) {
        stats.chained = true;
        std::vector<uint8_t> cf;
        if (!blob(chainOff, chainSize, cf)) return fail("cannot read the chained fixups");
        ok = runChained(c, cf);
    } else {
        std::vector<uint8_t> rb, bd, lz;
        if (!blob(ropOff, ropSize, rb) || !blob(bindOff, bindSize, bd) || !blob(lazyOff, lazySize, lz)) return fail("cannot read the dyld info");
        ok = runRebase(c, rb.data(), rb.size()) && runBind(c, bd.data(), bd.size(), false) && runBind(c, lz.data(), lz.size(), true);
    }
    if (!ok) return fail(c.error.empty() ? "fixups failed" : c.error);

    for (const auto& rs : c.rawSections) {
        if (rs.addr < lo || rs.addr - lo > span || rs.size > span - (rs.addr - lo)) continue;  // outside the mapping (e.g. PAGEZERO)
        img->sections_.push_back({rs.segment, rs.name, img->base_ + static_cast<uintptr_t>(rs.addr - lo), rs.size});
    }

    // Defined symbols (for lookups such as "_main").
    if (nsyms && symOff && strOff && strSize <= (64u << 20)) {
        std::vector<uint8_t> nl, st;
        const uint32_t n = std::min<uint32_t>(nsyms, kMaxSymbols);
        if (blob(symOff, n * 16, nl) && blob(strOff, strSize, st)) {
            for (uint32_t i = 0; i < n; ++i) {
                const uint8_t* e = nl.data() + static_cast<size_t>(i) * 16;
                const uint32_t strx = rd32(e);
                if ((e[4] & 0xE0) != 0 || (e[4] & 0x0E) != 0x0E || strx >= st.size()) continue;
                const char* s = reinterpret_cast<const char*>(st.data() + strx);
                img->symbols_.emplace(std::string(s, strnlen(s, st.size() - strx)), rd64(e + 8));
            }
        }
    }

    if (hook) {
        std::string hookError;
        if (!hook(*img, hookError)) return fail(hookError.empty() ? "the post-fixup hook failed" : hookError);
    }

    // Final protections, then make freshly written code visible to the CPU.
    for (const auto& s : c.segs) {
        if (!s.mapped) continue;
        uint8_t* p = c.mem + (s.vmAddr - lo);
        const size_t len = static_cast<size_t>(alignUp(s.vmSize, kPage));
        int prot = 0;
        if (s.initProt & 1) prot |= PROT_READ;
        if (s.initProt & 2) prot |= PROT_WRITE;
        if (s.initProt & 4) prot |= PROT_EXEC;
        if (mprotect(p, len, prot) != 0) return fail("cannot set protections of " + s.name);
        if (s.initProt & 4) __builtin___clear_cache(reinterpret_cast<char*>(p), reinterpret_cast<char*>(p + len));
    }

    img->stats_ = stats;
    img->unresolved_ = std::move(unresolved);
    return img;
}

}  // namespace ilayer::loader
