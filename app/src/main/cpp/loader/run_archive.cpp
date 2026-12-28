#include "run_archive.h"
#include "vfs.h"

#include "../ui/ui_host.h"
#include "../ui/nib.h"

#include <unistd.h>

#include <algorithm>
#include <map>

#include "../analysis/analyzer.h"
#include "../analysis/bytes.h"
#include "../analysis/macho_peek.h"
#include "../analysis/report.h"
#include "../objc/objc_internal.h"
#include "../objc/objc_runtime.h"
#include "libsystem_shim.h"
#include "selftest_images.h"
#include "loader.h"
#include "runner.h"

namespace ilayer::loader {

namespace {

std::string result(bool ok, bool started, const std::string& text) {
    return std::string("{\"ok\":") + (ok ? "true" : "false") + ",\"started\":" + (started ? "true" : "false") + ",\"text\":\"" +
           analysis::jsonEscape(text) + "\"}";
}

constexpr uint64_t kMaxExecutable = 256ull << 20;

}  // namespace

std::string runFromArchive(int fd, const std::string& kind, const std::string& path) {
    using namespace analysis;
    std::string text = "Program: " + path + "\n";
    std::string error;
    std::vector<uint8_t> bytes;
    if (kind == "demo") {
        // The built-in UIKit demo app (the self-test fixture); no archive involved.
        if (fd >= 0) close(fd);
        bytes.assign(fixtures::k_uikit_app, fixtures::k_uikit_app + sizeof(fixtures::k_uikit_app));
    } else {
        auto source = FdSource::adopt(fd, &error);
        if (!source) return result(false, false, text + "Cannot open the file: " + error);
        auto zip = ZipArchive::open(source, &error);
        if (!zip) return result(false, false, text + "Cannot open the archive: " + error);
        if (kind == "ipa") {
            const ZipEntry* e = zip->find(path);
            if (!e) return result(false, false, text + "The executable is not in the archive.");
            if (!zip->readAll(*e, bytes, kMaxExecutable, &error)) return result(false, false, text + "Cannot read the executable: " + error);
            // Keep Info.plist and the compiled storyboards / nibs: UIKit builds the first screen from them.
            const std::string appDir = path.substr(0, path.rfind('/') == std::string::npos ? 0 : path.rfind('/') + 1);
            std::map<std::string, std::vector<uint8_t>> files;
            uint64_t total = 0;
            for (const auto& ze : zip->entries()) {
                if (ze.name.compare(0, appDir.size(), appDir) != 0 || ze.uncompressedSize > (8u << 20)) continue;
                const std::string rel = ze.name.substr(appDir.size());
                const bool wanted = rel == "Info.plist" || rel.find(".storyboardc/") != std::string::npos ||
                                    (rel.size() > 4 && rel.compare(rel.size() - 4, 4, ".nib") == 0) ||
                                    rel == "Assets.car" ||
                                    (rel.size() > 4 && rel.compare(rel.size() - 4, 4, ".png") == 0 && rel.find('/') == std::string::npos &&
                                     ze.uncompressedSize <= (1u << 20));
                if (!wanted || total > (96u << 20)) continue;
                std::vector<uint8_t> data;
                std::string e2;
                if (zip->readAll(ze, data, 8u << 20, &e2)) {
                    total += data.size();
                    files[rel] = std::move(data);
                }
            }
            ui::nib::setBundle(std::move(files));
        } else if (kind == "ipsw") {
            if (!readIpswFile(*zip, path, bytes, kMaxExecutable, &error)) return result(false, false, text + error);
        } else {
            return result(false, false, text + "Unknown archive kind '" + kind + "'.");
        }
    }
    text += "Executable size: " + humanSize(bytes.size()) + "\n";

    MemorySource src(std::move(bytes));
    const MachOInfo info = peekMachO(src);
    if (!info.valid) return result(false, false, text + "Not a readable Mach-O file: " + info.error);
    const MachOSlice* slice = info.preferred();
    if (!slice) return result(false, false, text + "The file has no arm64 slice.");
    text += std::string("Slice: ") + cpuName(slice->cpuType, slice->cpuSubType) + "\n";

    const size_t stubsBefore = objc::detail::stubbedClasses().size();
    LibSystemShim libsys;
    objc::ObjcShim objcShim;
    objc::CompositeResolver resolver({&libsys, &objcShim});
    objc::ImageSummary sum;
    auto img = loadImage(src, *slice, resolver, &error, [&](LoadedImage& li, std::string& e) { return objc::registerImage(li, &sum, &e); });
    if (!img) return result(false, false, text + "The loader refused the program: " + error);

    const LoadStats& st = img->stats();
    text += "Loaded: " + std::to_string(st.segments) + " segments, " + std::to_string(st.rebases) + " rebases, " + std::to_string(st.binds + st.lazyBinds) +
            " binds (" + (st.chained ? "chained fixups" : "classic dyld info") + ")\n";
    text += "Objective-C: " + std::to_string(sum.classes) + " classes, " + std::to_string(sum.categories) + " categories, " +
            std::to_string(sum.selectorRefs) + " selector refs, " + std::to_string(sum.loadMethods) + " +load\n";
    for (const auto& w : sum.warnings) text += "  note: " + w + "\n";
    if (!img->dylibs().empty()) {
        text += "Linked libraries: " + std::to_string(img->dylibs().size()) + " (only libSystem, libobjc and Foundation symbols are provided)\n";
    }

    const auto& un = img->unresolved();
    text += "Missing imports: " + std::to_string(un.size()) + "\n";
    size_t shown = 0;
    for (const auto& u : un) {
        if (shown++ == 60) {
            text += "  ... and " + std::to_string(un.size() - 60) + " more\n";
            break;
        }
        const size_t slash = u.library.rfind('/');
        text += "  " + u.symbol + "  (" + (slash == std::string::npos ? u.library : u.library.substr(slash + 1)) + ")" +
                (u.dataZero ? "  [bound to a zero page]" : "") + "\n";
    }
    {
        const auto stubs = objc::detail::stubbedClasses();
        if (stubs.size() > stubsBefore) {
            text += "Stubbed classes (not implemented, every message returns nil): " + std::to_string(stubs.size() - stubsBefore) + "\n";
            for (size_t i = stubsBefore; i < stubs.size() && i < stubsBefore + 60; ++i) text += "  " + stubs[i] + "\n";
        }
    }

    if (!img->hasMain()) return result(false, false, text + "\nThe program has no main(): nothing to run.");
    if (!canExecuteGuestCode()) return result(false, false, text + "\nThis device cannot execute ARM64 code natively here.");

    text += "\n--- running main() (30 s limit; a UIKit app keeps running until stopped) ---\n";
    ui::hostReset();
    vfs::reset();
    objc::detail::setLenientMessages(true);
    setLenientMissingCalls(true);  // an app run for exploration: missing functions return 0 and are listed
    const RunResult r = runMain(*img, {path.substr(path.rfind('/') == std::string::npos ? 0 : path.rfind('/') + 1)});
    setLenientMissingCalls(false);
    objc::detail::setLenientMessages(false);
    if (r.hung || guestLiveThreads() > 0) (void)img.release();  // a thread is still inside the image: leak it rather than unmap it
    ui::hostReset();
    const std::string nibLog = ui::nib::takeLog();
    ui::nib::clearBundle();
    if (!nibLog.empty()) text += "Storyboard / nib loading:\n" + nibLog;
    if (!r.started) return result(false, false, text + "Could not start: " + r.error);
    if (!r.output.empty()) text += "Output:\n" + r.output + (r.output.back() == '\n' ? "" : "\n");
    {
        const auto msgs = objc::detail::lenientMessageLog();
        if (!msgs.empty()) {
            text += "Messages nobody answered (each returned nil): " + std::to_string(msgs.size()) + "\n";
            for (size_t i = 0; i < msgs.size() && i < 80; ++i) text += "  " + msgs[i] + "\n";
        }
    }
    if (!r.missingCalls.empty()) {
        text += "Called functions that are not implemented (each returned 0): " + std::to_string(r.missingCalls.size()) + "\n";
        for (size_t i = 0; i < r.missingCalls.size() && i < 60; ++i) text += "  " + r.missingCalls[i] + "\n";
    }
    if (r.crashed) {
        text += "Crashed: " + r.crash + "\n";
        return result(false, true, text);
    }
    text += "main returned " + std::to_string(r.exitCode) + "\n";
    return result(true, true, text);
}

}  // namespace ilayer::loader
