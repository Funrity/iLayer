// Host-side tests for the Stage 1 analysis code, using synthetic fixtures
// (see fixtures.h for what those do and do not prove).
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

#include <fstream>
#include <functional>
#include <set>
#include <string>

#include "analyzer.h"
#include "apfs.h"
#include "bytes.h"
#include "classify.h"
#include "dmg.h"
#include "fixtures.h"
#include "macho_peek.h"
#include "plist.h"
#include "report.h"
#include "session.h"
#include "zip.h"

using namespace ilayer::analysis;
using fx::Bytes;

namespace {

int gFailures = 0;
int gChecks = 0;

#define CHECK(cond)                                                                \
    do {                                                                           \
        ++gChecks;                                                                 \
        if (!(cond)) {                                                             \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            ++gFailures;                                                           \
        }                                                                          \
    } while (false)

SourcePtr mem(Bytes b) { return std::make_shared<MemorySource>(std::move(b)); }

bool contains(const std::string& h, const std::string& n) { return h.find(n) != std::string::npos; }

// Deterministic pseudo-random generator for fuzzing and "encrypted" data.
struct Lcg {
    uint64_t s;
    explicit Lcg(uint64_t seed) : s(seed) {}
    uint32_t next() {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        return static_cast<uint32_t>(s >> 33);
    }
};

Bytes randomBytes(size_t n, uint64_t seed) {
    Lcg r(seed);
    Bytes b(n);
    for (auto& v : b) v = static_cast<uint8_t>(r.next());
    return b;
}

fx::MachOSpec spec(std::vector<std::string> dylibs) {
    fx::MachOSpec s;
    s.dylibs = std::move(dylibs);
    return s;
}
const std::string kSys = "/usr/lib/libSystem.B.dylib";
const std::string kCxx = "/usr/lib/libc++.1.dylib";
const std::string kObjc = "/usr/lib/libobjc.A.dylib";
const std::string kFoundation = "/System/Library/Frameworks/Foundation.framework/Foundation";
const std::string kUIKit = "/System/Library/Frameworks/UIKit.framework/UIKit";

const Candidate* findCandidate(const AnalysisReport& r, const std::string& path) {
    for (const auto& c : r.candidates) {
        if (c.path == path) return &c;
    }
    return nullptr;
}

bool hasFinding(const AnalysisReport& r, Severity sev, const std::string& needle) {
    for (const auto& f : r.findings) {
        if (f.severity == sev && contains(f.text, needle)) return true;
    }
    return false;
}

// ----------------------------------------------------------------- ZIP ----

void testZip() {
    const Bytes big = randomBytes(300000, 1);
    std::vector<fx::ZipItem> items = {
        {"a.txt", fx::toBytes("hello zip"), true},
        {"dir/b.bin", big, true},
        {"stored.bin", fx::toBytes("stored data here"), false},
        {"empty", {}, false},
    };
    for (bool z64 : {false, true}) {
        auto zip = ZipArchive::open(mem(fx::buildZip(items, z64)), nullptr);
        CHECK(zip.has_value());
        if (!zip) continue;
        CHECK(zip->entries().size() == 4);
        std::string err;
        Bytes out;
        CHECK(zip->find("a.txt") && zip->readAll(*zip->find("a.txt"), out, 1 << 20, &err));
        CHECK(out == fx::toBytes("hello zip"));
        CHECK(zip->readAll(*zip->find("dir/b.bin"), out, 1 << 20, &err) && out == big);
        CHECK(!zip->readAll(*zip->find("dir/b.bin"), out, 1000, &err));  // limit enforced
        CHECK(zip->readAll(*zip->find("stored.bin"), out, 1 << 20, &err) && out == fx::toBytes("stored data here"));
        CHECK(zip->readAll(*zip->find("empty"), out, 1 << 20, &err) && out.empty());

        // Prefix reads stop early for deflated entries.
        CHECK(zip->readPrefix(*zip->find("dir/b.bin"), out, 1000, &err));
        CHECK(out.size() == 1000 && std::equal(out.begin(), out.end(), big.begin()));
        auto prefix = zip->prefixSource(*zip->find("dir/b.bin"), 5000, &err);
        CHECK(prefix && prefix->size() == big.size());
        uint8_t buf[16];
        CHECK(prefix && prefix->read(100, buf, 16) && std::memcmp(buf, big.data() + 100, 16) == 0);
        CHECK(prefix && !prefix->read(6000, buf, 16));  // beyond the decoded prefix

        auto stored = zip->storedData(*zip->find("stored.bin"), &err);
        CHECK(stored && stored->size() == 16);
        CHECK(!zip->storedData(*zip->find("a.txt"), &err));  // deflated: no random access
    }

    // Damaged inputs must fail cleanly.
    std::string err;
    CHECK(!ZipArchive::open(mem(randomBytes(5000, 2)), &err));
    CHECK(!ZipArchive::open(mem({1, 2, 3}), &err));
    Bytes good = fx::buildZip(items);
    Bytes cut(good.begin(), good.end() - 10);
    CHECK(!ZipArchive::open(mem(cut), &err));
    Bytes badCd = good;
    badCd[badCd.size() - 22 + 16] = 0xFF;  // central directory offset -> out of range
    badCd[badCd.size() - 22 + 17] = 0xFF;
    CHECK(!ZipArchive::open(mem(badCd), &err));
}

// --------------------------------------------------------------- plist ----

void testPlist() {
    const std::string xml = fx::xmlPlist(
        "<dict><!-- c --><key>s</key><string>a &amp; b &lt;&#65;&gt;</string><key>i</key><integer>-42</integer>"
        "<key>r</key><real>2.5</real><key>t</key><true/><key>f</key><false/>"
        "<key>d</key><data>aGVsbG8=</data><key>a</key><array><string>x</string><integer>7</integer></array>"
        "<key>n</key><dict><key>k</key><string>v</string></dict><key>e</key><dict/></dict>");
    Plist p;
    std::string err;
    CHECK(parsePlist(reinterpret_cast<const uint8_t*>(xml.data()), xml.size(), p, &err));
    CHECK(p.isDict());
    CHECK(p.stringOr("s") == "a & b <A>");
    CHECK(p.intOr("i") == -42);
    CHECK(p.get("r") && p.get("r")->real == 2.5);
    CHECK(p.boolOr("t") && !p.boolOr("f", true));
    CHECK(p.get("d") && p.get("d")->text == "hello");
    CHECK(p.get("a") && p.get("a")->items.size() == 2 && p.get("a")->items[1].integer == 7);
    CHECK(p.get("n") && p.get("n")->stringOr("k") == "v");
    CHECK(p.get("e") && p.get("e")->isDict());
    CHECK(p.stringOr("missing", "dflt") == "dflt");
    CHECK(p.intOr("s", 5) == 5);  // wrong type -> fallback

    fx::BplistValue vi, vs, vb, va;
    vi.kind = fx::BplistValue::Int; vi.i = 12;
    vs.kind = fx::BplistValue::Str; vs.s = "hi";
    vb.kind = fx::BplistValue::Bool; vb.b = true;
    va.kind = fx::BplistValue::BoolArray; va.arr = {true, false};
    const Bytes bin = fx::buildBplist({{"n", vi}, {"s", vs}, {"b", vb}, {"a", va}});
    Plist q;
    CHECK(parsePlist(bin.data(), bin.size(), q, &err));
    CHECK(q.isDict() && q.intOr("n") == 12 && q.stringOr("s") == "hi" && q.boolOr("b"));
    CHECK(q.get("a") && q.get("a")->items.size() == 2 && q.get("a")->items[0].boolean);

    // Malformed and hostile inputs.
    Plist bad;
    const std::string trunc = "<?xml version=\"1.0\"?><plist><dict><key>a</key><string>x";
    CHECK(!parsePlist(reinterpret_cast<const uint8_t*>(trunc.data()), trunc.size(), bad, &err));
    CHECK(!parsePlist(reinterpret_cast<const uint8_t*>("garbage"), 7, bad, &err));
    std::string deep = "<plist>";
    for (int i = 0; i < 5000; ++i) deep += "<array>";
    CHECK(!parsePlist(reinterpret_cast<const uint8_t*>(deep.data()), deep.size(), bad, &err));
    Bytes brokenBin = bin;
    brokenBin.resize(brokenBin.size() - 20);
    CHECK(!parsePlist(brokenBin.data(), brokenBin.size(), bad, &err));
    Bytes loop = bin;  // point the dict's first key reference at the dict itself
    loop[8 + 1] = 0;
    Plist l;
    (void)parsePlist(loop.data(), loop.size(), l, &err);  // must terminate (depth limit)
}

// -------------------------------------------------------------- Mach-O ----

void testMachO() {
    fx::MachOSpec s = spec({kSys, kCxx});
    s.minOs = (12u << 16) | (1u << 8);
    MemorySource thin(fx::buildMachO(s));
    MachOInfo info = peekMachO(thin);
    CHECK(info.valid && !info.fat && info.slices.size() == 1);
    const MachOSlice* sl = info.preferred();
    CHECK(sl && sl->isArm64() && !sl->isArm64e() && sl->hasEntryPoint && !sl->encrypted);
    CHECK(sl && sl->dylibs.size() == 2 && sl->dylibs[1] == kCxx);
    CHECK(sl && sl->hasPlatform && sl->platform == 2 && formatVersion(sl->minOs) == "12.1");

    fx::MachOSpec e = spec({kSys});
    e.hasEncryptionInfo = true;
    e.cryptId = 1;
    const MachOInfo encInfo = peekMachO(MemorySource(fx::buildMachO(e)));
    CHECK(encInfo.preferred() && encInfo.preferred()->encrypted);
    CHECK(!classifyMachO(encInfo, false).blockers.empty());

    fx::MachOSpec v7 = spec({kSys});
    v7.cpuType = 12;
    v7.cpuSubType = 9;
    fx::MachOSpec e64 = spec({kSys, kObjc});
    e64.cpuSubType = 2;
    Bytes fat = fx::buildFat({{12, 9, fx::buildMachO(v7)}, {0x0100000C, 2, fx::buildMachO(e64)}});
    const MachOInfo fatInfo = peekMachO(MemorySource(fat));
    CHECK(fatInfo.valid && fatInfo.fat && fatInfo.slices.size() == 2);
    CHECK(fatInfo.preferred() && fatInfo.preferred()->isArm64e() && fatInfo.preferred()->offset == 0x8000);
    CHECK(std::string(cpuName(fatInfo.slices[0].cpuType, fatInfo.slices[0].cpuSubType)) == "armv7");

    // Only a 32-bit slice: blocker.
    const MachOInfo only32 = peekMachO(MemorySource(fx::buildMachO(v7)));
    CHECK(!classifyMachO(only32, false).blockers.empty());

    CHECK(!peekMachO(MemorySource(fx::toBytes("#!/bin/sh\necho hi\n#padding padding padding"))).valid);
    CHECK(!peekMachO(MemorySource({1, 2, 3})).valid);
    Bytes trunc = fx::buildMachO(s);
    trunc.resize(40);
    CHECK(!peekMachO(MemorySource(trunc)).valid);
    // A Java class file has the same magic as a fat Mach-O.
    Bytes cls = fx::toBytes(std::string("\xCA\xFE\xBA\xBE\x00\x00\x00\x34", 8));
    cls.resize(100, 0);
    CHECK(!peekMachO(MemorySource(cls)).valid);
    // Load command size claiming more than the file.
    Bytes lie = fx::buildMachO(s);
    fx::put(lie, 20, 0xFFFFFF, 4);
    CHECK(!peekMachO(MemorySource(lie)).valid);

    // Stage classification.
    auto stageOf = [](std::vector<std::string> libs) {
        return classifyMachO(peekMachO(MemorySource(fx::buildMachO(spec(std::move(libs))))), true).requiresStage;
    };
    CHECK(stageOf({kSys, kCxx}) == 3);
    CHECK(stageOf({kSys, kObjc}) == 4);
    CHECK(stageOf({kSys, kObjc, kFoundation}) == 5);
    CHECK(stageOf({kSys, kObjc, kFoundation, kUIKit}) == 6);
    CHECK(stageOf({kSys, "/System/Library/Frameworks/SwiftUI.framework/SwiftUI"}) == 8);
    CHECK(stageOf({kSys, "/System/Library/Frameworks/IOKit.framework/IOKit"}) == 7);
    CHECK(stageOf({kSys, "@rpath/libswiftCore.dylib"}) == 7);
}

// ----------------------------------------------------------- DMG + GPT ----

void testMachODetail() {
    const Bytes img = fx::buildRichMachO();
    MemorySource src(img);
    const MachOInfo info = peekMachO(src);
    CHECK(info.valid && info.preferred());
    const MachODetail d = analyzeMachO(src, *info.preferred());
    CHECK(d.valid && d.error.empty());
    CHECK(d.arch == "arm64e" && d.fileType == "executable");
    CHECK(std::find(d.flags.begin(), d.flags.end(), "PIE") != d.flags.end());
    CHECK(d.uuid == "A0A1A2A3-A4A5-A6A7-A8A9-AAABACADAEAF");
    CHECK(d.sourceVersion == "1234.5.6.0.0");
    CHECK(d.platform == "iOS" && d.minOs == "12.0" && d.sdk == "12.1");
    CHECK(d.hasEntry && d.entryOffset == 0x800 && d.stackSize == 0x100000);
    CHECK(d.hasCodeSignature && d.codeSignatureSize == 0x400 && d.dyldInfo && !d.chainedFixups && !d.encrypted);
    CHECK(d.segments.size() == 2 && d.segments[0].name == "__TEXT" && d.segments[0].prot == "r-x" && d.segments[0].sections.size() == 3);
    CHECK(d.segments[1].name == "__DATA" && d.segments[1].prot == "rw-");
    CHECK(d.textSize == 0x100);
    CHECK(d.dylibs.size() == 4 && contains(d.dylibs[3].name, "UIKit"));
    CHECK(d.rpaths.size() == 1 && d.rpaths[0] == "@executable_path/Frameworks");
    CHECK(d.symbolsRead && d.symbolCount == 7 && d.undefinedCount == 6);
    // Imports grouped by library; libSystem has 2 functions, Foundation 2 (NSLog + a class), UIKit 1 (class).
    bool sys = false, fnd = false;
    for (const auto& g : d.imports) {
        if (contains(g.library, "libSystem")) sys = g.count == 2 && g.sample.size() == 2;
        if (contains(g.library, "Foundation")) fnd = g.count == 2;
    }
    CHECK(sys && fnd);
    CHECK(d.importedClassCount == 2 && d.importedClasses.size() == 2);
    CHECK(d.allImportedClasses == (std::vector<std::string>{"NSObject", "UIView"}));
    CHECK(d.allImportedFunctions.size() == 4);
    CHECK(d.hasObjc && !d.hasSwift && d.objcClassCount == 2 && d.objcSelectorCount == 3);
    CHECK(d.objcClassNames == (std::vector<std::string>{"AppDelegate", "ViewController"}));
    CHECK(std::find(d.loadCommands.begin(), d.loadCommands.end(), "LC_SYMTAB") != d.loadCommands.end());

    // 32-bit slices are reported, not guessed.
    fx::MachOSpec armv7;
    armv7.cpuType = 12;
    // (peek rejects nothing here; analyzeMachO says 64-bit only)
    {
        Bytes a32 = fx::buildMachO(armv7);
        a32[0] = 0xCE;  // MH_MAGIC, 32-bit
        MemorySource s32(a32);
        const MachOInfo i32 = peekMachO(s32);
        CHECK(i32.valid && !analyzeMachO(s32, i32.slices[0]).valid);
    }
    // Truncated / damaged images never crash and say what went wrong.
    for (size_t cut : {size_t(40), size_t(200), size_t(0x1000), size_t(0x1100), size_t(0x1130)}) {
        Bytes t(img.begin(), img.begin() + static_cast<std::ptrdiff_t>(std::min(cut, img.size())));
        MemorySource ts(t);
        const MachOInfo ti = peekMachO(ts);
        if (ti.valid) (void)analyzeMachO(ts, *ti.preferred());
    }
    CHECK(true);
}

void testDmgAndGpt() {
    Bytes partition = randomBytes(1400 * 512, 5);
    std::fill(partition.begin() + 300 * 512, partition.begin() + 1300 * 512, 0);  // long zero run -> empty chunks
    const Bytes disk = fx::buildGptDisk(partition, fx::apfsGuid());
    const Bytes image = fx::buildDmg(disk);

    std::string err;
    auto dmg = DmgImage::open(mem(image), &err);
    CHECK(dmg != nullptr);
    if (!dmg) return;
    CHECK(dmg->size() == disk.size());
    CHECK(dmg->stats().zlib > 0 && dmg->stats().raw > 0 && dmg->stats().zero > 0);

    Bytes all(disk.size());
    CHECK(dmg->read(0, all.data(), all.size()) && all == disk);
    Lcg r(9);
    for (int i = 0; i < 200; ++i) {  // random unaligned reads
        const size_t off = r.next() % disk.size();
        const size_t len = std::min<size_t>(r.next() % 70000, disk.size() - off);
        Bytes got(len);
        CHECK(dmg->read(off, got.data(), len) && std::equal(got.begin(), got.end(), disk.begin() + static_cast<std::ptrdiff_t>(off)));
    }
    uint8_t b;
    CHECK(!dmg->read(disk.size(), &b, 1));
    CHECK(dmg->read(disk.size(), &b, 0));

    const auto parts = findPartitions(*dmg, &err);
    CHECK(parts.size() == 1 && parts[0].kind == PartitionKind::Apfs);
    CHECK(parts[0].firstByte == 64 * 512 && parts[0].byteLength == partition.size() && parts[0].name == "Untitled");

    CHECK(!DmgImage::open(mem(randomBytes(4096, 6)), &err));
    Bytes noPlist = image;
    noPlist[noPlist.size() - 512 + 224 + 7] = 0;  // plist length -> 0
    for (int i = 0; i < 7; ++i) noPlist[noPlist.size() - 512 + 224 + static_cast<size_t>(i)] = 0;
    CHECK(!DmgImage::open(mem(noPlist), &err));

    // Corrupt compressed data: reads fail instead of returning garbage.
    Bytes damaged = image;
    for (size_t i = 0; i < damaged.size() * 8 / 10; i += 97) damaged[i] ^= 0x5A;
    auto bad = DmgImage::open(mem(damaged), &err);
    CHECK(bad != nullptr);
    if (bad) {
        Bytes sink(disk.size());
        CHECK(!bad->read(0, sink.data(), sink.size()));
        CHECK(bad->failedReads() > 0);
    }
}

// ---------------------------------------------------------------- APFS ----

struct TestVolume {
    fx::ApfsImage img;
    Bytes bigFile = randomBytes(10000, 77);
    Bytes sparse = randomBytes(3 * 4096, 78);
    Bytes rsrcData = Bytes(70000);
    Bytes note = fx::toBytes("compressed text, repeated: abcabcabcabcabcabcabcabcabcabc");

