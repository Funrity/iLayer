// Builders for synthetic test files: ZIP, Mach-O, plist, UDIF DMG + GPT and a
// small APFS container. They write the formats from the same public
// specifications the readers use, so they verify the readers' consistency,
// bounds checking and error handling. They do NOT prove compatibility with
// images produced by Apple's tools.
#pragma once

#include <zlib.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace fx {

using Bytes = std::vector<uint8_t>;

inline void p16(Bytes& b, uint16_t v) { b.push_back(v & 0xFF); b.push_back(v >> 8); }
inline void p32(Bytes& b, uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back((v >> (8 * i)) & 0xFF); }
inline void p64(Bytes& b, uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back((v >> (8 * i)) & 0xFF); }
inline void b32(Bytes& b, uint32_t v) { for (int i = 3; i >= 0; --i) b.push_back((v >> (8 * i)) & 0xFF); }
inline void b64(Bytes& b, uint64_t v) { for (int i = 7; i >= 0; --i) b.push_back((v >> (8 * i)) & 0xFF); }
inline void put(Bytes& b, size_t off, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) b[off + static_cast<size_t>(i)] = (v >> (8 * i)) & 0xFF;
}
inline void append(Bytes& b, const Bytes& o) { b.insert(b.end(), o.begin(), o.end()); }
inline void append(Bytes& b, const std::string& s) { b.insert(b.end(), s.begin(), s.end()); }
inline Bytes toBytes(const std::string& s) { return Bytes(s.begin(), s.end()); }

inline Bytes deflateRaw(const Bytes& in) {
    z_stream zs{};
    deflateInit2(&zs, 6, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY);
    Bytes out(deflateBound(&zs, static_cast<uLong>(in.size())) + 16);
    zs.next_in = const_cast<uint8_t*>(in.data());
    zs.avail_in = static_cast<uInt>(in.size());
    zs.next_out = out.data();
    zs.avail_out = static_cast<uInt>(out.size());
    deflate(&zs, Z_FINISH);
    out.resize(zs.total_out);
    deflateEnd(&zs);
    return out;
}

inline Bytes zlibCompress(const Bytes& in) {
    uLongf n = compressBound(static_cast<uLong>(in.size()));
    Bytes out(n);
    compress(out.data(), &n, in.data(), static_cast<uLong>(in.size()));
    out.resize(n);
    return out;
}

// ------------------------------------------------------------------ ZIP ----

struct ZipItem {
    std::string name;
    Bytes data;
    bool deflate = true;
};

inline Bytes buildZip(const std::vector<ZipItem>& items, bool zip64 = false) {
    Bytes out, central;
    for (const auto& it : items) {
        const Bytes packed = it.deflate ? deflateRaw(it.data) : it.data;
        const uint32_t crc = static_cast<uint32_t>(crc32(0, it.data.data(), static_cast<uInt>(it.data.size())));
        const uint64_t localOff = out.size();
        p32(out, 0x04034b50); p16(out, 20); p16(out, 0); p16(out, it.deflate ? 8 : 0); p16(out, 0); p16(out, 0);
        p32(out, crc); p32(out, static_cast<uint32_t>(packed.size())); p32(out, static_cast<uint32_t>(it.data.size()));
        p16(out, static_cast<uint16_t>(it.name.size())); p16(out, 0);
        append(out, it.name);
        append(out, packed);

        p32(central, 0x02014b50); p16(central, 45); p16(central, 45); p16(central, 0); p16(central, it.deflate ? 8 : 0);
        p16(central, 0); p16(central, 0); p32(central, crc);
        if (zip64) {
            p32(central, 0xFFFFFFFF); p32(central, 0xFFFFFFFF);
        } else {
            p32(central, static_cast<uint32_t>(packed.size())); p32(central, static_cast<uint32_t>(it.data.size()));
        }
        p16(central, static_cast<uint16_t>(it.name.size())); p16(central, zip64 ? 28 : 0); p16(central, 0);
        p16(central, 0); p16(central, 0); p32(central, 0);
        if (zip64) p32(central, 0xFFFFFFFF); else p32(central, static_cast<uint32_t>(localOff));
        append(central, it.name);
        if (zip64) {
            p16(central, 1); p16(central, 24);
            p64(central, it.data.size()); p64(central, packed.size()); p64(central, localOff);
        }
    }
    const uint64_t cdOff = out.size();
    append(out, central);
    if (zip64) {
        const uint64_t eocd64 = out.size();
        p32(out, 0x06064b50); p64(out, 44); p16(out, 45); p16(out, 45); p32(out, 0); p32(out, 0);
        p64(out, items.size()); p64(out, items.size()); p64(out, central.size()); p64(out, cdOff);
        p32(out, 0x07064b50); p32(out, 0); p64(out, eocd64); p32(out, 1);
        p32(out, 0x06054b50); p16(out, 0); p16(out, 0); p16(out, 0xFFFF); p16(out, 0xFFFF);
        p32(out, 0xFFFFFFFF); p32(out, 0xFFFFFFFF); p16(out, 0);
    } else {
        p32(out, 0x06054b50); p16(out, 0); p16(out, 0); p16(out, static_cast<uint16_t>(items.size()));
        p16(out, static_cast<uint16_t>(items.size())); p32(out, static_cast<uint32_t>(central.size()));
        p32(out, static_cast<uint32_t>(cdOff)); p16(out, 0);
    }
    return out;
}

