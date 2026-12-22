#include "selftest.h"

#include <cstring>

#if defined(__aarch64__) && (defined(__linux__) || defined(__ANDROID__))
#include <sys/auxv.h>
#endif

#include "../analysis/bytes.h"
#include "../analysis/macho_peek.h"
#include "../objc/objc_runtime.h"
#include "libsystem_shim.h"
#include "loader.h"
#include "runner.h"
#include "selftest_images.h"

namespace ilayer::loader {

namespace {

using analysis::MemorySource;

struct Check {
    SelfTestCase& c;
    bool ok = true;
    void expect(bool cond, const std::string& what) {
        c.lines.push_back(std::string(cond ? "ok    " : "FAIL  ") + what);
        if (!cond) ok = false;
    }
};

template <size_t N>
SelfTestCase runCase(const std::string& name, const uint8_t (&image)[N], bool expectTrap, bool chained) {
    SelfTestCase tc;
    tc.name = name;
    Check ck{tc};
    MemorySource src(std::vector<uint8_t>(image, image + N));
    const analysis::MachOInfo info = analysis::peekMachO(src);
    if (!info.valid || !info.preferred()) {
        tc.lines.push_back("FAIL  the embedded image is not a valid Mach-O");
        return tc;
    }
    LibSystemShim shim;
    std::string err;
    auto img = loadImage(src, *info.preferred(), shim, &err);
    if (!img) {
        tc.lines.push_back("FAIL  load: " + err);
        return tc;
    }
    const LoadStats& st = img->stats();
    tc.lines.push_back("info  " + std::to_string(st.segments) + " segments, " + std::to_string(st.rebases) + " rebases, " +
                       std::to_string(st.binds) + " binds, " + std::to_string(st.lazyBinds) + " lazy binds, " +
                       (st.chained ? "chained fixups" : "classic dyld info") + ", slide 0x" + [&] {
                           char b[32];
                           std::snprintf(b, sizeof(b), "%llx", static_cast<unsigned long long>(img->slide()));
                           return std::string(b);
                       }());
    ck.expect(st.chained == chained, chained ? "uses chained fixups" : "uses classic dyld info");
    ck.expect(st.rebases >= (expectTrap ? 1u : 6u), "pointers were rebased");

    if (!expectTrap) {
        ck.expect(img->unresolved().empty(), "every import was resolved");
        ck.expect(st.lazyBinds + st.binds >= 5, "imports were bound");
        auto sym = [&](const char* n) { return img->findSymbol(n); };
        auto* gval = static_cast<int*>(sym("_gval"));
        auto* gptr = static_cast<int**>(sym("_gptr"));
        auto* gstrs = static_cast<const char**>(sym("_gstrs"));
        auto* gfns = static_cast<void**>(sym("_gfns"));
        auto* gwrite = static_cast<void**>(sym("_gwrite"));
        ck.expect(gval && gptr && gstrs && gfns && gwrite, "data symbols are found");
        if (gval && gptr && gstrs && gfns && gwrite) {
            ck.expect(*gval == 40, "_gval holds 40");
            ck.expect(*gptr == gval, "_gptr points at _gval (rebase)");
            ck.expect(std::strcmp(gstrs[0], "alpha") == 0 && std::strcmp(gstrs[2], "gamma") == 0, "string pointer table (rebases)");
            const uintptr_t lo = img->base(), hi = img->base() + img->mappedSize();
            ck.expect(reinterpret_cast<uintptr_t>(gfns[0]) >= lo && reinterpret_cast<uintptr_t>(gfns[1]) < hi && gfns[0] != gfns[1],
                      "function pointer table points into the image");
            ck.expect(*gwrite == shim.resolve("/usr/lib/libSystem.B.dylib", "_write"), "_gwrite is bound to the libSystem shim");
        }
    } else {
        bool found = false;
        for (const auto& u : img->unresolved()) found = found || u.symbol == "_does_not_exist";
        ck.expect(found, "the missing import _does_not_exist is bound to a trap");
    }
    ck.expect(img->hasMain() && img->findSymbol("_main") == img->entryPoint(), "entry point is _main");

    if (canExecuteGuestCode()) {
        tc.executed = true;
        const RunResult r = runMain(*img, {"selftest"});
        ck.expect(r.started, "the program started");
        if (!expectTrap) {
            ck.expect(r.completed && !r.crashed, "the program finished" + (r.crashed ? ": " + r.crash : std::string()));
            ck.expect(r.exitCode == 42, "main returned 42 (got " + std::to_string(r.exitCode) + ")");
            ck.expect(r.output.find("hello from a Mach-O binary") != std::string::npos, "output has the puts() line");
            ck.expect(r.output.find("direct write ok") != std::string::npos, "output has the write() line");
        } else {
            ck.expect(r.crashed, "the program crashed on the missing function");
            ck.expect(r.crash.find("unresolved import _does_not_exist") != std::string::npos, "the crash names the missing import");
            ck.expect(r.output.find("about to call a missing function") != std::string::npos, "output before the crash is kept");
        }
        if (r.crashed) tc.lines.push_back("info  crash: " + r.crash);
        if (!r.output.empty()) tc.lines.push_back("info  program output: " + r.output);
    } else {
        tc.lines.push_back("info  execution skipped: this host cannot run ARM64 code");
    }
    tc.passed = ck.ok;
    return tc;
}

template <size_t N>
SelfTestCase runObjcCase(const std::string& name, const uint8_t (&image)[N], const char* okLine, size_t minClasses = 1, bool expectPac = false) {
    SelfTestCase tc;
    tc.name = name;
    Check ck{tc};
    MemorySource src(std::vector<uint8_t>(image, image + N));
    const analysis::MachOInfo info = analysis::peekMachO(src);
    if (!info.valid || !info.preferred()) {
        tc.lines.push_back("FAIL  the embedded image is not a valid Mach-O");
        return tc;
    }
    LibSystemShim libsys;
    objc::ObjcShim objcShim;
    objc::CompositeResolver resolver({&libsys, &objcShim});
    objc::ImageSummary sum;
    std::string err;
    auto img = loadImage(src, *info.preferred(), resolver, &err, [&](LoadedImage& li, std::string& e) { return objc::registerImage(li, &sum, &e); });
    if (!img) {
        tc.lines.push_back("FAIL  load: " + err);
        return tc;
    }
    tc.lines.push_back("info  ObjC metadata: " + std::to_string(sum.classes) + " classes, " + std::to_string(sum.categories) + " categories, " +
                       std::to_string(sum.selectorRefs) + " selector refs, " + std::to_string(sum.loadMethods) + " +load");
    for (const auto& w : sum.warnings) tc.lines.push_back("info  warning: " + w);
    ck.expect(img->unresolved().empty(), "every import was resolved");
    ck.expect(sum.classes >= minClasses, "classes were registered");
    if (expectPac) {
        tc.lines.push_back("info  arm64e: " + std::to_string(img->stats().pacPatched) + " PAuth instructions rewritten");
        ck.expect(img->stats().pacPatched >= 10, "PAuth instructions were rewritten");
    }
    ck.expect(objc::lookUpClass("NSObject") != nullptr, "NSObject is known");
    if (canExecuteGuestCode()) {
        tc.executed = true;
        const RunResult r = runMain(*img, {"selftest"});
        ck.expect(r.started, "the program started");
        ck.expect(r.completed && !r.crashed, "the program finished" + (r.crashed ? ": " + r.crash : std::string()));
        ck.expect(r.exitCode == 42, "main returned 42 (got " + std::to_string(r.exitCode) + ")");
        ck.expect(r.output.find(okLine) != std::string::npos, std::string("output has \"") + okLine + "\"");
        if (r.crashed) tc.lines.push_back("info  crash: " + r.crash);
        if (!r.output.empty()) tc.lines.push_back("info  program output: " + r.output);
    } else {
        tc.lines.push_back("info  execution skipped: this host cannot run ARM64 code");
    }
    tc.passed = ck.ok;
    return tc;
}

std::string jsonEscape(const std::string& s) {
    std::string o;
    for (unsigned char ch : s) {
        switch (ch) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (ch < 0x20) { char b[8]; std::snprintf(b, sizeof(b), "\\u%04x", ch); o += b; }
                else o.push_back(static_cast<char>(ch));
        }
    }
    return o;
}

}  // namespace