    TestVolume() {
        img.addFile("/sbin/launchd", fx::buildMachO(spec({kSys})));
        img.addFile("/usr/libexec/simpled", fx::buildMachO(spec({kSys, kCxx})));
        img.addFile("/usr/share/big.bin", bigFile);
        fx::ApfsImage::FileOpts sp;
        sp.sparseMiddle = true;
        std::fill(sparse.begin() + 4096, sparse.begin() + 8192, 0);
        img.addFile("/usr/share/sparse.bin", sparse, sp);
        fx::ApfsImage::FileOpts cz;
        cz.compressedZlib = true;
        cz.mode = 0100644;
        img.addFile("/usr/share/note.txt", note, cz);
        for (size_t i = 0; i < rsrcData.size(); ++i) rsrcData[i] = static_cast<uint8_t>("iLayer resource fork "[i % 21]);
        fx::ApfsImage::FileOpts rz;
        rz.compressedRsrc = true;
        rz.mode = 0100644;
        img.addFile("/usr/share/rsrc.txt", rsrcData, rz);
        img.addFile("/usr/share/empty", {});
        fx::ApfsImage::FileOpts nd;
        nd.noDstream = true;
        img.addFile("/usr/share/nodstream", fx::buildMachO(spec({kSys})), nd);
        img.addSymlink("/lnk", "usr/libexec");
        img.addSymlink("/abs", "/sbin/launchd");
        img.addSymlink("/loop", "/loop");
        for (int i = 0; i < 80; ++i) img.addFile("/many/f" + std::to_string(i), fx::toBytes("file " + std::to_string(i)));
    }
};

void testApfs() {
    TestVolume tv;
    std::string err;
    const Bytes image = tv.img.build();
    auto vol = ApfsVolume::open(mem(image), &err);
    CHECK(vol != nullptr);
    if (!vol) {
        std::printf("  open error: %s\n", err.c_str());
        return;
    }
    CHECK(vol->info().name == "iLayerTest" && vol->info().blockSize == 4096);
    CHECK(vol->info().superblockChecksumOk && vol->info().xid == 2 && vol->info().flaggedUnencrypted);
    CHECK(vol->info().volumeCount == 1);

    auto id = vol->resolve("/sbin/launchd");
    CHECK(id.has_value());
    auto st = id ? vol->stat(*id) : std::nullopt;
    CHECK(st && st->isRegular() && st->size == 512);
    CHECK(vol->resolve("/usr/libexec/simpled").has_value());
    CHECK(!vol->resolve("/usr/libexec/nope").has_value());
    CHECK(!vol->resolve("/nope/deeper").has_value());
    CHECK(vol->resolve("/usr/../sbin/./launchd") == id);
    CHECK(vol->resolve("sbin//launchd") == id);

    // Symlinks (relative, absolute, loops).
    CHECK(vol->resolve("/lnk/simpled") == vol->resolve("/usr/libexec/simpled"));
    CHECK(vol->resolve("/abs") == id);
    const auto lnk = vol->resolve("/lnk", false);
    CHECK(lnk && vol->stat(*lnk) && vol->stat(*lnk)->isSymlink());
    CHECK(!vol->resolve("/loop").has_value());

    // Directory listing across several tree leaves.
    std::vector<ApfsDirEntry> entries;
    const auto many = vol->resolve("/many");
    CHECK(many && vol->listDir(*many, entries) && entries.size() == 80);
    std::set<std::string> names;
    for (const auto& e : entries) names.insert(e.name);
    CHECK(names.count("f0") && names.count("f79") && !names.count("f80"));
    auto f42 = vol->resolve("/many/f42");
    Bytes data;
    CHECK(f42 && vol->readFile(*f42, data, 1 << 20, &err) && data == fx::toBytes("file 42"));

    // File contents.
    auto big = vol->resolve("/usr/share/big.bin");
    CHECK(big && vol->readFile(*big, data, 1 << 20, &err) && data == tv.bigFile);
    CHECK(big && !vol->readFile(*big, data, 100, &err));  // size limit
    auto sparseId = vol->resolve("/usr/share/sparse.bin");
    CHECK(sparseId && vol->readFile(*sparseId, data, 1 << 20, &err) && data == tv.sparse);
    auto note = vol->resolve("/usr/share/note.txt");
    CHECK(note && vol->stat(*note) && vol->stat(*note)->compressed());
    CHECK(note && vol->readFile(*note, data, 1 << 20, &err) && data == tv.note);
    auto rs = vol->resolve("/usr/share/rsrc.txt");  // decmpfs type 4, two 64 KiB blocks
    CHECK(rs && vol->readFile(*rs, data, 1 << 20, &err) && data == tv.rsrcData);
    auto nods = vol->resolve("/usr/share/nodstream");
    CHECK(nods && vol->stat(*nods) && vol->stat(*nods)->size == 0);          // size record missing...
    CHECK(nods && vol->openFile(*nods, &err) && vol->openFile(*nods, &err)->size() == 4096);  // ...extent end used
    CHECK(nods && contains(vol->debugDescribe(*nods), "head=cffaedfe"));
    auto empty = vol->resolve("/usr/share/empty");
    CHECK(empty && vol->readFile(*empty, data, 1 << 20, &err) && data.empty());
    auto dirAsFile = vol->resolve("/usr");
    CHECK(dirAsFile && !vol->openFile(*dirAsFile, &err));
    CHECK(vol->readErrors() == 0);

    // Partition-level wrappers: reading through GPT + DMG gives the same view.
    const Bytes disk = fx::buildGptDisk(image, fx::apfsGuid());
    auto dmg = DmgImage::open(mem(fx::buildDmg(disk)), &err);
    CHECK(dmg != nullptr);
    if (dmg) {
        const auto parts = findPartitions(*dmg, &err);
        CHECK(parts.size() == 1);
        if (!parts.empty()) {
            auto v2 = ApfsVolume::open(std::make_shared<SliceSource>(dmg, parts[0].firstByte, parts[0].byteLength), &err);
            CHECK(v2 != nullptr);
            auto b2 = v2 ? v2->resolve("/usr/share/big.bin") : std::nullopt;
            CHECK(b2 && v2->readFile(*b2, data, 1 << 20, &err) && data == tv.bigFile);
        }
    }

    // Case-insensitive volumes.
    fx::ApfsImage ci;
    ci.incompat = 1;
    ci.addFile("/Sbin/LaunchD", fx::buildMachO(spec({kSys})));
    auto civol = ApfsVolume::open(mem(ci.build()), &err);
    CHECK(civol && civol->info().caseInsensitive && civol->resolve("/sbin/launchd").has_value());

    // Wrong checksums: opens with a warning flag, never crashes.
    fx::ApfsImage badsum;
    badsum.corruptChecksums = true;
    badsum.addFile("/a", fx::toBytes("x"));
    auto bsv = ApfsVolume::open(mem(badsum.build()), &err);
    CHECK(bsv && !bsv->info().superblockChecksumOk && bsv->resolve("/a").has_value());

    // Not APFS at all.
    CHECK(!ApfsVolume::open(mem(randomBytes(1 << 16, 3)), &err));
    CHECK(!ApfsVolume::open(mem(Bytes(100, 0)), &err));
}

// ---------------------------------------------------------- end to end ----

struct IpswOpts {
    std::string productType = "iPhone11,4";
    bool deflateDmg = false;
    bool encryptedRootfs = false;
    bool hfsPartition = false;
    bool corruptApfs = false;
};

Bytes makeIpsw(const IpswOpts& o = {}) {
    TestVolume tv;
    tv.img.corruptChecksums = o.corruptApfs;
    tv.img.addFile("/System/Library/CoreServices/SystemVersion.plist",
                   fx::toBytes(fx::xmlPlist("<dict><key>ProductName</key><string>iPhone OS</string><key>ProductVersion</key>"
                                            "<string>12.1</string><key>ProductBuildVersion</key><string>16B92</string></dict>")));
    tv.img.addFile("/usr/libexec/objcd", fx::buildMachO(spec({kSys, kObjc})));
    tv.img.addFile("/usr/libexec/foundationd", fx::buildMachO(spec({kSys, kObjc, kFoundation})));
    tv.img.addFile("/usr/libexec/notmacho", fx::toBytes("#!/bin/sh\n# a script that is long enough to be inspected\n"));
    {
        fx::MachOSpec v7 = spec({kSys});
        v7.cpuType = 12;
        tv.img.addFile("/usr/libexec/armv7d", fx::buildMachO(v7));
        fx::MachOSpec enc = spec({kSys});
        enc.hasEncryptionInfo = true;
        enc.cryptId = 1;
        tv.img.addFile("/usr/libexec/encrypted", fx::buildMachO(enc));
    }
    tv.img.addFile("/System/Library/PrivateFrameworks/X.framework/xd", fx::buildMachO(spec({kSys})));
    auto daemon = [](const std::string& label, const std::string& exe) {
        return fx::toBytes(fx::xmlPlist("<dict><key>Label</key><string>" + label + "</string><key>ProgramArguments</key><array><string>" +
                                        exe + "</string></array></dict>"));
    };
    tv.img.addFile("/System/Library/LaunchDaemons/com.test.simpled.plist", daemon("com.test.simpled", "/usr/libexec/simpled"));
    tv.img.addFile("/System/Library/LaunchDaemons/com.test.xd.plist", daemon("com.test.xd", "/System/Library/PrivateFrameworks/X.framework/xd"));
    tv.img.addFile("/Applications/Demo.app/Info.plist", fx::toBytes(fx::infoPlist("Demo", "com.test.demo", "Demo App")));
    tv.img.addFile("/Applications/Demo.app/Demo", fx::buildMachO(spec({kSys, kObjc, kFoundation, kUIKit})));
    tv.img.addFile("/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e", Bytes(5000, 7));

    Bytes disk;
    if (o.encryptedRootfs) {
        disk = randomBytes(2 << 20, 99);
    } else if (o.hfsPartition) {
        static const uint8_t hfs[16] = {0x00, 0x53, 0x46, 0x48, 0x00, 0x00, 0xAA, 0x11, 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC};
        disk = fx::buildGptDisk(Bytes(64 * 512, 1), hfs);
    } else {
        disk = fx::buildGptDisk(tv.img.build(), fx::apfsGuid());
    }

    const std::string manifest = fx::xmlPlist(
        "<dict><key>ProductVersion</key><string>12.1</string><key>ProductBuildVersion</key><string>16B92</string>"
        "<key>SupportedProductTypes</key><array><string>" + o.productType + "</string></array>"
        "<key>BuildIdentities</key><array><dict><key>Info</key><dict><key>DeviceClass</key><string>d331ap</string></dict>"
        "<key>Manifest</key><dict><key>OS</key><dict><key>Info</key><dict><key>Path</key><string>038-12345-001.dmg</string>"
        "</dict></dict></dict></dict></array></dict>");
    std::vector<fx::ZipItem> items = {
        {"BuildManifest.plist", fx::toBytes(manifest), true},
        {"Restore.plist", fx::toBytes(fx::xmlPlist("<dict/>")), true},
        {"kernelcache.release.iphone11", randomBytes(4096, 11), true},
        {"038-12345-001.dmg", fx::buildDmg(disk), o.deflateDmg},
    };
    return fx::buildZip(items);
}

AnalysisReport analyze(const Bytes& file, const std::string& name, AnalysisContext* ctxIn = nullptr) {
    AnalysisContext local;
    return analyzeFile(mem(file), name, ctxIn ? *ctxIn : local);
}

Bytes makeIpa(const fx::MachOSpec& exeSpec, bool fat = false, const std::string& extraInfo = "", bool rich = false) {
    Bytes exe = rich ? fx::buildRichMachO() : fx::buildMachO(exeSpec);
    if (fat) {
        fx::MachOSpec v7 = spec({kSys});
        v7.cpuType = 12;
        v7.cpuSubType = 9;
        exe = fx::buildFat({{12, 9, fx::buildMachO(v7)}, {exeSpec.cpuType, exeSpec.cpuSubType, exe}});
    }
    std::vector<fx::ZipItem> items = {
        {"Payload/Demo.app/Info.plist", fx::toBytes(fx::infoPlist("Demo", "com.example.demo", "Demo App", extraInfo)), true},
        {"Payload/Demo.app/Demo", exe, true},
        {"Payload/Demo.app/_CodeSignature/CodeResources", fx::toBytes("x"), true},
        {"Payload/Demo.app/Frameworks/Lib.framework/Lib", fx::buildMachO(spec({kSys})), true},
        {"Payload/Demo.app/embedded.mobileprovision", fx::toBytes("profile"), true},
    };
    return fx::buildZip(items);
}

void testIpaAnalysis() {
    // A healthy UIKit app, universal binary.
    {
        const AnalysisReport r = analyze(makeIpa(spec({kSys, kObjc, kFoundation, kUIKit}), true), "demo.ipa");
        CHECK(r.kind == "ipa");
        CHECK(r.title == "Demo App" && r.subtitle == "com.example.demo");
        CHECK(r.candidates.size() == 1);
        if (!r.candidates.empty()) {
            const Candidate& c = r.candidates[0];
            CHECK(c.kind == "app" && c.arch == "arm64" && c.requiresStage == 6 && c.blockers.empty());
            CHECK(c.dylibCount == 4);
        }
        CHECK(!hasFinding(r, Severity::Blocker, ""));
        CHECK(hasFinding(r, Severity::Warning, "cannot run this app yet"));
        bool arch = false, fw = false;
        for (const auto& f : r.facts) {
            if (f.label == "Architectures" && contains(f.value, "armv7") && contains(f.value, "arm64") && contains(f.value, "universal")) arch = true;
            if (f.label == "Bundled frameworks" && contains(f.value, "Lib.framework")) fw = true;
        }
        CHECK(arch && fw);
    }
    // FairPlay-encrypted app.
    {
        fx::MachOSpec e = spec({kSys, kObjc, kFoundation, kUIKit});
        e.hasEncryptionInfo = true;
        e.cryptId = 1;
        const AnalysisReport r = analyze(makeIpa(e), "store.ipa");
        CHECK(hasFinding(r, Severity::Blocker, "FairPlay"));
        CHECK(r.candidates.size() == 1 && !r.candidates[0].blockers.empty());
    }
    // 32-bit only and simulator builds.
    {
        fx::MachOSpec v7 = spec({kSys});
        v7.cpuType = 12;
        CHECK(hasFinding(analyze(makeIpa(v7), "old.ipa"), Severity::Blocker, "no arm64 slice"));
        fx::MachOSpec sim = spec({kSys});
        sim.platform = 7;
        CHECK(hasFinding(analyze(makeIpa(sim), "sim.ipa"), Severity::Blocker, "Simulator"));
    }
    // Missing pieces.
    {
        std::vector<fx::ZipItem> noExe = {{"Payload/Demo.app/Info.plist", fx::toBytes(fx::infoPlist("Gone", "x.y", "Z")), true}};
        CHECK(hasFinding(analyze(fx::buildZip(noExe), "a.ipa"), Severity::Blocker, "missing from the bundle"));
        std::vector<fx::ZipItem> noInfo = {{"Payload/Demo.app/Demo", fx::buildMachO(spec({kSys})), true}};
        CHECK(hasFinding(analyze(fx::buildZip(noInfo), "b.ipa"), Severity::Blocker, "no Info.plist"));
        std::vector<fx::ZipItem> badExe = {{"Payload/Demo.app/Info.plist", fx::toBytes(fx::infoPlist("Demo", "x.y", "Z")), true},
                                           {"Payload/Demo.app/Demo", fx::toBytes("not a mach-o file at all, just text"), true}};
        CHECK(hasFinding(analyze(fx::buildZip(badExe), "c.ipa"), Severity::Blocker, "not a readable Mach-O"));
    }
    // Not an IPA/IPSW at all.
    {
        const AnalysisReport zipOnly = analyze(fx::buildZip({{"readme.txt", fx::toBytes("hi"), true}}), "x.zip");
        CHECK(zipOnly.kind == "unknown" && hasFinding(zipOnly, Severity::Blocker, "neither an IPA"));
        const AnalysisReport junk = analyze(randomBytes(10000, 4), "junk.bin");
        CHECK(junk.kind == "unknown" && hasFinding(junk, Severity::Blocker, "ZIP"));
    }
}

void testIpaDetail() {
    const AnalysisReport r = analyze(makeIpa(spec({kSys}), false, "", true), "rich.ipa");
    CHECK(r.candidates.size() == 1 && r.candidates[0].detail);
    if (r.candidates.size() != 1 || !r.candidates[0].detail) return;
    const MachODetail& d = *r.candidates[0].detail;
    CHECK(d.valid && d.symbolsRead && d.undefinedCount == 6 && d.importedClassCount == 2 && d.objcClassCount == 2);
    const std::string json = r.toJson();
    CHECK(contains(json, "\"detail\":{") && contains(json, "\"importedClasses\":[\"NSObject\",\"UIView\"]"));
    CHECK(contains(json, "\"objcClassNames\":[\"AppDelegate\",\"ViewController\"]") && contains(json, "\"importStats\":["));
    if (const char* dir = std::getenv("ILAYER_TEST_OUT")) std::ofstream(std::string(dir) + "/ipa_detail_report.json") << json;
}

void testIpswAnalysis() {
    {
        const AnalysisReport r = analyze(makeIpsw(), "firmware.ipsw");
        CHECK(r.kind == "ipsw");
        CHECK(r.title == "iOS 12.1 (16B92)");
        CHECK(!hasFinding(r, Severity::Blocker, ""));

        // Only apps are offered: system tools and daemons are not reported.
        CHECK(!findCandidate(r, "/sbin/launchd"));
        CHECK(!findCandidate(r, "/usr/libexec/simpled"));
        CHECK(!findCandidate(r, "/usr/libexec/foundationd"));
        CHECK(!findCandidate(r, "/System/Library/PrivateFrameworks/X.framework/xd"));
        for (const auto& c : r.candidates) CHECK(c.kind == "app");
        const Candidate* demo = findCandidate(r, "/Applications/Demo.app/Demo");
        CHECK(demo && demo->detail && demo->detail->valid && demo->detail->symbolsRead == false);
        CHECK(demo && demo->kind == "app" && demo->requiresStage == 6 && demo->title == "Demo App" && demo->subtitle == "com.test.demo");

        // Ranking: unblocked first, ascending stage, blocked last.
        CHECK(!r.candidates.empty() && r.candidates.front().blockers.empty());
        bool seenBlocked = false, order = true;
        int lastStage = 0;
        for (const auto& c : r.candidates) {
            if (!c.blockers.empty()) seenBlocked = true;
            else if (seenBlocked) order = false;
            if (c.blockers.empty()) {
                if (c.requiresStage < lastStage) order = false;
                lastStage = c.requiresStage;
            }
        }
        CHECK(order);

        bool osFact = false, cacheFact = false, volFact = false;
        for (const auto& f : r.facts) {
            if (f.label == "OS inside the rootfs" && contains(f.value, "12.1")) osFact = true;
            if (f.label == "dyld shared cache" && contains(f.value, "arm64e")) cacheFact = true;
            if (f.label == "Volume" && contains(f.value, "iLayerTest")) volFact = true;
        }
        CHECK(osFact && cacheFact && volFact);

        const std::string json = r.toJson();
        CHECK(json.front() == '{' && json.back() == '}' && contains(json, "\"candidates\""));
        if (const char* dir = std::getenv("ILAYER_TEST_JSON_DIR")) {
            std::ofstream(std::string(dir) + "/ipsw_report.json") << json;
        }
    }
    CHECK(hasFinding(analyze(makeIpsw({"iPhone4,1"}), "old.ipsw"), Severity::Blocker, "32-bit"));
    {
        IpswOpts o;
        o.deflateDmg = true;
        CHECK(hasFinding(analyze(makeIpsw(o), "z.ipsw"), Severity::Blocker, "deflate-compressed"));
        IpswOpts enc;
        enc.encryptedRootfs = true;
        const AnalysisReport r = analyze(makeIpsw(enc), "enc.ipsw");
        CHECK(hasFinding(r, Severity::Blocker, "encrypted") && r.candidates.empty());
        IpswOpts hfs;
        hfs.hfsPartition = true;
        CHECK(hasFinding(analyze(makeIpsw(hfs), "hfs.ipsw"), Severity::Blocker, "HFS+"));
        IpswOpts bad;
        bad.corruptApfs = true;
        const AnalysisReport rb = analyze(makeIpsw(bad), "bad.ipsw");
        CHECK(hasFinding(rb, Severity::Warning, "checksum") && !rb.candidates.empty());
    }
    {
        AnalysisContext ctx;
        ctx.cancel();
        const AnalysisReport r = analyze(makeIpsw(), "c.ipsw", &ctx);
        CHECK(r.cancelled && r.candidates.empty());
    }
}

// The file-descriptor entry point used by JNI: real file, pipe, bad fd, busy.
void testSession() {
    char path[] = "/tmp/ilayer_test_XXXXXX";
    const int tmp = mkstemp(path);
    CHECK(tmp >= 0);
    if (tmp < 0) return;
    const Bytes ipa = makeIpa(spec({kSys, kObjc, kFoundation, kUIKit}));
    CHECK(write(tmp, ipa.data(), ipa.size()) == static_cast<ssize_t>(ipa.size()));
    close(tmp);

    const int fd = open(path, O_RDONLY);
    const std::string json = runAnalysis(fd, "from-fd.ipa");
    CHECK(contains(json, "\"kind\":\"ipa\"") && contains(json, "com.example.demo"));
    CHECK(analysisProgress() == "1|Idle");
    CHECK(fcntl(fd, F_GETFD) == -1);  // the descriptor was closed by the callee
    cancelAnalysis();                 // no-op when idle

    int pipefd[2];
    CHECK(pipe(pipefd) == 0);
    write(pipefd[1], "x", 1);
    const std::string pipeJson = runAnalysis(pipefd[0], "pipe");
    CHECK(contains(pipeJson, "not seekable") || contains(pipeJson, "Cannot open"));
    close(pipefd[1]);

    CHECK(contains(runAnalysis(-1, "bad"), "Cannot open the selected file"));
    unlink(path);
}

// Mutates metadata of valid files and checks that analysis neither crashes nor
// hangs (run this test under ASan/UBSan for the real value).
void testFuzz() {
    const Bytes ipsw = makeIpsw();
    const Bytes ipa = makeIpa(spec({kSys, kObjc, kFoundation, kUIKit}), true);
    // ILAYER_FUZZ_SCALE=N multiplies the number of rounds (default 1).
    const int scale = std::getenv("ILAYER_FUZZ_SCALE") ? std::max(1, std::atoi(std::getenv("ILAYER_FUZZ_SCALE"))) : 1;
    Lcg r(2024 + static_cast<uint64_t>(scale));
    int analyzed = 0;
    for (int round = 0; round < 300 * scale; ++round) {
        Bytes m = (round % 3 == 0) ? ipa : ipsw;
        const bool ipsw_ = (round % 3 != 0);
        const int flips = 1 + static_cast<int>(r.next() % 12);
        for (int i = 0; i < flips; ++i) {
            size_t pos;
            // Aim at structures: the head (headers), the tail (central directory / koly).
            switch (r.next() % 3) {
                case 0: pos = r.next() % std::min<size_t>(m.size(), 4096); break;
                case 1: pos = m.size() - 1 - r.next() % std::min<size_t>(m.size(), 3000); break;
                default: pos = r.next() % m.size(); break;
            }
            m[pos] = static_cast<uint8_t>(r.next());
        }
        if (r.next() % 8 == 0) m.resize(m.size() - r.next() % std::min<size_t>(m.size(), 2000));
        const AnalysisReport rep = analyze(m, ipsw_ ? "f.ipsw" : "f.ipa");
        (void)rep.toJson();
        ++analyzed;
    }
    CHECK(analyzed == 300 * scale);

    // Deep Mach-O analysis on damaged images (aimed at the header, symbol table and strings).
    const Bytes rich = fx::buildRichMachO();
    int deep = 0;
    for (int round = 0; round < 3000 * scale; ++round) {
        Bytes m = rich;
        const int flips = 1 + static_cast<int>(r.next() % 10);
        for (int i = 0; i < flips; ++i) {
            const size_t pos = (r.next() % 2) ? r.next() % 0x500 : r.next() % m.size();
            m[pos] = static_cast<uint8_t>(r.next());
        }
        if (r.next() % 6 == 0) m.resize(m.size() - r.next() % (m.size() / 2));
        MemorySource ms(m);
        const MachOInfo mi = peekMachO(ms);
        if (mi.valid) {
            const MachODetail dd = analyzeMachO(ms, *mi.preferred());
            AnalysisReport rep;
            Candidate c;
            c.detail = std::make_shared<MachODetail>(dd);
            rep.candidates.push_back(c);
            (void)rep.toJson();
            ++deep;
        }
    }
    CHECK(deep > 0);

    // Mutations at the logical level of the APFS image (metadata blocks) and DMG.
    TestVolume tv;
    const Bytes apfs = tv.img.build();
    for (int round = 0; round < 400 * scale; ++round) {
        Bytes m = apfs;
        const int flips = 1 + static_cast<int>(r.next() % 20);
        for (int i = 0; i < flips; ++i) {
            const size_t block = r.next() % (m.size() / 4096);
            m[block * 4096 + r.next() % 4096] = static_cast<uint8_t>(r.next());
        }
        std::string err;
        auto v = ApfsVolume::open(mem(m), &err);
        if (!v) continue;
        std::vector<ApfsDirEntry> entries;
        for (const char* path : {"/", "/sbin", "/usr/libexec", "/many", "/lnk", "/loop"}) {
            if (auto id = v->resolve(path)) {
                v->listDir(*id, entries);
                (void)v->stat(*id);
            }
        }
        for (const char* path : {"/sbin/launchd", "/usr/share/big.bin", "/usr/share/sparse.bin", "/usr/share/note.txt"}) {
            if (auto id = v->resolve(path)) {
                Bytes data;
                (void)v->readFile(*id, data, 1 << 20, &err);
            }
        }
    }
}

}  // namespace

int main() {
    testZip();
    testPlist();
    testMachO();
    testMachODetail();
    testDmgAndGpt();
    testApfs();
    testIpaAnalysis();
    testIpaDetail();
    testIpswAnalysis();
    testSession();
    testFuzz();
    std::printf("%d checks, %d failures\n", gChecks, gFailures);
    return gFailures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