// --------------------------------------------------------------- Mach-O ----

struct MachOSpec {
    uint32_t cpuType = 0x0100000C;  // arm64
    uint32_t cpuSubType = 0;
    uint32_t fileType = 2;          // executable
    std::vector<std::string> dylibs = {"/usr/lib/libSystem.B.dylib"};
    bool hasMain = true;
    bool hasEncryptionInfo = false;
    uint32_t cryptId = 0;
    uint32_t platform = 2;
    uint32_t minOs = 12u << 16;
    size_t padTo = 512;
};

inline Bytes buildMachO(const MachOSpec& s) {
    Bytes cmds;
    uint32_t n = 0;
    if (s.hasMain) {
        p32(cmds, 0x80000028); p32(cmds, 24); p64(cmds, 0x4000); p64(cmds, 0); ++n;
    }
    p32(cmds, 0x32); p32(cmds, 24); p32(cmds, s.platform); p32(cmds, s.minOs); p32(cmds, s.minOs); p32(cmds, 0); ++n;
    for (const auto& d : s.dylibs) {
        const size_t len = (24 + d.size() + 1 + 7) & ~static_cast<size_t>(7);
        p32(cmds, 0xC); p32(cmds, static_cast<uint32_t>(len)); p32(cmds, 24); p32(cmds, 0); p32(cmds, 0x10000); p32(cmds, 0x10000);
        append(cmds, d);
        cmds.resize(cmds.size() + (len - 24 - d.size()), 0);
        ++n;
    }
    if (s.hasEncryptionInfo) {
        p32(cmds, 0x2C); p32(cmds, 24); p32(cmds, 0x4000); p32(cmds, 0x1000); p32(cmds, s.cryptId); p32(cmds, 0); ++n;
    }
    Bytes out;
    p32(out, 0xFEEDFACF); p32(out, s.cpuType); p32(out, s.cpuSubType); p32(out, s.fileType);
    p32(out, n); p32(out, static_cast<uint32_t>(cmds.size())); p32(out, 0); p32(out, 0);
    append(out, cmds);
    if (out.size() < s.padTo) out.resize(s.padTo, 0);
    return out;
}

