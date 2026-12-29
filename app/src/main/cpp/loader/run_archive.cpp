#include "run_archive.h"
#include "vfs.h"

#include "../ui/ui_host.h"
#include "../ui/nib.h"

#include <unistd.h>

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>

#include "../analysis/analyzer.h"
#include "../analysis/bytes.h"
#include "../analysis/macho_peek.h"
#include "../analysis/report.h"
#include "../objc/objc_internal.h"
#include "../objc/objc_runtime.h"
#include "libsystem_shim.h"
#include "images.h"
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

using namespace analysis;

// Resolves imports of bundled libraries (and of the program): system symbols come from the built-in
// shims, @rpath-style ones prefer the bundled libraries that are already loaded.
class BundleResolver : public SymbolResolver {
public:
    explicit BundleResolver(SymbolResolver& base) : base_(base) {}
    void* resolve(const std::string& library, const std::string& symbol) override {
        if (!library.empty() && library[0] == '@') {
            if (void* p = findInDylibs(symbol)) return p;
            return base_.resolve(library, symbol);
        }
        if (void* p = base_.resolve(library, symbol)) return p;
        return findInDylibs(symbol);
    }

private:
    SymbolResolver& base_;
};

struct BundledLib {
    std::string name;
    std::unique_ptr<LoadedImage> img;
    size_t classes = 0;
};