SelfTestResult runLoaderSelfTest() {
    SelfTestResult r;
    r.executionAvailable = canExecuteGuestCode();
#if defined(__aarch64__) && (defined(__linux__) || defined(__ANDROID__))
    {
        const unsigned long hw = getauxval(AT_HWCAP);
        const bool pac = (hw & (1ul << 30)) != 0;  // HWCAP_PACA
        r.hostInfo = std::string("ARM64 CPU, pointer authentication (PAC): ") + (pac ? "available" : "NOT available") +
                     (pac ? " (not needed: arm64e code is rewritten to plain ARM64)" : " - arm64e iOS binaries run with their PAuth instructions rewritten");
    }
#else
    r.hostInfo = "host is not ARM64";
#endif
    r.cases.push_back(runCase("Classic dyld info (iOS 12 style)", fixtures::k_selftest_classic, false, false));
    r.cases.push_back(runCase("Chained fixups (iOS 14 style)", fixtures::k_selftest_chained, false, true));
    r.cases.push_back(runCase("Unresolved import trap", fixtures::k_trap_classic, true, false));
    r.cases.push_back(runObjcCase("Objective-C runtime, manual retain/release", fixtures::k_objc_mrc, "objc mrc ok"));
    r.cases.push_back(runObjcCase("Objective-C runtime, ARC", fixtures::k_objc_arc, "objc arc ok"));
    r.cases.push_back(runObjcCase("Foundation: strings, collections, blocks, NSLog", fixtures::k_foundation, "foundation ok"));
    r.cases.push_back(runObjcCase("arm64e: PAuth instructions rewritten", fixtures::k_arm64e_pac, "arm64e ok", 0, true));
    r.allPassed = true;
    for (const auto& c : r.cases) r.allPassed = r.allPassed && c.passed;
    return r;
}

std::string SelfTestResult::toText() const {
    std::string o = allPassed ? "ALL PASSED" : "FAILED";
    o += executionAvailable ? " (loaded and executed)\n" : " (loaded only: this host cannot execute ARM64 code)\n";
    if (!hostInfo.empty()) o += hostInfo + "\n";
    for (const auto& c : cases) {
        o += "\n[" + std::string(c.passed ? "PASS" : "FAIL") + "] " + c.name + "\n";
        for (const auto& l : c.lines) o += "  " + l + "\n";
    }
    return o;
}

std::string SelfTestResult::toJson() const {
    std::string o = "{\"allPassed\":" + std::string(allPassed ? "true" : "false") + ",\"executionAvailable\":" +
                    (executionAvailable ? "true" : "false") + ",\"text\":\"" + jsonEscape(toText()) + "\"}";
    return o;
}

}  // namespace ilayer::loader