// A Mach-O with segments, sections, a symbol table (imports from four libraries,
// two ObjC class imports), ObjC metadata sections, UUID, rpath and signature.
inline Bytes buildRichMachO() {
    const std::vector<std::string> libs = {"/usr/lib/libSystem.B.dylib", "/usr/lib/libobjc.A.dylib",
                                           "/System/Library/Frameworks/Foundation.framework/Foundation",
                                           "/System/Library/Frameworks/UIKit.framework/UIKit"};
    struct Sym { std::string name; uint8_t type; uint8_t sect; uint16_t ord; };
    const std::vector<Sym> syms = {{"_main", 0x0F, 1, 0},          {"_malloc", 0x01, 0, 1},
                                   {"_dispatch_async", 0x01, 0, 1}, {"_objc_msgSend", 0x01, 0, 2},
                                   {"_NSLog", 0x01, 0, 3},          {"_OBJC_CLASS_$_NSObject", 0x01, 0, 3},
                                   {"_OBJC_CLASS_$_UIView", 0x01, 0, 4}};
    const Bytes classNames = toBytes(std::string("AppDelegate\0ViewController\0", sizeof("AppDelegate\0ViewController\0") - 1));
    const Bytes methNames = toBytes(std::string("init\0dealloc\0viewDidLoad\0", sizeof("init\0dealloc\0viewDidLoad\0") - 1));
    Bytes strtab = {0};
    std::vector<uint32_t> strx;
    for (const auto& y : syms) { strx.push_back(static_cast<uint32_t>(strtab.size())); append(strtab, y.name); strtab.push_back(0); }

    const uint32_t kText = 0x800, kClassName = 0x900, kMethName = 0xA00, kClassList = 0x1000, kSym = 0x1100;
    const uint32_t kStr = kSym + static_cast<uint32_t>(syms.size()) * 16;

    auto section = [&](Bytes& c, const char* name, const char* seg, uint64_t addr, uint64_t size, uint32_t off) {
        Bytes nm(16, 0), sg(16, 0);
        std::copy(name, name + std::strlen(name), nm.begin());
        std::copy(seg, seg + std::strlen(seg), sg.begin());
        append(c, nm); append(c, sg);
        p64(c, addr); p64(c, size); p32(c, off); p32(c, 0); p32(c, 0); p32(c, 0); p32(c, 0); p32(c, 0); p32(c, 0); p32(c, 0);
    };
    auto segment = [&](Bytes& c, const char* name, uint64_t vmaddr, uint64_t vmsize, uint64_t foff, uint64_t fsize, uint32_t prot, uint32_t nsects) {
        Bytes nm(16, 0);
        std::copy(name, name + std::strlen(name), nm.begin());
        p32(c, 0x19); p32(c, 72 + 80 * nsects); append(c, nm);
        p64(c, vmaddr); p64(c, vmsize); p64(c, foff); p64(c, fsize); p32(c, prot); p32(c, prot); p32(c, nsects); p32(c, 0);
    };

    Bytes cmds;
    uint32_t n = 0;
    segment(cmds, "__TEXT", 0x100000000ull, 0x4000, 0, 0x1000, 5, 3);
    section(cmds, "__text", "__TEXT", 0x100000800ull, 0x100, kText);
    section(cmds, "__objc_classname", "__TEXT", 0x100000900ull, classNames.size(), kClassName);
    section(cmds, "__objc_methname", "__TEXT", 0x100000A00ull, methNames.size(), kMethName);
    ++n;
    segment(cmds, "__DATA", 0x100004000ull, 0x4000, 0x1000, 0x1000, 3, 1);
    section(cmds, "__objc_classlist", "__DATA", 0x100004000ull, 16, kClassList);
    ++n;
    p32(cmds, 0x80000028); p32(cmds, 24); p64(cmds, 0x800); p64(cmds, 0x100000); ++n;
    p32(cmds, 0x1B); p32(cmds, 24); for (int i = 0; i < 16; ++i) cmds.push_back(static_cast<uint8_t>(0xA0 + i)); ++n;
    p32(cmds, 0x32); p32(cmds, 24); p32(cmds, 2); p32(cmds, 12u << 16); p32(cmds, (12u << 16) | (1u << 8)); p32(cmds, 0); ++n;
    p32(cmds, 0x2A); p32(cmds, 16); p64(cmds, (static_cast<uint64_t>(1234) << 40) | (5ull << 30) | (6ull << 20)); ++n;
    p32(cmds, 0x2); p32(cmds, 24); p32(cmds, kSym); p32(cmds, static_cast<uint32_t>(syms.size())); p32(cmds, kStr); p32(cmds, static_cast<uint32_t>(strtab.size())); ++n;
    p32(cmds, 0xB); p32(cmds, 80);
    for (uint32_t v : {0u, 0u, 0u, 1u, 1u, 6u}) p32(cmds, v);  // ilocal nlocal iextdef nextdef iundef nundef
    for (int i = 0; i < 12; ++i) p32(cmds, 0);
    ++n;
    p32(cmds, 0x80000022); p32(cmds, 48); for (int i = 0; i < 10; ++i) p32(cmds, 0); ++n;
    for (const auto& d : libs) {
        const size_t len = (24 + d.size() + 1 + 7) & ~static_cast<size_t>(7);
        p32(cmds, 0xC); p32(cmds, static_cast<uint32_t>(len)); p32(cmds, 24); p32(cmds, 0); p32(cmds, 0x10000); p32(cmds, 0x10000);
        append(cmds, d);
        cmds.resize(cmds.size() + (len - 24 - d.size()), 0);
        ++n;
    }
    {
        const std::string rp = "@executable_path/Frameworks";
        const size_t len = (12 + rp.size() + 1 + 7) & ~static_cast<size_t>(7);
        p32(cmds, 0x8000001C); p32(cmds, static_cast<uint32_t>(len)); p32(cmds, 12);
        append(cmds, rp);
        cmds.resize(cmds.size() + (len - 12 - rp.size()), 0);
        ++n;
    }
    p32(cmds, 0x1D); p32(cmds, 16); p32(cmds, 0x3000); p32(cmds, 0x400); ++n;

    Bytes out;
    p32(out, 0xFEEDFACF); p32(out, 0x0100000C); p32(out, 2); p32(out, 2);
    p32(out, n); p32(out, static_cast<uint32_t>(cmds.size())); p32(out, 0x200085); p32(out, 0);
    append(out, cmds);
    out.resize(kStr + strtab.size() + 16, 0);
    std::copy(classNames.begin(), classNames.end(), out.begin() + kClassName);
    std::copy(methNames.begin(), methNames.end(), out.begin() + kMethName);
    Bytes nl;
    for (size_t i = 0; i < syms.size(); ++i) {
        p32(nl, strx[i]); nl.push_back(syms[i].type); nl.push_back(syms[i].sect); p16(nl, static_cast<uint16_t>(syms[i].ord << 8)); p64(nl, 0);
    }
    std::copy(nl.begin(), nl.end(), out.begin() + kSym);
    std::copy(strtab.begin(), strtab.end(), out.begin() + kStr);
    return out;
}

struct FatSlice {
    uint32_t cpuType, cpuSubType;
    Bytes data;
};

inline Bytes buildFat(const std::vector<FatSlice>& slices) {
    Bytes out;
    b32(out, 0xCAFEBABE); b32(out, static_cast<uint32_t>(slices.size()));
    size_t pos = 0x4000;
    std::vector<size_t> offsets;
    for (const auto& s : slices) {
        offsets.push_back(pos);
        b32(out, s.cpuType); b32(out, s.cpuSubType); b32(out, static_cast<uint32_t>(pos));
        b32(out, static_cast<uint32_t>(s.data.size())); b32(out, 14);
        pos = (pos + s.data.size() + 0x3FFF) & ~static_cast<size_t>(0x3FFF);
    }
    out.resize(pos, 0);
    for (size_t i = 0; i < slices.size(); ++i) std::copy(slices[i].data.begin(), slices[i].data.end(), out.begin() + static_cast<std::ptrdiff_t>(offsets[i]));
    return out;
}

