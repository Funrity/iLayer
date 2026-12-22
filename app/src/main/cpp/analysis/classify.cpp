#include "classify.h"

#include <algorithm>

namespace ilayer::analysis {

namespace {

bool startsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }
bool contains(const std::string& s, const char* p) { return s.find(p) != std::string::npos; }

// Libraries that need only a libSystem-level compatibility layer.
bool isBasicLibrary(const std::string& n) {
    return contains(n, "/libSystem.B.dylib") || contains(n, "/libc++.1.dylib") ||
           contains(n, "/libc++abi.dylib") || contains(n, "/libz.1.dylib") || contains(n, "/libz.dylib") ||
           contains(n, "/libresolv.9.dylib") || contains(n, "/libcompression.dylib") ||
           contains(n, "/libsqlite3.dylib") || contains(n, "/libxml2.2.dylib");
}

}  // namespace

Classification classifyMachO(const MachOInfo& info, bool isSystemImage) {
    Classification c;
    const MachOSlice* slice = info.preferred();
    if (!info.valid || !slice) {
        c.requiresStage = 0;
        c.blockers.push_back("not a readable Mach-O file: " + info.error);
        return c;
    }
    c.arch = cpuName(slice->cpuType, slice->cpuSubType);
    c.dylibCount = static_cast<int>(slice->dylibs.size());

    if (!slice->isArm64()) {
        c.blockers.push_back(std::string("no arm64 slice (only ") + c.arch + "); iLayer targets 64-bit ARM");
    }
    if (slice->encrypted) {
        c.blockers.push_back("FairPlay-encrypted binary (cryptid=1); iLayer does not decrypt apps, use an unencrypted build");
    }
    if (slice->fileType != 2 && slice->fileType != 6 && slice->fileType != 8) {
        c.notes.push_back(std::string("file type: ") + fileTypeName(slice->fileType));
    }
    if (slice->hasPlatform && slice->platform != 2) {
        c.notes.push_back("built for Apple platform id " + std::to_string(slice->platform) +
                          " (iOS is 2); not an iPhone build");
        if (slice->platform == 7) c.blockers.push_back("iOS Simulator build (x86/arm64 simulator slice)");
    }
    if (slice->isArm64e()) {
        c.notes.push_back("arm64e: pointer-authentication instructions are rewritten at load time (experimental, no PAC needed)");
    }

    bool objc = false, foundation = false, uikit = false, swiftui = false, swiftRuntime = false;
    bool otherSystem = false, bundled = false;
    for (const auto& d : slice->dylibs) {
        if (contains(d, "/libobjc.A.dylib")) objc = true;
        else if (contains(d, "/SwiftUI.framework/")) swiftui = true;
        else if (contains(d, "/UIKit.framework/") || contains(d, "/UIKitCore.framework/")) uikit = true;
        else if (contains(d, "/Foundation.framework/") || contains(d, "/CoreFoundation.framework/")) foundation = true;
        else if (startsWith(d, "@rpath/") || startsWith(d, "@executable_path/") || startsWith(d, "@loader_path/")) {
            bundled = true;
            if (contains(d, "libswift")) swiftRuntime = true;
        } else if (contains(d, "/libswift")) swiftRuntime = true;
        else if (!isBasicLibrary(d)) otherSystem = true;
    }
    // Frameworks that UIKit-class apps always pull in are implied by UIKit.
    if (swiftui) {
        c.requiresStage = 8;
        c.requirement = "SwiftUI app: needs the Swift runtime and SwiftUI, which are beyond the current roadmap";
    } else if (uikit) {
        c.requiresStage = 6;
        c.requirement = "UIKit app: needs the loader, Objective-C runtime, Foundation and a UIKit subset (Stage 6)";
    } else if (foundation || otherSystem) {
        c.requiresStage = foundation && !otherSystem ? 5 : 7;
        c.requirement = foundation && !otherSystem
                            ? "uses Foundation/CoreFoundation: needs the loader, Objective-C runtime and Foundation (Stage 5)"
                            : "uses system frameworks that have no roadmap stage yet";
    } else if (objc) {
        c.requiresStage = 4;
        c.requirement = "uses the Objective-C runtime: needs the loader and Objective-C runtime (Stage 4)";
    } else {
        c.requiresStage = 3;
        c.requirement = "links only libSystem-level libraries: needs just the Mach-O loader and a libSystem layer (Stage 3)";
    }
    if (swiftRuntime && c.requiresStage < 7) {
        c.requiresStage = 7;
        c.requirement = "Swift app: needs the Swift runtime libraries, which have no roadmap stage yet";
    }
    if (bundled) c.notes.push_back("links frameworks bundled inside the app");
    if (isSystemImage) c.notes.push_back("system libraries live in the dyld shared cache");
    if (!slice->hasEntryPoint && slice->fileType == 2) c.notes.push_back("no entry point load command found");
    return c;
}

}  // namespace ilayer::analysis
