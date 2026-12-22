// IPSW analysis: BuildManifest -> rootfs DMG -> APFS -> system binaries.
//
// Everything here is read-only and defensive: each step that fails adds a
// finding and the analysis continues with what it still can do.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>

#include "analyzer.h"
#include "apfs.h"
#include "classify.h"
#include "dmg.h"
#include "macho_peek.h"
#include "plist.h"

namespace ilayer::analysis {

namespace {

constexpr uint64_t kMaxPlistBytes = 32ull << 20;
constexpr size_t kMaxCandidatesScanned = 1500;
constexpr size_t kMaxCandidatesReported = 400;
constexpr size_t kMaxLaunchPlists = 500;

const Plist* path(const Plist* p, std::initializer_list<const char*> keys) {
    for (const char* k : keys) {
        if (!p) return nullptr;
        p = p->get(k);
    }
    return p;
}

std::string str(const Plist* p) { return (p && p->type == Plist::Type::String) ? p->text : std::string(); }

// iPhone6,x (A7) and later, iPad4,x and later, iPod7,1 and later are 64-bit.
// Returns 1 for 64-bit, 0 for 32-bit, -1 if the product type is not recognized.
int deviceIs64Bit(const std::string& productType) {
    struct Rule {
        const char* prefix;
        int firstMajor64;
    };
    static const Rule rules[] = {{"iPhone", 6}, {"iPad", 4}, {"iPod", 7}};
    for (const auto& rule : rules) {
        const std::string prefix = rule.prefix;
        if (productType.rfind(prefix, 0) != 0) continue;
        const int major = std::atoi(productType.c_str() + prefix.size());
        if (major <= 0) return -1;
        return major >= rule.firstMajor64 ? 1 : 0;
    }
    return -1;
}

double entropyBitsPerByte(const std::vector<uint8_t>& d) {
    if (d.empty()) return 0;
    uint64_t counts[256] = {0};
    for (uint8_t b : d) ++counts[b];
    double e = 0;
    for (uint64_t c : counts) {
        if (!c) continue;
        const double p = static_cast<double>(c) / static_cast<double>(d.size());
        e -= p * std::log2(p);
    }
    return e;
}

std::string lastComponent(const std::string& p) {
    const size_t s = p.rfind('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

struct Scanner {
    ApfsVolume& vol;
    AnalysisReport& report;
    AnalysisContext& ctx;
    std::set<std::string> seenPaths{};
    std::map<std::string, std::string> daemonLabels{};  // executable path -> launchd label
    size_t scanned = 0;
    size_t machoCount = 0;
    size_t unreadable = 0;
    // Why files were not reported (diagnostics for "found too few programs").
    std::map<std::string, size_t> rejected{};
    std::vector<std::string> rejectSamples{};
    std::map<std::string, int> funcUse{}, classUse{};  // import -> number of programs using it
    void reject(const std::string& reason, const std::string& path, const std::string& detail = "") {
        ++rejected[reason];
        if (rejectSamples.size() < 30) rejectSamples.push_back(path + ": " + reason + (detail.empty() ? "" : " (" + detail + ")"));
    }
    bool stop() const { return ctx.cancelled() || scanned >= kMaxCandidatesScanned; }

    // Inspects one file: returns true if it was a Mach-O executable.
    bool inspectExecutable(uint64_t id, const std::string& fullPath, const std::string& kind,
                           const std::string& title, const std::string& subtitle) {
        if (seenPaths.count(fullPath)) return false;
        ++scanned;
        std::string err;
        const auto st = vol.stat(id);
        if (!st) {
            reject("no inode record", fullPath);
            return false;
        }
        if (!st->isRegular()) {
            reject("not a regular file", fullPath, "mode " + std::to_string(st->mode));
            return false;
        }
        auto file = vol.openFile(id, &err);
        if (!file) {
            ++unreadable;
            reject("cannot open", fullPath, err);
            return false;
        }
        if (file->size() < 64) {
            reject("smaller than 64 bytes", fullPath, "size " + std::to_string(file->size()));
            return false;
        }
        const MachOInfo mach = peekMachO(*file);
        if (!mach.valid) {
            std::string head;
            uint8_t b[8] = {0};
            if (file->read(0, b, 8)) {
                char hex[4];
                for (uint8_t v : b) {
                    std::snprintf(hex, sizeof(hex), "%02x", v);
                    head += hex;
                }
            }
            reject("not a readable Mach-O", fullPath, "head " + head + ", " + mach.error);
            return false;
        }
        const MachOSlice* slice = mach.preferred();
        if (!slice || slice->fileType != 2) {
            reject("Mach-O but not an executable", fullPath, slice ? std::string(fileTypeName(slice->fileType)) : "no slice");
            return false;  // executables only
        }
        seenPaths.insert(fullPath);  // only recognized programs are final; others may be retried
        ++machoCount;
        Classification cls = classifyMachO(mach, true);

        Candidate c;
        c.kind = kind;
        c.title = title;
        c.subtitle = subtitle;
        c.path = fullPath;
        c.arch = cls.arch;
        c.requiresStage = cls.requiresStage;
        c.requirement = cls.requirement;
        c.blockers = cls.blockers;
        c.notes = cls.notes;
        c.dylibCount = cls.dylibCount;
        {
            auto det = std::make_shared<MachODetail>(analyzeMachO(*file, *slice));
            for (const auto& f : det->allImportedFunctions) ++funcUse[f];
            for (const auto& k : det->allImportedClasses) ++classUse[k];
            det->allImportedFunctions.clear();
            det->allImportedFunctions.shrink_to_fit();
            det->allImportedClasses.clear();
            det->allImportedClasses.shrink_to_fit();
            c.detail = std::move(det);
        }
        auto label = daemonLabels.find(fullPath);
        if (label != daemonLabels.end() && c.subtitle.empty()) c.subtitle = "launchd: " + label->second;
        if (fullPath == "/sbin/launchd") {
            c.title = "launchd (init, PID 1)";
            c.requiresStage = 7;
            c.requirement = "the iOS init process: depends on Mach IPC, XPC and kernel services that no roadmap stage covers yet";
        }
        report.candidates.push_back(std::move(c));
        return true;
    }

    void scanDirectory(const std::string& dirPath, const std::string& kind) {
        if (stop()) return;
        const auto dirId = vol.resolve(dirPath);
        std::vector<ApfsDirEntry> entries;
        if (!dirId || !vol.listDir(*dirId, entries)) return;
        report.log.push_back("scanning " + dirPath + " (" + std::to_string(entries.size()) + " entries)");
        for (const auto& e : entries) {
            if (stop()) return;
            if (e.type != 8) continue;  // regular files only (symlinks are skipped on purpose)
            inspectExecutable(e.id, dirPath + "/" + e.name, kind, e.name, "");
        }
    }

    void scanAppsIn(const std::string& dirPath) {
        if (stop()) return;
        const auto dirId = vol.resolve(dirPath);
        std::vector<ApfsDirEntry> entries;
        if (!dirId || !vol.listDir(*dirId, entries)) return;
        for (const auto& e : entries) {
            if (stop()) return;
            if (e.type != 4 || e.name.size() < 5 || e.name.compare(e.name.size() - 4, 4, ".app") != 0) continue;
            std::vector<ApfsDirEntry> inner;
            if (!vol.listDir(e.id, inner)) continue;
            const ApfsDirEntry* infoEntry = nullptr;
            for (const auto& f : inner) {
                if (f.name == "Info.plist" && f.type == 8) infoEntry = &f;
            }
            std::string name = e.name.substr(0, e.name.size() - 4), bundleId, exeName = name;
            if (infoEntry) {
                std::vector<uint8_t> data;
                Plist info;
                std::string err;
                if (vol.readFile(infoEntry->id, data, 4ull << 20, &err) &&
                    parsePlist(data.data(), data.size(), info, &err) && info.isDict()) {
                    if (!info.stringOr("CFBundleDisplayName").empty()) name = info.stringOr("CFBundleDisplayName");
                    else if (!info.stringOr("CFBundleName").empty()) name = info.stringOr("CFBundleName");
                    bundleId = info.stringOr("CFBundleIdentifier");
                    if (!info.stringOr("CFBundleExecutable").empty()) exeName = info.stringOr("CFBundleExecutable");
                }
            }
            for (const auto& f : inner) {
                if (f.name == exeName && f.type == 8) {
                    inspectExecutable(f.id, dirPath + "/" + e.name + "/" + exeName, "app", name, bundleId);
                    break;
                }
            }
        }
    }

    void scanLaunchDaemons() {
        const std::string dir = "/System/Library/LaunchDaemons";
        const auto dirId = vol.resolve(dir);
        std::vector<ApfsDirEntry> entries;
        if (!dirId || !vol.listDir(*dirId, entries)) return;
        size_t parsed = 0;
        for (const auto& e : entries) {
            if (ctx.cancelled() || parsed >= kMaxLaunchPlists) break;
            if (e.type != 8 || e.name.size() < 7 || e.name.compare(e.name.size() - 6, 6, ".plist") != 0) continue;
            std::vector<uint8_t> data;
            Plist p;
            std::string err;
            if (!vol.readFile(e.id, data, 1u << 20, &err) || !parsePlist(data.data(), data.size(), p, &err) ||
                !p.isDict()) {
                continue;
            }
            ++parsed;
            std::string exe = p.stringOr("Program");
            if (exe.empty()) {
                const Plist* args = p.get("ProgramArguments");
                if (args && args->isArray() && !args->items.empty()) exe = str(&args->items[0]);
            }
            if (!exe.empty() && exe[0] == '/') daemonLabels[exe] = p.stringOr("Label", e.name);
        }
        report.fact("Launch daemon plists", std::to_string(parsed) + " (" + std::to_string(daemonLabels.size()) + " distinct programs)");
        // Daemons outside the standard directories are reached through their plists.
        for (const auto& [exe, label] : daemonLabels) {
            if (stop()) return;
            if (seenPaths.count(exe)) continue;
            const auto id = vol.resolve(exe);
            if (!id) continue;
            inspectExecutable(*id, exe, "daemon", lastComponent(exe), "launchd: " + label);
        }
    }
};

std::string rootfsEntryName(const Plist& manifest, const ZipArchive& zip) {
    // BuildManifest: BuildIdentities[*].Manifest.OS.Info.Path
    const Plist* identities = manifest.get("BuildIdentities");
    if (identities && identities->isArray()) {
        for (const auto& identity : identities->items) {
            const std::string p = str(path(&identity, {"Manifest", "OS", "Info", "Path"}));
            if (!p.empty() && zip.find(p)) return p;
        }
    }
    // Fallback: the largest .dmg in the archive.
    const ZipEntry* best = nullptr;
    for (const auto& e : zip.entries()) {
        if (e.name.size() > 4 && e.name.compare(e.name.size() - 4, 4, ".dmg") == 0) {
            if (!best || e.uncompressedSize > best->uncompressedSize) best = &e;
        }
    }
    return best ? best->name : std::string();
}

}  // namespace

void analyzeIpsw(const ZipArchive& zip, AnalysisReport& r, AnalysisContext& ctx) {
    std::string error;

    // ------------------------------------------------------------ manifest --
    ctx.setStage("Reading firmware manifest", 0.04);
    Plist manifest;
    bool haveManifest = false;
    if (const ZipEntry* e = zip.find("BuildManifest.plist")) {
        std::vector<uint8_t> data;
        if (zip.readAll(*e, data, kMaxPlistBytes, &error) && parsePlist(data.data(), data.size(), manifest, &error)) {
            haveManifest = manifest.isDict();
        } else {
            r.warn("BuildManifest.plist could not be read: " + error);
        }
    }
    std::string productType, version = manifest.stringOr("ProductVersion"), build = manifest.stringOr("ProductBuildVersion");
    if (haveManifest) {
        const Plist* types = manifest.get("SupportedProductTypes");
        if (types && types->isArray() && !types->items.empty()) productType = str(&types->items[0]);
    }
    if (version.empty()) {
        if (const ZipEntry* e = zip.find("Restore.plist")) {
            std::vector<uint8_t> data;
            Plist restore;
            if (zip.readAll(*e, data, kMaxPlistBytes, &error) && parsePlist(data.data(), data.size(), restore, &error)) {
                version = restore.stringOr("ProductVersion");
                build = restore.stringOr("ProductBuildVersion");
                if (productType.empty()) {
                    const Plist* types = restore.get("SupportedProductTypes");
                    if (types && types->isArray() && !types->items.empty()) productType = str(&types->items[0]);
                }
            }
        }
    }
    r.title = "iOS " + (version.empty() ? std::string("firmware") : version) + (build.empty() ? "" : " (" + build + ")");
    r.subtitle = productType;
    if (!version.empty()) r.fact("iOS version", version + (build.empty() ? "" : " build " + build));
    if (!productType.empty()) r.fact("Device", productType);
    if (haveManifest) {
        const Plist* ids = manifest.get("BuildIdentities");
        if (ids && ids->isArray() && !ids->items.empty()) {
            const std::string deviceClass = ids->items[0].get("Info") ? ids->items[0].get("Info")->stringOr("DeviceClass") : "";
            if (!deviceClass.empty()) r.fact("Board", deviceClass);
        }
    }
    switch (deviceIs64Bit(productType)) {
        case 0:
            r.block("This firmware is for a 32-bit device; iLayer supports 64-bit ARM (arm64) only.");
            break;
        case -1:
            r.warn("Could not tell whether the target device is 64-bit from its product type.");
            break;
        default:
            break;
    }

    // ------------------------------------------------------- archive overview --
    for (const auto& e : zip.entries()) {
        if (e.name.rfind("kernelcache", 0) == 0) r.fact("Kernelcache", e.name + " (" + humanSize(e.uncompressedSize) + ")");
    }

    // ---------------------------------------------------------------- rootfs --
    if (ctx.cancelled()) return;
    ctx.setStage("Locating the root filesystem", 0.08);
    const std::string rootfsName = rootfsEntryName(manifest, zip);
    if (rootfsName.empty()) {
        r.block("No root filesystem disk image (.dmg) found in the IPSW.");
        return;
    }
    const ZipEntry* rootfs = zip.find(rootfsName);
    r.fact("Root filesystem image", rootfsName + " (" + humanSize(rootfs->uncompressedSize) + ")");
    if (rootfs->method != 0) {
        r.block("The root filesystem image is deflate-compressed inside the IPSW, so it cannot be read with random access. "
                "Extract the .ipsw (unzip) and re-pack it with the .dmg stored, or use an IPSW whose .dmg is stored uncompressed.");
        return;
    }
    SourcePtr dmgFile = zip.storedData(*rootfs, &error);
    if (!dmgFile) {
        r.block("Cannot access the root filesystem image: " + error);
        return;
    }

    ctx.setStage("Opening the disk image", 0.12);
    auto dmg = DmgImage::open(dmgFile, &error);
    if (!dmg) {
        r.block("The root filesystem image is not a readable UDIF disk image: " + error);
        return;
    }
    {
        const auto& s = dmg->stats();
        r.fact("Disk image", humanSize(s.sectors * 512) + ", " + std::to_string(s.chunks) + " chunks (zlib " +
                                 std::to_string(s.zlib) + ", lzfse " + std::to_string(s.lzfse) + ", raw " +
                                 std::to_string(s.raw) + ", empty " + std::to_string(s.zero) + ")");
        if (s.unsupportedChunks() > 0) {
            r.warn(std::to_string(s.unsupportedChunks()) +
                   " chunks use a compression format iLayer cannot read (bzip2/ADC); files stored there will be unreadable.");
        }
    }

    ctx.setStage("Reading the partition table", 0.16);
    const auto partitions = findPartitions(*dmg, &error);
    const Partition* apfsPart = nullptr;
    bool hfs = false;
    for (const auto& p : partitions) {
        r.log.push_back("partition '" + p.name + "' at " + std::to_string(p.firstByte) + ", " + humanSize(p.byteLength) +
                        (p.kind == PartitionKind::Apfs ? " [APFS]" : p.kind == PartitionKind::HfsPlus ? " [HFS+]" : ""));
        if (p.kind == PartitionKind::Apfs && !apfsPart) apfsPart = &p;
        if (p.kind == PartitionKind::HfsPlus) hfs = true;
    }
    if (!apfsPart) {
        if (hfs) {
            r.block("The root filesystem is HFS+ (iOS 10.2 and earlier); only APFS is supported.");
        } else {
            // Distinguish "unknown" from "encrypted" with a crude entropy check.
            auto head = readVector(*dmg, 0, static_cast<size_t>(std::min<uint64_t>(dmg->size(), 1u << 20)));
            const double e = head ? entropyBitsPerByte(*head) : 0;
            if (e > 7.5) {
                r.block("The disk image has no readable partition table and its content looks random (entropy " +
                        std::to_string(e).substr(0, 4) + " bits/byte): it is probably encrypted. iLayer does not decrypt firmware.");
            } else {
                r.block("No APFS partition found in the disk image" + (error.empty() ? std::string() : ": " + error));
            }
        }
        return;
    }

    ctx.setStage("Opening the APFS volume", 0.2);
    auto part = std::make_shared<SliceSource>(dmg, apfsPart->firstByte, apfsPart->byteLength);
    auto vol = ApfsVolume::open(part, &error);
    if (!vol) {
        r.block("Cannot open the APFS filesystem: " + error);
        return;
    }
    {
        const auto& i = vol->info();
        r.fact("Volume", (i.name.empty() ? std::string("(unnamed)") : i.name) + ", " + std::to_string(i.numFiles) + " files, " +
                             std::to_string(i.numDirs) + " directories");
        r.fact("APFS block size", std::to_string(i.blockSize));
        if (!i.superblockChecksumOk) r.warn("The APFS superblock checksum could not be verified; data may be damaged.");
        if (!i.flaggedUnencrypted) r.warn("The volume is not flagged as unencrypted; file contents may be unreadable.");
        if (i.volumeCount > 1) r.info("The container holds " + std::to_string(i.volumeCount) + " volumes; the first one is analyzed.");
    }

    // ------------------------------------------------------- OS identification --
    if (const auto id = vol->resolve("/System/Library/CoreServices/SystemVersion.plist")) {
        std::vector<uint8_t> data;
        Plist sv;
        if (vol->readFile(*id, data, 1u << 20, &error) && parsePlist(data.data(), data.size(), sv, &error) && sv.isDict()) {
            r.fact("OS inside the rootfs", sv.stringOr("ProductName", "iOS") + " " + sv.stringOr("ProductVersion", "?") +
                                              " (" + sv.stringOr("ProductBuildVersion", "?") + ")");
        }
    } else {
        r.warn("SystemVersion.plist was not found; the filesystem may be unreadable or not an iOS system volume.");
    }
    {
        std::vector<ApfsDirEntry> entries;
        if (const auto dir = vol->resolve("/System/Library/Caches/com.apple.dyld"); dir && vol->listDir(*dir, entries)) {
            for (const auto& e : entries) {
                if (e.name.rfind("dyld_shared_cache", 0) == 0 && e.name.find('.') == std::string::npos) {
                    const auto st = vol->stat(e.id);
                    r.fact("dyld shared cache", e.name + (st ? " (" + humanSize(st->size) + ")" : ""));
                }
            }
        }
    }

    // ------------------------------------------------------------ executables --
    Scanner scan{*vol, r, ctx};
    ctx.setStage("Scanning applications", 0.5);
    scan.scanAppsIn("/Applications");
    scan.scanAppsIn("/System/Library/CoreServices");

    if (!scan.rejected.empty()) {
        std::string why;
        for (const auto& [reason, n] : scan.rejected) why += (why.empty() ? "" : "; ") + reason + ": " + std::to_string(n);
        r.log.push_back("rejected files by reason: " + why);
        for (const auto& line : scan.rejectSamples) r.log.push_back("rejected " + line);
        if (scan.machoCount * 4 < scan.scanned) {
            r.warn("Only " + std::to_string(scan.machoCount) + " of " + std::to_string(scan.scanned) +
                   " inspected files were recognized as programs (" + why + "). Details are in the report log.");
        }
    }
    r.fact("Apps found", std::to_string(scan.machoCount) + " (of " + std::to_string(scan.scanned) + " files inspected)");
    if (scan.scanned >= kMaxCandidatesScanned) r.warn("The scan stopped after " + std::to_string(kMaxCandidatesScanned) + " files.");
    if (scan.unreadable > 0) r.warn(std::to_string(scan.unreadable) + " files could not be read (compressed with an unsupported method or damaged).");
    if (vol->readErrors() > 0) r.warn(std::to_string(vol->readErrors()) + " filesystem blocks could not be read.");
    if (scan.machoCount == 0 && !ctx.cancelled()) {
        r.block("No Mach-O executables were found. If the filesystem opened correctly the files may be encrypted or compressed in an unsupported way.");
    }

    // Cross-app statistics: what a loader / runtime would need to provide first.
    {
        auto top = [&](const std::map<std::string, int>& m, const char* kind, size_t n) {
            std::vector<std::pair<std::string, int>> v(m.begin(), m.end());
            std::stable_sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
            for (size_t i = 0; i < v.size() && i < n; ++i) r.importStats.push_back({v[i].first, kind, v[i].second});
        };
        top(scan.funcUse, "function", 60);
        top(scan.classUse, "class", 60);
        r.fact("Distinct imported functions", std::to_string(scan.funcUse.size()));
        r.fact("Distinct imported ObjC classes", std::to_string(scan.classUse.size()));
    }

    // Rank: usable first, then by the stage that would be needed.
    auto kindRank = [](const std::string& k) { return k == "app" ? 0 : k == "tool" ? 1 : 2; };
    std::stable_sort(r.candidates.begin(), r.candidates.end(), [&](const Candidate& a, const Candidate& b) {
        if (a.blockers.empty() != b.blockers.empty()) return a.blockers.empty();
        if (a.requiresStage != b.requiresStage) return a.requiresStage < b.requiresStage;
        if (kindRank(a.kind) != kindRank(b.kind)) return kindRank(a.kind) < kindRank(b.kind);
        if (a.dylibCount != b.dylibCount) return a.dylibCount < b.dylibCount;
        return a.title < b.title;
    });
    if (r.candidates.size() > kMaxCandidatesReported) {
        r.fact("Candidates listed", std::to_string(kMaxCandidatesReported) + " of " + std::to_string(r.candidates.size()));
        r.candidates.resize(kMaxCandidatesReported);
    }

    r.warn("Most system apps are tiny stubs whose real code lives in the dyld shared cache, so they will not run yet. arm64e (A12+) apps are loaded with their pointer-authentication instructions rewritten (experimental). \"Try to run\" shows what each one needs.");
}

bool readIpswFile(const ZipArchive& zip, const std::string& filePath, std::vector<uint8_t>& out, uint64_t maxBytes, std::string* error) {
    std::string err;
    auto fail = [&](const std::string& m) {
        if (error) *error = m;
        return false;
    };
    Plist manifest;
    if (const ZipEntry* e = zip.find("BuildManifest.plist")) {
        std::vector<uint8_t> data;
        if (zip.readAll(*e, data, kMaxPlistBytes, &err)) parsePlist(data.data(), data.size(), manifest, &err);
    }
    const std::string rootfsName = rootfsEntryName(manifest, zip);
    if (rootfsName.empty()) return fail("no root filesystem image in the IPSW");
    const ZipEntry* rootfs = zip.find(rootfsName);
    if (!rootfs || rootfs->method != 0) return fail("the root filesystem image is compressed inside the IPSW");
    SourcePtr dmgFile = zip.storedData(*rootfs, &err);
    if (!dmgFile) return fail("cannot access the root filesystem image: " + err);
    auto dmg = DmgImage::open(dmgFile, &err);
    if (!dmg) return fail("the root filesystem image is not readable: " + err);
    const auto partitions = findPartitions(*dmg, &err);
    const Partition* apfsPart = nullptr;
    for (const auto& p : partitions) {
        if (p.kind == PartitionKind::Apfs) {
            apfsPart = &p;
            break;
        }
    }
    if (!apfsPart) return fail("no APFS partition in the disk image");
    auto part = std::make_shared<SliceSource>(dmg, apfsPart->firstByte, apfsPart->byteLength);
    auto vol = ApfsVolume::open(part, &err);
    if (!vol) return fail("cannot open the APFS filesystem: " + err);
    const auto id = vol->resolve(filePath);
    if (!id) return fail("'" + filePath + "' was not found in the filesystem");
    if (!vol->readFile(*id, out, maxBytes, &err)) return fail("cannot read '" + filePath + "': " + err);
    return true;
}

}  // namespace ilayer::analysis