// ---------------------------------------------------------------- plist ----

inline std::string xmlPlist(const std::string& body) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
           "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n" + body + "\n</plist>\n";
}

inline std::string base64(const Bytes& in) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string o;
    for (size_t i = 0; i < in.size(); i += 3) {
        const uint32_t v = (in[i] << 16) | (i + 1 < in.size() ? in[i + 1] << 8 : 0) | (i + 2 < in.size() ? in[i + 2] : 0);
        o += t[(v >> 18) & 63]; o += t[(v >> 12) & 63];
        o += i + 1 < in.size() ? t[(v >> 6) & 63] : '=';
        o += i + 2 < in.size() ? t[v & 63] : '=';
    }
    return o;
}

inline std::string infoPlist(const std::string& exe, const std::string& bundleId, const std::string& name,
                             const std::string& extra = "") {
    return xmlPlist("<dict>\n<key>CFBundleExecutable</key><string>" + exe + "</string>\n<key>CFBundleIdentifier</key><string>" +
                    bundleId + "</string>\n<key>CFBundleName</key><string>" + name +
                    "</string>\n<key>CFBundleShortVersionString</key><string>1.2</string>\n<key>CFBundleVersion</key><string>34</string>\n"
                    "<key>MinimumOSVersion</key><string>12.0</string>\n<key>UIDeviceFamily</key><array><integer>1</integer><integer>2</integer></array>\n" +
                    extra + "</dict>");
}

// Minimal binary plist writer: dict of string -> (int | string | bool | array of bool).
struct BplistValue {
    enum Kind { Int, Str, Bool, BoolArray } kind = Int;
    int64_t i = 0;
    std::string s;
    bool b = false;
    std::vector<bool> arr;
};
inline Bytes buildBplist(const std::vector<std::pair<std::string, BplistValue>>& dict) {
    Bytes out = toBytes("bplist00");
    std::vector<uint64_t> offsets;
    std::vector<Bytes> objs;
    // objects: 0 = dict, then key strings, then values (and array elements)
    auto strObj = [](const std::string& s) {
        Bytes o;
        o.push_back(static_cast<uint8_t>(0x50 | s.size()));  // sizes < 15 only
        append(o, s);
        return o;
    };
    objs.push_back({});  // placeholder for the dict
    std::vector<uint8_t> keyRefs, valRefs;
    for (const auto& kv : dict) {
        keyRefs.push_back(static_cast<uint8_t>(objs.size()));
        objs.push_back(strObj(kv.first));
    }
    for (const auto& kv : dict) {
        valRefs.push_back(static_cast<uint8_t>(objs.size()));
        const BplistValue& v = kv.second;
        if (v.kind == BplistValue::Int) {
            objs.push_back({0x10, static_cast<uint8_t>(v.i)});
        } else if (v.kind == BplistValue::Str) {
            objs.push_back(strObj(v.s));
        } else if (v.kind == BplistValue::Bool) {
            objs.push_back({static_cast<uint8_t>(v.b ? 0x09 : 0x08)});
        } else {
            const size_t arrIdx = objs.size();
            objs.push_back({});
            Bytes a;
            a.push_back(static_cast<uint8_t>(0xA0 | v.arr.size()));
            for (bool e : v.arr) {
                a.push_back(static_cast<uint8_t>(objs.size()));
                objs.push_back({static_cast<uint8_t>(e ? 0x09 : 0x08)});
            }
            objs[arrIdx] = a;
        }
    }
    Bytes d;
    d.push_back(static_cast<uint8_t>(0xD0 | dict.size()));
    for (auto r : keyRefs) d.push_back(r);
    for (auto r : valRefs) d.push_back(r);
    objs[0] = d;
    for (const auto& o : objs) {
        offsets.push_back(out.size());
        append(out, o);
    }
    const uint64_t tableOff = out.size();
    for (auto o : offsets) out.push_back(static_cast<uint8_t>(o));
    Bytes trailer(32, 0);
    trailer[6] = 1;  // offset size
    trailer[7] = 1;  // ref size
    for (int i = 0; i < 8; ++i) trailer[8 + 7 - i] = static_cast<uint8_t>((objs.size() >> (8 * i)) & 0xFF);
    // top object = 0
    for (int i = 0; i < 8; ++i) trailer[24 + 7 - i] = static_cast<uint8_t>((tableOff >> (8 * i)) & 0xFF);
    append(out, trailer);
    return out;
}

// ------------------------------------------------------------ DMG + GPT ----

