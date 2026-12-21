// Host test for the Stage 3 loader. On x86 hosts the images are only mapped and
// their fixups verified; on ARM64 Linux hosts (CI arm runner, device) the
// programs are executed as well.
#include <cstdio>
#include <cstring>

#include "analysis/bytes.h"
#include "analysis/macho_peek.h"
#include "loader/libsystem_shim.h"
#include "loader/loader.h"
#include "loader/runner.h"
#include "loader/selftest.h"
#include "loader/selftest_images.h"
#include "objc/objc_runtime.h"

namespace {
int g_checks = 0, g_failures = 0;
}
#define CHECK(cond)                                                                    \
    do {                                                                               \
        ++g_checks;                                                                    \
        if (!(cond)) {                                                                 \
            ++g_failures;                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
        }                                                                              \
    } while (0)

using namespace ilayer;
using namespace ilayer::loader;

namespace {

struct NoResolver : SymbolResolver {
    void* resolve(const std::string&, const std::string&) override { return nullptr; }
};

void testSelfTest() {
    const SelfTestResult r = runLoaderSelfTest();
    if (!r.allPassed) std::fputs(r.toText().c_str(), stderr);
    CHECK(r.allPassed);
    CHECK(r.cases.size() == 5);
    CHECK(r.toJson().find("\"allPassed\":true") != std::string::npos);
}

void testErrors() {
    using analysis::MemorySource;
    const std::vector<uint8_t> img(fixtures::k_selftest_classic, fixtures::k_selftest_classic + sizeof(fixtures::k_selftest_classic));
    MemorySource src(img);
    const analysis::MachOInfo info = analysis::peekMachO(src);
    CHECK(info.valid && info.preferred());
    LibSystemShim shim;
    std::string err;

    // arm64e must be refused up front.
    analysis::MachOSlice e = *info.preferred();
    e.cpuSubType = 2;
    CHECK(!loadImage(src, e, shim, &err) && err.find("arm64e") != std::string::npos);

    // 32-bit images are refused.
    analysis::MachOSlice w = *info.preferred();
    w.is64 = false;
    CHECK(!loadImage(src, w, shim, &err));

    // With no resolver everything becomes a trap, but loading still succeeds.
    NoResolver none;
    auto bare = loadImage(src, *info.preferred(), none, &err);
    CHECK(bare && !bare->unresolved().empty());
    if (bare) {
        bool sawPuts = false;
        for (const auto& u : bare->unresolved()) sawPuts = sawPuts || u.symbol == "_puts";
        CHECK(sawPuts);
        CHECK(bare->describeAddress(bare->unresolved()[0].trapAddress).find("unresolved import") == 0);
    }

    // Truncated and damaged files: never crash, either load or explain.
    for (size_t cut : {size_t(16), size_t(100), size_t(2000), size_t(20000), size_t(40000)}) {
        std::vector<uint8_t> t(img.begin(), img.begin() + static_cast<std::ptrdiff_t>(std::min(cut, img.size())));
        MemorySource ts(t);
        const analysis::MachOInfo ti = analysis::peekMachO(ts);
        if (ti.valid && ti.preferred()) (void)loadImage(ts, *ti.preferred(), shim, &err);
    }
    uint64_t seed = 12345;
    auto next = [&] { seed = seed * 6364136223846793005ull + 1442695040888963407ull; return static_cast<uint32_t>(seed >> 33); };
    for (int round = 0; round < 400; ++round) {
        for (const auto* base : {fixtures::k_selftest_classic, fixtures::k_selftest_chained}) {
            const size_t n = base == fixtures::k_selftest_classic ? sizeof(fixtures::k_selftest_classic) : sizeof(fixtures::k_selftest_chained);
            std::vector<uint8_t> m(base, base + n);
            const int flips = 1 + static_cast<int>(next() % 8);
            for (int i = 0; i < flips; ++i) m[(next() % 2) ? next() % 0x600 : next() % m.size()] = static_cast<uint8_t>(next());
            MemorySource ms(m);
            const analysis::MachOInfo mi = analysis::peekMachO(ms);
            if (mi.valid && mi.preferred()) (void)loadImage(ms, *mi.preferred(), shim, &err);  // never executed
        }
    }
    CHECK(true);
}

}  // namespace

void testObjcRegistration() {
    using analysis::MemorySource;
    MemorySource src(std::vector<uint8_t>(fixtures::k_objc_mrc, fixtures::k_objc_mrc + sizeof(fixtures::k_objc_mrc)));
    const analysis::MachOInfo info = analysis::peekMachO(src);
    CHECK(info.valid && info.preferred());
    LibSystemShim libsys;
    objc::ObjcShim shim;
    objc::CompositeResolver res({&libsys, &shim});
    objc::ImageSummary sum;
    std::string err;
    auto img = loadImage(src, *info.preferred(), res, &err, [&](LoadedImage& li, std::string& e) { return objc::registerImage(li, &sum, &e); });
    CHECK(img != nullptr);
    if (!img) { std::fprintf(stderr, "load: %s\n", err.c_str()); return; }
    CHECK(sum.classes == 3 && sum.categories == 1);
    objc::Class dog = objc::lookUpClass("Dog"), animal = objc::lookUpClass("Animal"), nso = objc::lookUpClass("NSObject");
    CHECK(dog && animal && nso);
    if (dog && animal && nso) {
        CHECK(dog->superclass == animal && animal->superclass == nso);
        CHECK(dog->isa->superclass == animal->isa);
        CHECK(objc::classNameOf(dog) == "Dog");
    }
    CHECK(objc::registerSelector("scaled:") == objc::registerSelector(std::string("scaled:").c_str()));
    CHECK(img->contains(dog, sizeof(void*)));
    const size_t before = objc::lookUpClass("Dog") != nullptr;
    img.reset();  // unloading must drop the classes
    CHECK(before == 1 && objc::lookUpClass("Dog") == nullptr);
}

int main() {
    testObjcRegistration();
    testSelfTest();
    testErrors();
    std::printf("%d checks, %d failures%s\n", g_checks, g_failures, canExecuteGuestCode() ? " (executed guest code)" : " (load-only host)");
    return g_failures == 0 ? 0 : 1;
}