std::string baseName(const std::string& p) {
    const size_t s = p.rfind('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

// Loads the libraries `deps` (install names) from the app bundle, dependencies first.
struct DepLoader {
    std::function<bool(const std::string&, std::vector<uint8_t>&)> read;  // bundle-relative path -> bytes
    std::set<std::string> present;                                         // bundle-relative paths that exist
    SymbolResolver* resolver = nullptr;
    std::vector<BundledLib> libs;
    std::set<std::string> seen;
    std::string log;

    std::string locate(const std::string& install) const {
        std::string rest;
        for (const char* pre : {"@rpath/", "@executable_path/", "@loader_path/"}) {
            if (install.rfind(pre, 0) == 0) { rest = install.substr(std::string(pre).size()); break; }
        }
        if (rest.empty()) return "";
        for (const std::string& c : {"Frameworks/" + rest, rest, "Frameworks/" + baseName(rest)})
            if (present.count(c)) return c;
        return "";
    }

    void load(const std::vector<std::string>& deps, int depth = 0) {
        for (const auto& d : deps) {
            const std::string rel = locate(d);
            if (rel.empty() || !seen.insert(rel).second) continue;
            std::vector<uint8_t> bytes;
            if (depth > 16 || !read(rel, bytes)) { log += "  cannot read " + rel + "\n"; continue; }
            MemorySource src(std::move(bytes));
            const MachOInfo info = peekMachO(src);
            const MachOSlice* slice = info.valid ? info.preferred() : nullptr;
            if (!slice) { log += "  " + rel + ": no arm64 slice\n"; continue; }
            load(slice->dylibs, depth + 1);  // its own dependencies first
            std::string error;
            objc::ImageSummary sum;
            auto img = loadImage(src, *slice, *resolver, &error, [&](LoadedImage& li, std::string& e) { return objc::registerImage(li, &sum, &e); });
            if (!img) { log += "  " + rel + ": " + error + "\n"; continue; }
            registerLoadedImage(img.get(), baseName(rel));
            BundledLib bl;
            bl.name = baseName(rel);
            bl.classes = sum.classes;
            bl.img = std::move(img);
            libs.push_back(std::move(bl));
        }
    }
};

}  // namespace

std::string runFromArchive(int fd, const std::string& kind, const std::string& path) {
    using namespace analysis;
    std::string text = "Program: " + path + "\n";
    std::string error;
    std::vector<uint8_t> bytes;
    std::optional<ZipArchive> zipKeep;
    DepLoader deps;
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
            // Libraries that travel inside the app (Swift runtime, third-party frameworks).
            for (const auto& ze : zip->entries()) {
                if (ze.name.compare(0, appDir.size(), appDir) != 0) continue;
                const std::string rel = ze.name.substr(appDir.size());
                if (rel.rfind("Frameworks/", 0) == 0 && ze.name.back() != '/' && rel.find(".framework/_CodeSignature") == std::string::npos &&
                    rel.find("/Info.plist") == std::string::npos)
                    deps.present.insert(rel);
            }
            const std::string prefix = appDir;
            deps.read = [&zipKeep, prefix](const std::string& rel, std::vector<uint8_t>& out) {
                const ZipEntry* e = zipKeep->find(prefix + rel);
                std::string err;
                return e && zipKeep->readAll(*e, out, kMaxExecutable, &err);
            };
            zipKeep = std::move(zip);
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
    objc::CompositeResolver sysResolver({&libsys, &objcShim});
    BundleResolver resolver(sysResolver);
    objc::ImageSummary sum;
    clearLoadedImages();
    deps.resolver = &resolver;
    if (deps.read && !slice->dylibs.empty()) deps.load(slice->dylibs);
    std::vector<BundledLib>& libs = deps.libs;  // destroyed after `img` (declared before it)
    auto img = loadImage(src, *slice, resolver, &error, [&](LoadedImage& li, std::string& e) { return objc::registerImage(li, &sum, &e); });
    if (!img) {
        clearLoadedImages();
        return result(false, false, text + "The loader refused the program: " + error);
    }
    registerLoadedImage(img.get(), baseName(path), true);
    const auto releaseAll = [&]() {
        clearLoadedImages();
        for (auto& l : libs) (void)l.img.release();
    };
    if (!libs.empty() || !deps.log.empty()) {
        text += "Bundled libraries loaded: " + std::to_string(libs.size()) + "\n";
        for (const auto& l : libs) {
            const auto& un = l.img->unresolved();
            text += "  " + l.name + ": " + std::to_string(l.img->stats().binds + l.img->stats().lazyBinds) + " binds, " + std::to_string(un.size()) +
                    " missing imports" + (l.classes ? ", " + std::to_string(l.classes) + " ObjC classes" : "") + "\n";
        }
        text += deps.log;
        // the most useful part for the next step: what the libraries want and we do not have
        std::set<std::string> shown;
        size_t lines = 0;
        for (const auto& l : libs) {
            for (const auto& u : l.img->unresolved()) {
                if (lines >= 150) break;
                if (!shown.insert(u.symbol).second) continue;
                ++lines;
                if (lines == 1) text += "Missing imports of the bundled libraries (first 150 distinct):\n";
                text += "  " + u.symbol + "  (" + baseName(u.library) + ", wanted by " + l.name + ")" + (u.dataZero ? "  [zero page]" : "") + "\n";
            }
        }
    }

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

    if (!img->hasMain()) { clearLoadedImages(); return result(false, false, text + "\nThe program has no main(): nothing to run."); }
    if (!canExecuteGuestCode()) { clearLoadedImages(); return result(false, false, text + "\nThis device cannot execute ARM64 code natively here."); }

    {   // initializers: libraries first (their +load methods, then __mod_init_func), then the program's own
        struct Init { LoadedImage* img; std::vector<std::pair<uintptr_t, size_t>> funcs; bool hooks; };
        std::vector<Init> order;
        auto collect = [&](LoadedImage* li, bool hooks) {
            Init in{li, {}, hooks};
            for (const auto& sec : li->sections())
                if (sec.name == "__mod_init_func") in.funcs.emplace_back(sec.addr, static_cast<size_t>(sec.size / 8));
            order.push_back(std::move(in));
        };
        for (auto& l : libs) collect(l.img.get(), true);
        collect(img.get(), false);  // the program's +load hooks run as its own startup hooks
        img->addStartupHookFirst([order]() {
            using InitFn = void (*)(int, char**, char**, char**);
            char* argv[] = {nullptr};
            char* envp[] = {nullptr};
            char* apple[] = {nullptr};
            for (const auto& in : order) {
                if (in.hooks) in.img->runStartupHooks();
                for (const auto& f : in.funcs) {
                    const auto* fns = reinterpret_cast<const uintptr_t*>(f.first);
                    for (size_t i = 0; i < f.second; ++i)
                        if (fns[i] && fns[i] != ~uintptr_t(0)) reinterpret_cast<InitFn>(fns[i])(0, argv, envp, apple);
                }
            }
        });
    }

    text += "\n--- running main() (30 s limit; a UIKit app keeps running until stopped) ---\n";
    ui::hostReset();
    vfs::reset();
    objc::detail::setLenientMessages(true);
    setLenientMissingCalls(true);  // an app run for exploration: missing functions return 0 and are listed
    const RunResult r = runMain(*img, {path.substr(path.rfind('/') == std::string::npos ? 0 : path.rfind('/') + 1)});
    setLenientMissingCalls(false);
    objc::detail::setLenientMessages(false);
    if (r.hung || guestLiveThreads() > 0) {
        (void)img.release();  // a thread is still inside the image: leak it rather than unmap it
        releaseAll();
    } else {
        clearLoadedImages();
    }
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