inline Bytes buildDmg(const Bytes& disk) {
    const size_t sectors = disk.size() / 512;
    const size_t chunkSectors = 256;
    Bytes fork;
    struct Chunk { uint32_t type; uint64_t sector, count, off, len; };
    std::vector<Chunk> chunks;
    size_t idx = 0;
    for (size_t s = 0; s < sectors; s += chunkSectors, ++idx) {
        const size_t n = std::min(chunkSectors, sectors - s);
        Bytes piece(disk.begin() + static_cast<std::ptrdiff_t>(s * 512), disk.begin() + static_cast<std::ptrdiff_t>((s + n) * 512));
        const bool zero = std::all_of(piece.begin(), piece.end(), [](uint8_t v) { return v == 0; });
        Chunk c{};
        c.sector = s; c.count = n; c.off = fork.size();
        if (zero) {
            c.type = (idx % 2 == 0) ? 0x00000000u : 0x00000002u;
            c.len = 0;
        } else if (idx % 3 == 0) {
            c.type = 0x00000001u; c.len = piece.size(); append(fork, piece);
        } else {
            const Bytes z = zlibCompress(piece);
            c.type = 0x80000005u; c.len = z.size(); append(fork, z);
        }
        chunks.push_back(c);
    }
    Bytes mish;
    mish.insert(mish.end(), {'m', 'i', 's', 'h'});
    b32(mish, 1); b64(mish, 0); b64(mish, sectors); b64(mish, 0); b32(mish, 0); b32(mish, 0);
    mish.resize(200, 0);
    b32(mish, static_cast<uint32_t>(chunks.size() + 1));
    for (const auto& c : chunks) {
        b32(mish, c.type); b32(mish, 0); b64(mish, c.sector); b64(mish, c.count); b64(mish, c.off); b64(mish, c.len);
    }
    b32(mish, 0xFFFFFFFFu); b32(mish, 0); b64(mish, sectors); b64(mish, 0); b64(mish, fork.size()); b64(mish, 0);

    const std::string plist = xmlPlist("<dict><key>resource-fork</key><dict><key>blkx</key><array><dict>"
                                       "<key>Attributes</key><string>0x0050</string><key>Data</key><data>" +
                                       base64(mish) + "</data><key>ID</key><string>0</string><key>Name</key><string>whole disk</string>"
                                       "</dict></array></dict></dict>");
    Bytes out = fork;
    const uint64_t xmlOff = out.size();
    append(out, plist);
    Bytes koly(512, 0);
    std::memcpy(koly.data(), "koly", 4);
    auto be = [&](size_t off, uint64_t v, int bytes) { for (int i = 0; i < bytes; ++i) koly[off + static_cast<size_t>(bytes - 1 - i)] = (v >> (8 * i)) & 0xFF; };
    be(4, 4, 4); be(8, 512, 4); be(24, 0, 8); be(32, fork.size(), 8);
    be(216, xmlOff, 8); be(224, plist.size(), 8); be(492, sectors, 8);
    append(out, koly);
    return out;
}

// Wraps a partition payload in a protective MBR + GPT (one partition at LBA 64).
inline Bytes buildGptDisk(const Bytes& partition, const uint8_t guid[16]) {
    Bytes disk(64 * 512, 0);
    std::memcpy(disk.data() + 512, "EFI PART", 8);
    put(disk, 512 + 72, 2, 8);      // entries LBA
    put(disk, 512 + 80, 4, 4);      // entry count
    put(disk, 512 + 84, 128, 4);    // entry size
    uint8_t* e = disk.data() + 2 * 512;
    std::memcpy(e, guid, 16);
    e[16] = 0x42;                   // unique GUID (non-zero)
    put(disk, 2 * 512 + 32, 64, 8);
    put(disk, 2 * 512 + 40, 64 + partition.size() / 512 - 1, 8);
    const char16_t name[] = u"Untitled";
    for (size_t i = 0; i < 8; ++i) put(disk, 2 * 512 + 56 + i * 2, name[i], 2);
    append(disk, partition);
    return disk;
}

inline const uint8_t* apfsGuid() {
    static const uint8_t g[16] = {0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11, 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC};
    return g;
}

// ----------------------------------------------------------------- APFS ----

inline uint64_t fletcher64(const uint8_t* block, size_t size) {
    uint64_t sum1 = 0, sum2 = 0;
    for (size_t i = 8; i + 4 <= size; i += 4) {
        uint32_t w;
        std::memcpy(&w, block + i, 4);
        sum1 = (sum1 + w) % 0xFFFFFFFFull;
        sum2 = (sum2 + sum1) % 0xFFFFFFFFull;
    }
    const uint64_t c1 = 0xFFFFFFFFull - ((sum1 + sum2) % 0xFFFFFFFFull);
    const uint64_t c2 = 0xFFFFFFFFull - ((sum1 + c1) % 0xFFFFFFFFull);
    return (c2 << 32) | c1;
}

class ApfsImage {
public:
    static constexpr uint32_t kBlock = 4096;

    struct FileOpts {
        uint32_t mode = 0100755;
        bool compressedZlib = false;  // store via decmpfs inline zlib
        bool compressedRsrc = false;  // decmpfs type 4: zlib blocks in the resource fork
        bool sparseMiddle = false;    // 3-block file whose middle block is a hole
        bool noDstream = false;       // inode without a data-stream size (extents only)
    };

