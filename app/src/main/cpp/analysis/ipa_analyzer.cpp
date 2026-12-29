#include <algorithm>
#include <set>

#include "analyzer.h"
#include "classify.h"
#include "macho_peek.h"
#include "plist.h"

namespace ilayer::analysis {

namespace {

constexpr uint64_t kMaxPlistBytes = 8ull << 20;
constexpr uint64_t kMachOPrefixBytes = 96ull << 20;  // enough to reach an arm64 slice of a fat binary

std::string joinInts(const Plist* p) {
    std::string out;
    if (!p || !p->isArray()) return out;
    for (const auto& item : p->items) {
        if (!out.empty()) out += ", ";
        if (item.type == Plist::Type::Int) {
            out += item.integer == 1 ? "iPhone" : item.integer == 2 ? "iPad" : std::to_string(item.integer);
        }
    }
    return out;
}

std::string joinStrings(const Plist* p) {
    std::string out;
    if (!p || !p->isArray()) return out;
    for (const auto& item : p->items) {
        if (item.type != Plist::Type::String) continue;
        if (!out.empty()) out += ", ";
        out += item.text;
    }
    return out;
}

}  // namespace

void analyzeIpa(const ZipArchive& zip, AnalysisReport& r, AnalysisContext& ctx) {
    // Find the app bundle directories: Payload/<Name>.app/
    std::set<std::string> apps;
    uint64_t totalBytes = 0;
    for (const auto& e : zip.entries()) {
        totalBytes += e.uncompressedSize;
        if (e.name.rfind("Payload/", 0) != 0) continue;
        const size_t slash = e.name.find('/', 8);
        if (slash == std::string::npos) continue;
        const std::string dir = e.name.substr(0, slash);
        if (dir.size() > 4 && dir.compare(dir.size() - 4, 4, ".app") == 0) apps.insert(dir);
    }
    if (apps.empty()) {
        r.block("No Payload/<name>.app bundle found in the archive.");
        return;
    }
    const std::string appDir = *apps.begin();
    r.fact("Uncompressed size", humanSize(totalBytes));
    r.fact("App bundle", appDir.substr(8));
    if (apps.size() > 1) r.warn("The IPA contains " + std::to_string(apps.size()) + " app bundles; only the first is analyzed.");

    // Bundle contents overview.
    std::set<std::string> frameworks, plugins, swiftBundled;
    bool hasProvision = false, hasCodeSig = false;
    for (const auto& e : zip.entries()) {
        if (e.name.rfind(appDir + "/", 0) != 0) continue;
        const std::string rest = e.name.substr(appDir.size() + 1);
        if (rest.rfind("Frameworks/libswift", 0) == 0 && rest.find('/', 11) == std::string::npos)
            swiftBundled.insert(rest.substr(11));
        if (rest.rfind("Frameworks/", 0) == 0) {
            const size_t s = rest.find('/', 11);
            if (s != std::string::npos) frameworks.insert(rest.substr(11, s - 11));
        } else if (rest.rfind("PlugIns/", 0) == 0) {
            const size_t s = rest.find('/', 8);
            if (s != std::string::npos) plugins.insert(rest.substr(8, s - 8));
        } else if (rest == "embedded.mobileprovision") {
            hasProvision = true;
        } else if (rest.rfind("_CodeSignature/", 0) == 0) {
            hasCodeSig = true;
        }
    }

    ctx.setStage("Reading Info.plist", 0.2);
    const ZipEntry* infoEntry = zip.find(appDir + "/Info.plist");
    if (!infoEntry) {
        r.block("The app bundle has no Info.plist.");
        return;
    }
    std::vector<uint8_t> infoData;
    std::string error;
    if (!zip.readAll(*infoEntry, infoData, kMaxPlistBytes, &error)) {
        r.block("Cannot read Info.plist: " + error);
        return;
    }
    Plist info;
    if (!parsePlist(infoData.data(), infoData.size(), info, &error) || !info.isDict()) {
        r.block("Cannot parse Info.plist: " + (error.empty() ? std::string("not a dictionary") : error));
        return;
    }

    std::string name = info.stringOr("CFBundleDisplayName");
    if (name.empty()) name = info.stringOr("CFBundleName");
    if (name.empty()) name = appDir.substr(8, appDir.size() - 12);
    const std::string bundleId = info.stringOr("CFBundleIdentifier");
    const std::string exeName = info.stringOr("CFBundleExecutable");
    r.title = name;
    r.subtitle = bundleId;
    r.fact("Bundle identifier", bundleId.empty() ? "(missing)" : bundleId);
    r.fact("Version", info.stringOr("CFBundleShortVersionString", "?") + " (build " + info.stringOr("CFBundleVersion", "?") + ")");
    if (!info.stringOr("MinimumOSVersion").empty()) r.fact("Minimum iOS", info.stringOr("MinimumOSVersion"));
    const std::string family = joinInts(info.get("UIDeviceFamily"));
    if (!family.empty()) r.fact("Device family", family);
    const std::string caps = joinStrings(info.get("UIRequiredDeviceCapabilities"));
    if (!caps.empty()) r.fact("Required capabilities", caps);
    if (!info.stringOr("DTSDKName").empty()) r.fact("Built with SDK", info.stringOr("DTSDKName"));
    if (!frameworks.empty()) {
        std::string list;
        size_t shown = 0;
        for (const auto& f : frameworks) {
            if (shown++ == 6) {
                list += ", ...";
                break;
            }
            list += (list.empty() ? "" : ", ") + f;
        }
        r.fact("Bundled frameworks", std::to_string(frameworks.size()) + ": " + list);
    }
    if (!plugins.empty()) r.fact("App extensions", std::to_string(plugins.size()));
    r.fact("Code signature", hasCodeSig ? "present" : "absent");
    if (hasProvision) r.info("The app carries an embedded provisioning profile (a development or ad-hoc build).");

    if (exeName.empty()) {
        r.block("Info.plist has no CFBundleExecutable.");
        return;
    }
    const ZipEntry* exe = zip.find(appDir + "/" + exeName);
    if (!exe) {
        r.block("The main executable '" + exeName + "' listed in Info.plist is missing from the bundle.");
        return;
    }
    r.fact("Main executable", exeName + " (" + humanSize(exe->uncompressedSize) + ")");

    ctx.setStage("Inspecting the main executable", 0.5);
    if (ctx.cancelled()) return;
    constexpr uint64_t kFullReadLimit = 256ull << 20;  // read the whole binary for the Stage 2 analysis
    SourcePtr exeSource;
    if (exe->uncompressedSize <= kFullReadLimit) {
        std::vector<uint8_t> whole;
        if (zip.readAll(*exe, whole, kFullReadLimit, &error)) exeSource = std::make_shared<MemorySource>(std::move(whole));
    }
    if (!exeSource) exeSource = zip.prefixSource(*exe, kMachOPrefixBytes, &error);
    if (!exeSource) {
        r.block("Cannot read the main executable: " + error);
        return;
    }
    const MachOInfo mach = peekMachO(*exeSource);
    Candidate cand;
    cand.kind = "app";
    cand.title = name;
    cand.subtitle = bundleId;
    cand.path = appDir + "/" + exeName;

    if (!mach.valid) {
        r.block("The main executable is not a readable Mach-O file: " + mach.error);
        return;
    }
    {
        std::string archList;
        for (const auto& s : mach.slices) {
            if (!archList.empty()) archList += ", ";
            archList += cpuName(s.cpuType, s.cpuSubType);
        }
        r.fact("Architectures", archList + (mach.fat ? " (universal)" : ""));
        if (const MachOSlice* s = mach.preferred(); s && s->hasPlatform) {
            r.fact("Mach-O platform", (s->platform == 2 ? std::string("iOS ") : "platform " + std::to_string(s->platform) + " ") +
                                         "min " + formatVersion(s->minOs));
        }
    }
    const Classification cls = classifyMachO(mach, false);
    cand.arch = cls.arch;
    cand.requiresStage = cls.requiresStage;
    cand.requirement = cls.requirement;
    cand.blockers = cls.blockers;
    cand.notes = cls.notes;
    cand.dylibCount = cls.dylibCount;
    if (const MachOSlice* s = mach.preferred()) {
        std::string libs;
        size_t shown = 0;
        for (const auto& d : s->dylibs) {
            if (shown++ == 10) {
                libs += ", ...";
                break;
            }
            const size_t slash = d.rfind('/');
            libs += (libs.empty() ? "" : ", ") + (slash == std::string::npos ? d : d.substr(slash + 1));
        }
        if (!libs.empty()) r.fact("Linked libraries", std::to_string(s->dylibs.size()) + ": " + libs);
    }

    if (const MachOSlice* s = mach.preferred()) {
        auto det = std::make_shared<MachODetail>(analyzeMachO(*exeSource, *s));
        det->allImportedFunctions.clear();
        det->allImportedClasses.clear();
        if (det->hasSwift) {
            std::string v = (det->swiftTypeCount == 0 && det->swiftProtocolCount == 0)
                                ? std::string("pre-Swift 5 metadata layout (types are not counted); ")
                                : std::to_string(det->swiftTypeCount) + " types, " + std::to_string(det->swiftProtocolCount) + " protocols; ";
            if (!swiftBundled.empty()) {
                v += "Swift libraries are bundled in the app (" + std::to_string(swiftBundled.size()) + " files)";
                r.info("This is a Swift app that carries its own Swift runtime (libswiftCore.dylib and friends). iLayer can try to load those libraries; Swift support is experimental.");
            } else if (!det->swiftLibs.empty()) {
                v += "Swift libraries come from the system (iOS 12.2+ ABI); they live in the dyld shared cache";
                r.warn("This Swift app uses the Swift runtime from the system (dyld shared cache), which iLayer does not have yet.");
            } else {
                v += "no libswift dependency found";
            }
            r.fact("Swift", v);
        }
        cand.detail = std::move(det);
    }

    for (const auto& b : cls.blockers) r.block(b);
    if (cls.blockers.empty()) {
        r.info("The main executable is a valid, unencrypted arm64 Mach-O image. " + cls.requirement + ".");
    }
    r.warn("iLayer can load and run only simple programs so far (Foundation and libSystem are provided, UIKit is not). Use \"Try to run\" to see what this app needs.");
    r.candidates.push_back(std::move(cand));
}

}  // namespace ilayer::analysis