    ApfsImage() {
        dirs_["/"] = {2, 1};
        addInode(2, 1, 040755, 0, 0, false, 0);
    }

    uint64_t mkdir(const std::string& path) {
        if (dirs_.count(path)) return dirs_[path].id;
        const size_t slash = path.rfind('/');
        const std::string parent = slash == 0 ? "/" : path.substr(0, slash);
        const uint64_t pid = mkdir(parent);
        const uint64_t id = nextId_++;
        dirs_[path] = {id, pid};
        addDirRec(pid, path.substr(slash + 1), id, 4);
        addInode(id, pid, 040755, 0, 0, false, 0);
        return id;
    }

    void addFile(const std::string& path, const Bytes& data) { addFile(path, data, FileOpts()); }

    void addFile(const std::string& path, const Bytes& data, const FileOpts& o) {
        const size_t slash = path.rfind('/');
        const uint64_t pid = mkdir(slash == 0 ? "/" : path.substr(0, slash));
        const uint64_t id = nextId_++;
        addDirRec(pid, path.substr(slash + 1), id, 8);
        if (o.compressedRsrc) {
            addInode(id, pid, o.mode, data.size(), 0x20, false, 0);
            Bytes x = toBytes("fpmc");
            p32(x, 4); p64(x, data.size());
            addXattr(id, "com.apple.decmpfs", x);
            const size_t kBlk = 65536, n = (data.size() + kBlk - 1) / kBlk;
            std::vector<Bytes> blocks;
            for (size_t i = 0; i < n; ++i) {
                const size_t len = std::min(kBlk, data.size() - i * kBlk);
                blocks.push_back(zlibCompress(Bytes(data.begin() + i * kBlk, data.begin() + i * kBlk + len)));
            }
            Bytes table;
            p32(table, static_cast<uint32_t>(n));
            size_t off = 4 + n * 8, total = off;
            for (const auto& b : blocks) { p32(table, static_cast<uint32_t>(off)); p32(table, static_cast<uint32_t>(b.size())); off += b.size(); }
            for (const auto& b : blocks) append(table, b);
            total = table.size();
            Bytes rf;
            auto be = [&](uint32_t v) { for (int sh = 24; sh >= 0; sh -= 8) rf.push_back(static_cast<uint8_t>(v >> sh)); };
            be(0x100); be(0x100 + 4 + static_cast<uint32_t>(total)); be(static_cast<uint32_t>(total) + 4); be(0);
            rf.resize(0x100, 0);
            be(static_cast<uint32_t>(total));
            append(rf, table);
            addXattr(id, "com.apple.ResourceFork", rf);
            return;
        }
        if (o.compressedZlib) {
            addInode(id, pid, o.mode, data.size(), 0x20, false, 0);
            Bytes x = toBytes("fpmc");
            p32(x, 3); p64(x, data.size());
            append(x, zlibCompress(data));
            addXattr(id, "com.apple.decmpfs", x);
            return;
        }
        addInode(id, pid, o.mode, 0, 0, !o.noDstream, data.size());
        if (o.sparseMiddle) {
            // blocks: [0] data, [1] hole, [2] data
            const uint64_t b0 = allocData(data, 0, kBlock), b2 = allocData(data, 2 * kBlock, kBlock);
            addExtent(id, 0, kBlock, b0);
            addExtent(id, 2 * kBlock, kBlock, b2);
            return;
        }
        if (!data.empty()) {
            const uint64_t first = allocData(data, 0, data.size());
            addExtent(id, 0, (data.size() + kBlock - 1) / kBlock * kBlock, first);
        }
    }

    void addSymlink(const std::string& path, const std::string& target) {
        const size_t slash = path.rfind('/');
        const uint64_t pid = mkdir(slash == 0 ? "/" : path.substr(0, slash));
        const uint64_t id = nextId_++;
        addDirRec(pid, path.substr(slash + 1), id, 10);
        addInode(id, pid, 0120755, 0, 0, false, 0);
        Bytes t = toBytes(target);
        t.push_back(0);
        addXattr(id, "com.apple.fs.symlink", t);
    }

    // Test knobs.
    bool corruptChecksums = false;   // leave node/superblock checksums wrong
    size_t recordsPerLeaf = 10;

    Bytes build() const {
        std::vector<Rec> recs = recs_;
        std::stable_sort(recs.begin(), recs.end(), [](const Rec& a, const Rec& b) {
            if (a.oid != b.oid) return a.oid < b.oid;
            if (a.type != b.type) return a.type < b.type;
            return a.key < b.key;
        });

        uint64_t nextBlock = 8 + dataBlocks_;
        // Leaves.
        std::vector<std::vector<size_t>> leafGroups;
        for (size_t i = 0; i < recs.size(); i += recordsPerLeaf) {
            std::vector<size_t> g;
            for (size_t k = i; k < std::min(recs.size(), i + recordsPerLeaf); ++k) g.push_back(k);
            leafGroups.push_back(g);
        }
        const uint64_t firstLeafBlock = nextBlock;
        const uint64_t rootBlock = firstLeafBlock + leafGroups.size();
        const uint64_t totalBlocks = rootBlock + 1;

        Bytes img(totalBlocks * kBlock, 0);
        std::copy(data_.begin(), data_.end(), img.begin() + 8 * kBlock);

        // Volume omap entries: oid 1 (fs root), 1000+i (leaves).
        std::vector<std::pair<Bytes, Bytes>> volOmap;
        auto omapEntry = [](uint64_t oid, uint64_t paddr) {
            Bytes k, v;
            p64(k, oid); p64(k, 1);
            p32(v, 0); p32(v, kBlock); p64(v, paddr);
            return std::make_pair(k, v);
        };
        volOmap.push_back(omapEntry(1, rootBlock));
        for (size_t i = 0; i < leafGroups.size(); ++i) volOmap.push_back(omapEntry(1000 + i, firstLeafBlock + i));

        // Leaves + root of the fs tree.
        std::vector<std::pair<Bytes, Bytes>> rootEntries;
        for (size_t i = 0; i < leafGroups.size(); ++i) {
            std::vector<std::pair<Bytes, Bytes>> kvs;
            for (size_t k : leafGroups[i]) kvs.emplace_back(recs[k].key, recs[k].val);
            const Bytes node = makeNode(false, true, 0, 1000 + i, kvs, false, firstLeafBlock + i);
            std::copy(node.begin(), node.end(), img.begin() + static_cast<std::ptrdiff_t>((firstLeafBlock + i) * kBlock));
            Bytes cv;
            p64(cv, 1000 + i);
            rootEntries.emplace_back(recs[leafGroups[i][0]].key, cv);
        }
        {
            const Bytes node = makeNode(true, false, 1, 1, rootEntries, false, rootBlock);
            std::copy(node.begin(), node.end(), img.begin() + static_cast<std::ptrdiff_t>(rootBlock * kBlock));
        }

        // Container superblock (block 0) and a newer checkpoint copy (block 1).
        auto nx = [&](uint64_t xid) {
            Bytes b(kBlock, 0);
            put(b, 16, xid, 8); put(b, 24, 1, 4);
            std::memcpy(b.data() + 32, "NXSB", 4);
            put(b, 36, kBlock, 4); put(b, 40, totalBlocks, 8);
            put(b, 104, 1, 4); put(b, 108, 1, 4);   // xp desc/data blocks
            put(b, 112, 1, 8);                      // xp desc base
            put(b, 160, 2, 8);                      // omap oid
            put(b, 180, 1, 4);                      // max file systems
            put(b, 184, 1024, 8);                   // fs oid[0]
            finish(b);
            return b;
        };
        const Bytes sb0 = nx(1), sb1 = nx(2);
        std::copy(sb0.begin(), sb0.end(), img.begin());
        std::copy(sb1.begin(), sb1.end(), img.begin() + kBlock);

        // Container omap (block 2) + tree (block 3).
        {
            Bytes om(kBlock, 0);
            put(om, 24, 0x0B, 4); put(om, 48, 3, 8);
            finish(om);
            std::copy(om.begin(), om.end(), img.begin() + 2 * kBlock);
            std::vector<std::pair<Bytes, Bytes>> e = {omapEntry(1024, 4)};
            const Bytes t = makeNode(true, true, 0, 3, e, true, 3);
            std::copy(t.begin(), t.end(), img.begin() + 3 * kBlock);
        }
        // Volume superblock (block 4).
        {
            Bytes vs(kBlock, 0);
            put(vs, 24, 0x0D, 4);
            std::memcpy(vs.data() + 32, "APSB", 4);
            put(vs, 56, incompat, 8);
            put(vs, 128, 5, 8); put(vs, 136, 1, 8);
            put(vs, 184, nextId_ - 16, 8); put(vs, 192, dirs_.size(), 8);
            put(vs, 264, unencryptedFlag ? 1 : 0, 8);
            std::memcpy(vs.data() + 704, "iLayerTest", 10);
            finish(vs);
            std::copy(vs.begin(), vs.end(), img.begin() + 4 * kBlock);
        }
        // Volume omap (block 5) + tree (block 6).
        {
            Bytes om(kBlock, 0);
            put(om, 24, 0x0B, 4); put(om, 48, 6, 8);
            finish(om);
            std::copy(om.begin(), om.end(), img.begin() + 5 * kBlock);
            const Bytes t = makeNode(true, true, 0, 6, volOmap, true, 6);
            std::copy(t.begin(), t.end(), img.begin() + 6 * kBlock);
        }
        return img;
    }

    uint32_t incompat = 0;
    bool unencryptedFlag = true;

private:
    struct Rec {
        Bytes key, val;
        uint64_t oid;
        uint8_t type;
    };
    struct Dir { uint64_t id, parent; };

    static Bytes hdr(uint64_t oid, uint8_t type) {
        Bytes k;
        p64(k, oid | (static_cast<uint64_t>(type) << 60));
        return k;
    }

    void finish(Bytes& block) const {
        const uint64_t c = corruptChecksums ? 0x1234 : fletcher64(block.data(), block.size());
        put(block, 0, c, 8);
    }

    // type: node flags. `root` adds btree info; `leaf` marks leaves; `fixed`
    // selects the fixed-size (object map) layout.
    Bytes makeNode(bool root, bool leaf, uint16_t level, uint64_t oid, const std::vector<std::pair<Bytes, Bytes>>& kvs,
                   bool fixed, uint64_t /*paddr*/) const {
        Bytes b(kBlock, 0);
        const uint16_t flags = (root ? 1 : 0) | (leaf ? 2 : 0) | (fixed ? 4 : 0);
        put(b, 8, oid, 8); put(b, 16, 2, 8); put(b, 24, root ? 2 : 3, 4);
        put(b, 32, flags, 2); put(b, 34, level, 2); put(b, 36, kvs.size(), 4);
        const size_t entrySize = fixed ? 4 : 8;
        const size_t tocLen = kvs.size() * entrySize;
        put(b, 40, 0, 2); put(b, 42, tocLen, 2);
        const size_t keyBase = 56 + tocLen;
        const size_t valEnd = kBlock - (root ? 40 : 0);
        size_t koff = 0, voff = 0;
        for (size_t i = 0; i < kvs.size(); ++i) {
            const auto& [k, v] = kvs[i];
            std::copy(k.begin(), k.end(), b.begin() + static_cast<std::ptrdiff_t>(keyBase + koff));
            voff += v.size();
            std::copy(v.begin(), v.end(), b.begin() + static_cast<std::ptrdiff_t>(valEnd - voff));
            const size_t t = 56 + i * entrySize;
            if (fixed) {
                put(b, t, koff, 2); put(b, t + 2, voff, 2);
            } else {
                put(b, t, koff, 2); put(b, t + 2, k.size(), 2); put(b, t + 4, voff, 2); put(b, t + 6, v.size(), 2);
            }
            koff += k.size();
        }
        if (root) {
            put(b, kBlock - 40 + 4, kBlock, 4);
            put(b, kBlock - 40 + 8, fixed ? 16 : 0, 4);
            put(b, kBlock - 40 + 12, fixed ? 16 : 0, 4);
            put(b, kBlock - 40 + 24, kvs.size(), 8);
            put(b, kBlock - 40 + 32, 1, 8);
        }
        finish(b);
        return b;
    }

    uint64_t allocData(const Bytes& data, size_t from, size_t len) {
        const uint64_t block = 8 + dataBlocks_;
        const size_t blocks = (len + kBlock - 1) / kBlock;
        const size_t cur = data_.size();
        data_.resize(cur + blocks * kBlock, 0);
        const size_t avail = from < data.size() ? std::min(len, data.size() - from) : 0;
        if (avail) std::copy(data.begin() + static_cast<std::ptrdiff_t>(from), data.begin() + static_cast<std::ptrdiff_t>(from + avail), data_.begin() + static_cast<std::ptrdiff_t>(cur));
        dataBlocks_ += blocks;
        return block;
    }

    void add(Bytes key, Bytes val, uint64_t oid, uint8_t type) { recs_.push_back({std::move(key), std::move(val), oid, type}); }

    void addDirRec(uint64_t parent, const std::string& name, uint64_t id, uint8_t dt) {
        Bytes k = hdr(parent, 9);
        p32(k, static_cast<uint32_t>(name.size() + 1));
        append(k, name);
        k.push_back(0);
        Bytes v;
        p64(v, id); p64(v, 0); p16(v, dt);
        add(k, v, parent, 9);
    }

    void addInode(uint64_t id, uint64_t parent, uint32_t mode, uint64_t size, uint32_t bsdFlags, bool dstream, uint64_t dsSize) {
        Bytes v(92, 0);
        put(v, 0, parent, 8); put(v, 8, id, 8); put(v, 68, bsdFlags, 4); put(v, 80, mode, 2); put(v, 84, size, 8);
        if (dstream) {
            p16(v, 1); p16(v, 44);
            v.push_back(8); v.push_back(0); p16(v, 40);
            p64(v, dsSize); p64(v, dsSize); p64(v, 0); p64(v, 0); p64(v, 0);
        }
        add(hdr(id, 3), v, id, 3);
    }

    void addExtent(uint64_t id, uint64_t logical, uint64_t len, uint64_t phys) {
        Bytes k = hdr(id, 8);
        p64(k, logical);
        Bytes v;
        p64(v, len); p64(v, phys); p64(v, 0);
        add(k, v, id, 8);
    }

    void addXattr(uint64_t id, const std::string& name, const Bytes& data) {
        Bytes k = hdr(id, 4);
        p16(k, static_cast<uint16_t>(name.size() + 1));
        append(k, name);
        k.push_back(0);
        Bytes v;
        p16(v, 2); p16(v, static_cast<uint16_t>(data.size()));
        append(v, data);
        add(k, v, id, 4);
    }

    std::vector<Rec> recs_;
    std::map<std::string, Dir> dirs_;
    Bytes data_;
    uint64_t dataBlocks_ = 0;
    uint64_t nextId_ = 16;

};

}  // namespace fx
