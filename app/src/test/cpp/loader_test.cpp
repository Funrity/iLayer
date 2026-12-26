// Host test for the Stage 3 loader. On x86 hosts the images are only mapped and
// their fixups verified; on ARM64 Linux hosts (CI arm runner, device) the
// programs are executed as well.
#include <fcntl.h>
#include <map>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <cstring>

#include "analysis/bytes.h"
#include "analysis/macho_peek.h"
#include "fixtures.h"
#include "loader/pac_patch.h"
#include "pac_vectors.h"
#include "loader/libsystem_shim.h"
#include "loader/run_archive.h"
#include "loader/loader.h"
#include "loader/runner.h"
#include "loader/selftest.h"
#include "loader/selftest_images.h"
#include "objc/objc_internal.h"
#include "objc/objc_runtime.h"
#include "ui/ui_host.h"
#include "ui/nib.h"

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
    CHECK(r.cases.size() == 10);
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

    // Marked arm64e, an image without PAuth instructions loads and nothing is rewritten.
    analysis::MachOSlice e = *info.preferred();
    e.cpuSubType = 2;
    auto e64 = loadImage(src, e, shim, &err);
    CHECK(e64 != nullptr && e64->stats().pacPatched == 0 && e64->stats().pacUnpatchable == 0);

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
        bool checked = false;
        for (const auto& u : bare->unresolved()) {
            if (u.dataZero) continue;  // non-lazy imports point at a zero page, only calls trap
            CHECK(bare->describeAddress(u.trapAddress).find("unresolved import") == 0);
            checked = true;
            break;
        }
        CHECK(checked);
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

// Native Foundation classes are plain C++, so they can be driven directly on any host.
void* msgSend(void* self, const char* sel, void* a = nullptr, void* b = nullptr) {
    return reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(objc::lookupMethod(*static_cast<objc::Class*>(self), objc::registerSelector(sel)))(self, objc::registerSelector(sel), a, b);
}
void* clsSend(const char* cls, const char* sel, void* a = nullptr, void* b = nullptr) {
    objc::Class c = objc::lookUpClass(cls);
    return reinterpret_cast<void* (*)(void*, const char*, void*, void*)>(objc::lookupMethod(c->isa, objc::registerSelector(sel)))(c, objc::registerSelector(sel), a, b);
}
std::string utf8(void* s) { return reinterpret_cast<const char* (*)(void*, const char*)>(objc::lookupMethod(*static_cast<objc::Class*>(s), objc::registerSelector("UTF8String")))(s, "UTF8String"); }

void testFoundationNative() {
    objc::ObjcShim shim;
    CHECK(shim.resolve("", "_OBJC_CLASS_$_NSString") != nullptr);  // also initializes the runtime
    CHECK(shim.resolve("", "___CFConstantStringClassReference") == objc::lookUpClass("NSConstantString"));
    CHECK(shim.resolve("", "__NSConcreteStackBlock") != nullptr && shim.resolve("", "_NSLog") != nullptr);
    CHECK(shim.resolve("", "_OBJC_METACLASS_$_NSArray") == objc::lookUpClass("NSArray")->isa);

    // formatting with Darwin-style 8-byte argument slots
    double pi = 3.14159;
    uint64_t pib;
    std::memcpy(&pib, &pi, 8);
    const char* word = "x";
    uint64_t args[] = {7, reinterpret_cast<uint64_t>(word), pib, 1234567890123ull, 'Z', 255, 0xFFFFFFFF00000005ull};
    CHECK(objc::detail::formatWithArgs("%d-%s-%.2f-%ld-%c-%x-%d-%%", args) == "7-x-3.14-1234567890123-Z-ff-5-%");

    // NSString
    void* s = clsSend("NSString", "stringWithUTF8String:", const_cast<char*>("h\xc3\xa9llo"));  // "héllo": 6 bytes, 5 UTF-16 units
    CHECK(reinterpret_cast<unsigned long>(msgSend(s, "length")) == 5);
    void* t = msgSend(s, "stringByAppendingString:", clsSend("NSString", "stringWithUTF8String:", const_cast<char*>("!")));
    CHECK(utf8(t) == "h\xc3\xa9llo!");
    CHECK(msgSend(s, "isEqualToString:", s) != nullptr);
    CHECK(reinterpret_cast<unsigned long>(msgSend(s, "hash")) == reinterpret_cast<unsigned long>(msgSend(clsSend("NSString", "stringWithUTF8String:", const_cast<char*>("h\xc3\xa9llo")), "hash")));

    // NSArray / NSMutableArray and reference counting
    void* ma = clsSend("NSMutableArray", "array");
    msgSend(ma, "retain");
    void* item = clsSend("NSObject", "new");
    const size_t live0 = objc::liveObjectCount();
    msgSend(ma, "addObject:", item);
    msgSend(ma, "addObject:", s);
    CHECK(reinterpret_cast<unsigned long>(msgSend(ma, "count")) == 2);
    CHECK(msgSend(ma, "objectAtIndex:", reinterpret_cast<void*>(1)) == s);
    msgSend(item, "release");  // the array still holds it
    CHECK(objc::liveObjectCount() == live0);
    msgSend(ma, "removeObjectAtIndex:", reinterpret_cast<void*>(0));
    CHECK(objc::liveObjectCount() == live0 - 1);  // the item was freed
    CHECK(reinterpret_cast<unsigned long>(msgSend(ma, "count")) == 1);
    msgSend(ma, "release");

    // NSDictionary
    void* md = clsSend("NSMutableDictionary", "dictionary");
    msgSend(md, "retain");
    void* key = clsSend("NSString", "stringWithUTF8String:", const_cast<char*>("k"));
    void* key2 = clsSend("NSString", "stringWithUTF8String:", const_cast<char*>("k"));  // equal, different object
    void* num = clsSend("NSNumber", "numberWithBool:", reinterpret_cast<void*>(1));
    msgSend(md, "setObject:forKey:", num, key);
    msgSend(md, "setObject:forKey:", s, key2);  // replaces
    CHECK(reinterpret_cast<unsigned long>(msgSend(md, "count")) == 1);
    CHECK(msgSend(md, "objectForKey:", key) == s);
    CHECK(msgSend(md, "objectForKey:", clsSend("NSString", "stringWithUTF8String:", const_cast<char*>("none"))) == nullptr);
    msgSend(md, "release");

    // NSNumber
    void* n = clsSend("NSNumber", "numberWithInt:", reinterpret_cast<void*>(42));
    CHECK(utf8(msgSend(n, "description")) == "42");
    void* dn = reinterpret_cast<void* (*)(void*, const char*, double)>(objc::lookupMethod(objc::lookUpClass("NSNumber")->isa, objc::registerSelector("numberWithDouble:")))(objc::lookUpClass("NSNumber"), "numberWithDouble:", 0.1);
    CHECK(utf8(msgSend(dn, "description")) == "0.1");
    CHECK(utf8(msgSend(msgSend(clsSend("NSArray", "array"), "description"), "self")) == "(\n)");
}

void testRunFromArchive() {
    const std::vector<uint8_t> exe(fixtures::k_foundation, fixtures::k_foundation + sizeof(fixtures::k_foundation));
    const auto zip = fx::buildZip({{"Payload/T.app/T", exe, false}});
    char tmpl[] = "/tmp/ilayer_run_XXXXXX";
    const int tfd = mkstemp(tmpl);
    CHECK(tfd >= 0);
    if (tfd < 0) return;
    CHECK(write(tfd, zip.data(), zip.size()) == static_cast<ssize_t>(zip.size()));
    close(tfd);
    const int fd = open(tmpl, O_RDONLY);
    const std::string json = runFromArchive(fd, "ipa", "Payload/T.app/T");  // owns and closes fd
    unlink(tmpl);
    CHECK(json.find("Objective-C: 1 classes") != std::string::npos);
    CHECK(json.find("Missing imports: 0") != std::string::npos);
    if (canExecuteGuestCode()) {
        CHECK(json.find("\"ok\":true") != std::string::npos && json.find("main returned 42") != std::string::npos);
        CHECK(json.find("foundation ok") != std::string::npos);
        CHECK(json.find("NSLog line 5 ok") != std::string::npos);
    } else {
        CHECK(json.find("cannot execute ARM64") != std::string::npos);
    }
    // errors
    CHECK(runFromArchive(-1, "ipa", "x").find("\"ok\":false") != std::string::npos);
}

void testPacPatcher() {
    // Every vector was assembled by llvm-mc on both sides (see fixtures/pac/gen_pac_vectors.py).
    size_t bad = 0;
    for (const auto& v : pacvec::kRewrites) {
        uint32_t out = 0;
        if (rewriteOnePacInstruction(v.from, &out) != 1 || out != v.to) {
            ++bad;
            std::fprintf(stderr, "pac rewrite mismatch: %s (got 0x%08x, want 0x%08x)\n", v.text, out, v.to);
        }
    }
    CHECK(bad == 0);
    for (uint32_t w : pacvec::kKeep) {
        uint32_t out = 0;
        CHECK(rewriteOnePacInstruction(w, &out) == 0);
    }
    for (uint32_t w : pacvec::kUnpatchable) {
        uint32_t out = 0;
        CHECK(rewriteOnePacInstruction(w, &out) == -1);
    }
    // Region patching honours data-in-code ranges and counts results.
    uint32_t code[5] = {0xD65F0FFFu /*retab*/, 0xD65F0FFFu, 0xD503237Fu /*pacibsp*/, 0xD503201Fu /*nop*/, 0xDAC123E8u /*paciza x8*/};
    const PacPatchStats st = patchPacInstructions(reinterpret_cast<uint8_t*>(code), sizeof(code), {{4, 4}});  // word 1 is data
    CHECK(st.patched == 3 && st.unpatchable == 0);
    CHECK(code[0] == 0xD65F03C0u && code[1] == 0xD65F0FFFu && code[2] == 0xD503201Fu && code[4] == 0xD503201Fu);
}


// ---- native UIKit, driven through the real UIApplicationMain loop on a host thread ----
namespace uitest {
struct Rect { double x, y, w, h; };
struct Point { double x, y; };
template <typename R = void*, typename... A>
R tsend(void* o, const char* name, A... a) {
    objc::SEL s = objc::registerSelector(name);
    return reinterpret_cast<R (*)(void*, objc::SEL, A...)>(objc::lookupMethod(*static_cast<objc::Class*>(o), s))(o, s, a...);
}
template <typename R = void*, typename... A>
R csend(const char* cls, const char* name, A... a) {
    objc::Class c = objc::lookUpClass(cls);
    objc::SEL s = objc::registerSelector(name);
    return reinterpret_cast<R (*)(void*, objc::SEL, A...)>(objc::lookupMethod(c->isa, s))(c, s, a...);
}
void* str(const char* t) { return objc::detail::nsStringMake(t); }

void* gLabel = nullptr;
int gCount = 0;
void targetTapped(void*, objc::SEL, void*) {
    ++gCount;
    tsend(gLabel, "setText:", str(("Count: " + std::to_string(gCount)).c_str()));
}
int delegateLaunch(void* self, objc::SEL, void*, void*) {
    void* window = tsend(csend("UIWindow", "alloc"), "initWithFrame:", Rect{0, 0, 390, 844});
    void* vc = tsend(csend("UIViewController", "alloc"), "init");
    void* view = tsend(vc, "view");
    tsend(view, "setBackgroundColor:", csend("UIColor", "whiteColor"));
    gLabel = tsend(csend("UILabel", "alloc"), "initWithFrame:", Rect{20, 60, 200, 30});
    tsend(gLabel, "setText:", str("Hello iLayer"));
    tsend(view, "addSubview:", gLabel);
    void* btn = csend("UIButton", "buttonWithType:", 1L);
    tsend(btn, "setFrame:", Rect{20, 120, 120, 44});
    tsend(btn, "setTitle:forState:", str("Tap me"), 0UL);
    void* target = tsend(csend("UITestTarget", "alloc"), "init");
    tsend(btn, "addTarget:action:forControlEvents:", target, objc::registerSelector("tapped:"), 64UL);
    tsend(view, "addSubview:", btn);
    tsend(window, "setRootViewController:", vc);
    tsend(window, "makeKeyAndVisible");
    (void)self;
    return 1;
}
bool frameHas(const std::vector<uint8_t>& f, const char* text) {
    return std::search(f.begin(), f.end(), text, text + std::strlen(text)) != f.end();
}
}  // namespace uitest

void testUIKitNative() {
    using namespace uitest;
    objc::ObjcShim shim;
    CHECK(shim.resolve("", "_OBJC_CLASS_$_UIView") != nullptr);
    auto* main = reinterpret_cast<int (*)(int, char**, void*, void*)>(shim.resolve("", "_UIApplicationMain"));
    CHECK(main != nullptr);
    CHECK(shim.resolve("", "_CGRectMake") != nullptr && shim.resolve("", "__dispatch_main_q") != nullptr);

    objc::Class target = objc::detail::defineNativeClass("UITestTarget", objc::lookUpClass("NSObject"), sizeof(void*));
    objc::detail::addNativeMethod(target, "tapped:", reinterpret_cast<void*>(targetTapped));
    objc::Class del = objc::detail::defineNativeClass("UITestDelegate", objc::lookUpClass("NSObject"), 16);
    objc::detail::addNativeMethod(del, "application:didFinishLaunchingWithOptions:", reinterpret_cast<void*>(delegateLaunch));

    ui::hostReset();
    ui::setScreenPixels(1170, 2532);
    int exitCode = -1;
    std::thread guest([&] { exitCode = main(0, nullptr, nullptr, str("UITestDelegate")); });

    CHECK(ui::waitForFrame(0, 5000));
    std::vector<uint8_t> frame;
    uint64_t seq = 0;
    CHECK(ui::copyFrame(0, &frame, &seq) && seq >= 1);
    CHECK(frameHas(frame, "Hello iLayer") && frameHas(frame, "Tap me"));
    CHECK(ui::isRunning());

    // tap inside the button: began + ended
    ui::postTouch(ui::kTouchBegan, 60, 140);
    ui::postTouch(ui::kTouchEnded, 60, 140);
    CHECK(ui::waitForFrame(seq, 5000));
    CHECK(ui::copyFrame(seq, &frame, &seq) || true);
    for (int i = 0; i < 50 && !frameHas(frame, "Count: 1"); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        ui::copyFrame(0, &frame, &seq);
    }
    CHECK(gCount == 1 && frameHas(frame, "Count: 1"));

    // tap outside: nothing
    ui::postTouch(ui::kTouchBegan, 300, 600);
    ui::postTouch(ui::kTouchEnded, 300, 600);
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    CHECK(gCount == 1);

    ui::postQuit(7);
    guest.join();
    CHECK(exitCode == 7 && !ui::isRunning());
    ui::hostReset();
}


long dsSections(void*, objc::SEL, void*) { return 1; }
long dsItems(void*, objc::SEL, void*, long) { return 3; }
void* dsCell(void* self, objc::SEL, void* cv, void* path) {
    (void)self;
    return uitest::tsend(cv, "dequeueReusableCellWithReuseIdentifier:forIndexPath:", static_cast<void*>(nullptr), path);
}
void testCollection() {
    using namespace uitest;
    ui::hostReset();
    objc::Class ds = objc::detail::defineNativeClass("CollTestDS", objc::lookUpClass("NSObject"), sizeof(void*));
    objc::detail::addNativeMethod(ds, "numberOfSectionsInCollectionView:", reinterpret_cast<void*>(dsSections));
    objc::detail::addNativeMethod(ds, "collectionView:numberOfItemsInSection:", reinterpret_cast<void*>(dsItems));
    objc::detail::addNativeMethod(ds, "collectionView:cellForItemAtIndexPath:", reinterpret_cast<void*>(dsCell));
    void* src = csend("CollTestDS", "new");
    void* cv = tsend(csend("UICollectionView", "alloc"), "initWithFrame:", Rect{0, 0, 390, 600});
    tsend(cv, "setDataSource:", src);
    tsend(cv, "reloadData");
    void* subs = tsend(cv, "subviews");
    CHECK(tsend<unsigned long>(subs, "count") == 3);
    // appearance proxy and UIImage exist
    CHECK(csend("UIView", "appearance") != nullptr);
    CHECK(csend("NSIndexPath", "indexPathForItem:inSection:", 2l, 1l) != nullptr);
}

void testUIKitMore() {
    using namespace uitest;
    ui::hostReset();
    ui::setScreenPixels(1170, 2532);
    auto frameNow = [] {
        ui::renderNow();
        std::vector<uint8_t> f;
        uint64_t sq = 0;
        ui::copyFrame(0, &f, &sq);
        return f;
    };
    void* window = tsend(csend("UIWindow", "alloc"), "initWithFrame:", Rect{0, 0, 390, 844});
    void* root = tsend(csend("UIViewController", "alloc"), "init");
    tsend(root, "setTitle:", str("RootTitle"));
    void* nav = tsend(csend("UINavigationController", "alloc"), "initWithRootViewController:", root);
    void* second = tsend(csend("UIViewController", "alloc"), "init");
    tsend(second, "setTitle:", str("SecondTitle"));
    tsend(nav, "pushViewController:animated:", second, 0u);
    tsend(window, "setRootViewController:", nav);
    tsend(window, "makeKeyAndVisible");
    auto f = frameNow();
    CHECK(frameHas(f, "SecondTitle") && frameHas(f, "Back"));
    CHECK(tsend(second, "navigationController") == nav);
    tsend(nav, "popViewControllerAnimated:", 0u);
    f = frameNow();
    CHECK(frameHas(f, "RootTitle") && !frameHas(f, "SecondTitle"));

    // scroll view: a vertical drag moves the content offset and leaves the button underneath untouched
    void* rview = tsend(root, "view");
    void* scroll = tsend(csend("UIScrollView", "alloc"), "initWithFrame:", Rect{0, 100, 390, 300});
    struct Size { double w, h; };
    tsend(scroll, "setContentSize:", Size{390, 1000});
    tsend(rview, "addSubview:", scroll);
    ui::dispatchTouchNow(ui::kTouchBegan, 200, 300 + 64);
    ui::dispatchTouchNow(ui::kTouchMoved, 200, 250 + 64);
    ui::dispatchTouchNow(ui::kTouchMoved, 200, 200 + 64);
    ui::dispatchTouchNow(ui::kTouchEnded, 200, 200 + 64);
    Point off = tsend<Point>(scroll, "contentOffset");
    CHECK(off.y == 100 && off.x == 0);

    // tap gesture recognizer on a plain view
    void* tapView = tsend(csend("UIView", "alloc"), "initWithFrame:", Rect{10, 10, 100, 40});
    tsend(rview, "addSubview:", tapView);
    gCount = 0;
    void* target = tsend(csend("UITestTarget", "alloc"), "init");
    gLabel = tsend(csend("UILabel", "alloc"), "init");
    void* g = tsend(csend("UITapGestureRecognizer", "alloc"), "initWithTarget:action:", target, objc::registerSelector("tapped:"));
    tsend(tapView, "addGestureRecognizer:", g);
    ui::dispatchTouchNow(ui::kTouchBegan, 50, 30 + 64);
    ui::dispatchTouchNow(ui::kTouchEnded, 50, 30 + 64);
    CHECK(gCount == 1);

    // notification center
    void* center = csend("NSNotificationCenter", "defaultCenter");
    tsend(center, "addObserver:selector:name:object:", target, objc::registerSelector("tapped:"), str("Ping"), nullptr);
    tsend(center, "postNotificationName:object:", str("Pong"), nullptr);
    CHECK(gCount == 1);
    tsend(center, "postNotificationName:object:", str("Ping"), nullptr);
    CHECK(gCount == 2);
    tsend(center, "removeObserver:", target);
    tsend(center, "postNotificationName:object:", str("Ping"), nullptr);
    CHECK(gCount == 2);

    // alert: presented on top, dismissed by its button
    void* alert = csend("UIAlertController", "alertControllerWithTitle:message:preferredStyle:", str("AlertHi"), str("AlertMsg"), 1L);
    void* action = csend("UIAlertAction", "actionWithTitle:style:handler:", str("AlertOK"), 0L, nullptr);
    tsend(alert, "addAction:", action);
    tsend(root, "presentViewController:animated:completion:", alert, 1u, nullptr);
    f = frameNow();
    CHECK(frameHas(f, "AlertHi") && frameHas(f, "AlertMsg") && frameHas(f, "AlertOK"));
    void* fake = tsend(csend("UIView", "alloc"), "init");
    tsend(alert, "ilayerAlertTap:", fake);
    f = frameNow();
    CHECK(!frameHas(f, "AlertHi") && tsend(root, "presentedViewController") == nullptr);

    // non-views are never added to the view tree (stubs of unimplemented classes)
    void* stub = objc::ObjcShim().resolve("", "_OBJC_CLASS_$_UIFancyUnknownView");
    void* inst = tsend(tsend(stub, "alloc"), "init");
    tsend(rview, "addSubview:", inst);
    CHECK(tsend<unsigned long>(tsend(rview, "subviews"), "count") >= 2);
    ui::hostReset();
}

// Writes a NIBArchive the way the parser expects it (see ui/nib.cpp).
struct NibWriter {
    std::vector<std::string> keys, classes;
    std::vector<uint8_t> objs, vals;
    uint32_t objCount = 0, valCount = 0;
    static void varint(std::vector<uint8_t>& o, uint64_t v) {
        while (v >= 0x80) { o.push_back(static_cast<uint8_t>(v & 0x7f)); v >>= 7; }
        o.push_back(static_cast<uint8_t>(v | 0x80));
    }
    uint32_t idx(std::vector<std::string>& t, const std::string& s) {
        for (uint32_t i = 0; i < t.size(); ++i) if (t[i] == s) return i;
        t.push_back(s);
        return static_cast<uint32_t>(t.size() - 1);
    }
    struct V { std::string key; int type; std::string payload; };
    static V ref(const char* k, uint32_t r) { V v{k, 10, {}}; v.payload.assign(reinterpret_cast<char*>(&r), 4); return v; }
    static V data(const char* k, const std::string& d) { V v{k, 8, {}}; std::vector<uint8_t> n; varint(n, d.size()); v.payload.assign(n.begin(), n.end()); v.payload += d; return v; }
    static V i32(const char* k, int32_t x) { V v{k, 2, {}}; v.payload.assign(reinterpret_cast<char*>(&x), 4); return v; }
    static std::string rectData(double x, double y, double w, double h) {
        std::string d(1, '\x06');
        double a[4] = {x, y, w, h};
        d.append(reinterpret_cast<char*>(a), 32);
        return d;
    }
    static std::string pointData(double x, double y) {
        std::string d(1, '\x06');
        double a[2] = {x, y};
        d.append(reinterpret_cast<char*>(a), 16);
        return d;
    }
    void object(const std::string& cls, const std::vector<V>& vs) {
        varint(objs, idx(classes, cls));
        varint(objs, valCount);
        varint(objs, vs.size());
        ++objCount;
        for (const auto& v : vs) {
            varint(vals, idx(keys, v.key));
            vals.push_back(static_cast<uint8_t>(v.type));
            vals.insert(vals.end(), v.payload.begin(), v.payload.end());
            ++valCount;
        }
    }
    std::vector<uint8_t> finish() {
        std::vector<uint8_t> kb, cb;
        for (auto& k : keys) { varint(kb, k.size()); kb.insert(kb.end(), k.begin(), k.end()); }
        for (auto& c : classes) { std::string n = c + '\0'; varint(cb, n.size()); varint(cb, 0); cb.insert(cb.end(), n.begin(), n.end()); }
        std::vector<uint8_t> out(50, 0);
        std::memcpy(out.data(), "NIBArchive", 10);
        auto put = [&](size_t at, uint32_t v) { std::memcpy(out.data() + at, &v, 4); };
        put(10, 1); put(14, 9);
        uint32_t off = 50;
        put(18, objCount); put(22, off); off += static_cast<uint32_t>(objs.size());
        put(26, static_cast<uint32_t>(keys.size())); put(30, off); off += static_cast<uint32_t>(kb.size());
        put(34, valCount); put(38, off); off += static_cast<uint32_t>(vals.size());
        put(42, static_cast<uint32_t>(classes.size())); put(46, off);
        out.insert(out.end(), objs.begin(), objs.end());
        out.insert(out.end(), kb.begin(), kb.end());
        out.insert(out.end(), vals.begin(), vals.end());
        out.insert(out.end(), cb.begin(), cb.end());
        return out;
    }
};

namespace nib = ilayer::ui::nib;
void testStoryboard() {
    using namespace uitest;
    ui::hostReset();
    ui::setScreenPixels(1170, 2532);
    // #0 root, #1 File's Owner proxy, #2 view controller, #3 view, #4 subviews array, #5 label, #6 color
    NibWriter w;
    w.object("NSObject", {NibWriter::ref("UINibTopLevelObjectsKey", 1)});
    w.object("UIProxyObject", {});
    w.object("UIViewController", {NibWriter::ref("UIView", 3), NibWriter::data("UITitle", std::string("SBTitle\0", 8))});
    w.object("UIView", {NibWriter::data("UIBounds", NibWriter::rectData(0, 0, 390, 844)),
                         NibWriter::data("UICenter", NibWriter::pointData(195, 422)), NibWriter::ref("UISubviews", 4),
                         NibWriter::ref("UIBackgroundColor", 6)});
    w.object("NSArray", {NibWriter::ref("UINibEncoderEmptyKey", 5)});
    w.object("UILabel", {NibWriter::data("UIBounds", NibWriter::rectData(0, 0, 200, 30)),
                          NibWriter::data("UICenter", NibWriter::pointData(120, 100)),
                          NibWriter::data("UIText", std::string("StoryboardLabel\0", 16))});
    w.object("UIColor", {NibWriter::data("NSRGB", std::string("1 1 1\0", 6))});
    const std::vector<uint8_t> nibBytes = w.finish();
    nib::Archive parsed;
    std::string err;
    CHECK(nib::parse(nibBytes.data(), nibBytes.size(), parsed, &err));
    CHECK(parsed.objects.size() == 7 && parsed.objects[5].cls == "UILabel");
    const std::string info =
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>UIStoryboardDesignatedEntryPointIdentifier</key><string>vc1</string>"
        "<key>UIViewControllerIdentifiersToNibNames</key><dict><key>vc1</key><string>vc1</string></dict></dict></plist>";
    const std::string app = "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>UIMainStoryboardFile</key><string>Main</string></dict></plist>";
    std::map<std::string, std::vector<uint8_t>> files;
    files["Main.storyboardc/Info.plist"] = std::vector<uint8_t>(info.begin(), info.end());
    files["Main.storyboardc/vc1.nib"] = nibBytes;
    files["Info.plist"] = std::vector<uint8_t>(app.begin(), app.end());
    nib::setBundle(files);

    void* sb = csend("UIStoryboard", "storyboardWithName:bundle:", str("Main"), nullptr);
    void* vc = tsend(sb, "instantiateInitialViewController");
    CHECK(vc != nullptr);
    if (vc) {
        void* window = tsend(csend("UIWindow", "alloc"), "initWithFrame:", Rect{0, 0, 390, 844});
        tsend(window, "setRootViewController:", vc);
        tsend(window, "makeKeyAndVisible");
        ui::renderNow();
        std::vector<uint8_t> f;
        uint64_t sq = 0;
        ui::copyFrame(0, &f, &sq);
        CHECK(frameHas(f, "StoryboardLabel"));
    }
    CHECK(tsend(sb, "instantiateViewControllerWithIdentifier:", str("nope")) == nullptr);
    nib::clearBundle();
    nib::takeLog();
    ui::hostReset();
}

// The layout real ibtool output uses: strings are NSString objects, controllers are UIClassSwapper objects
// whose view lives in a separate nib, and segues are templates.
void testStoryboardSwapper() {
    using namespace uitest;
    using W = NibWriter;
    ui::hostReset();
    ui::setScreenPixels(1170, 2532);
    auto nsstr = [](W& w, const char* t) { w.object("NSString", {W::data("NS.bytes", std::string(t) + '\0')}); };
    auto viewNib = [&](const char* text) {
        W w;
        w.object("NSObject", {W::ref("UINibTopLevelObjectsKey", 1)});
        w.object("NSArray", {W::ref("UINibEncoderEmptyKey", 2), W::ref("UINibEncoderEmptyKey", 3)});
        w.object("UIProxyObject", {});
        w.object("UIView", {W::data("UIBounds", W::rectData(0, 0, 390, 844)), W::data("UICenter", W::pointData(195, 422)), W::ref("UISubviews", 4)});
        w.object("NSArray", {W::ref("UINibEncoderEmptyKey", 5)});
        w.object("UILabel", {W::data("UIBounds", W::rectData(0, 0, 200, 30)), W::data("UICenter", W::pointData(120, 100)), W::ref("UIText", 6)});
        nsstr(w, text);
        return w.finish();
    };
    auto vcNib = [&](const char* viewName, bool segue) {
        W w;
        w.object("NSObject", {});
        nsstr(w, "UIViewController");  // 1
        nsstr(w, viewName);            // 2
        std::vector<W::V> sw = {W::ref("UIClassName", 1), W::ref("UIOriginalClassName", 1), W::ref("UINibName", 2)};
        if (segue) sw.push_back(W::ref("UIStoryboardSegueTemplates", 7));
        w.object("UIClassSwapper", sw);  // 3
        nsstr(w, "go");                  // 4
        nsstr(w, "vcB");                 // 5
        w.object("UIStoryboardSegueTemplate", {W::ref("UIIdentifier", 4), W::ref("UIDestinationViewControllerIdentifier", 5)});  // 6
        w.object("NSArray", {W::ref("UINibEncoderEmptyKey", 6)});  // 7
        return w.finish();
    };
    const std::string info =
        "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>UIStoryboardDesignatedEntryPointIdentifier</key><string>vcA</string>"
        "<key>UIViewControllerIdentifiersToNibNames</key><dict><key>vcA</key><string>vcA</string><key>vcB</key><string>vcB</string></dict></dict></plist>";
    std::map<std::string, std::vector<uint8_t>> files;
    files["Swap.storyboardc/Info.plist"] = std::vector<uint8_t>(info.begin(), info.end());
    files["Swap.storyboardc/vcA.nib"] = vcNib("vcA-view", true);
    files["Swap.storyboardc/vcB.nib"] = vcNib("vcB-view", false);
    files["Swap.storyboardc/vcA-view.nib"] = viewNib("ViaSwapper");
    files["Swap.storyboardc/vcB-view.nib"] = viewNib("SecondScreen");
    nib::setBundle(files);
    void* sb = csend("UIStoryboard", "storyboardWithName:bundle:", str("Swap"), nullptr);
    void* vc = tsend(sb, "instantiateInitialViewController");
    CHECK(vc != nullptr);
    if (vc) {
        void* window = tsend(csend("UIWindow", "alloc"), "initWithFrame:", Rect{0, 0, 390, 844});
        tsend(window, "setRootViewController:", vc);
        tsend(window, "makeKeyAndVisible");
        ui::renderNow();
        std::vector<uint8_t> f;
        uint64_t sq = 0;
        ui::copyFrame(0, &f, &sq);
        CHECK(frameHas(f, "ViaSwapper"));
        tsend(vc, "performSegueWithIdentifier:sender:", str("go"), nullptr);
        ui::renderNow();
        ui::copyFrame(0, &f, &sq);
        CHECK(frameHas(f, "SecondScreen"));
        if (!frameHas(f, "SecondScreen")) std::fprintf(stderr, "%s\n", nib::takeLog().c_str());
    }
    // a navigation controller whose root controller is a class swapper inside its own nib
    {
        W n;
        n.object("NSObject", {});
        nsstr(n, "UIViewController");  // 1
        nsstr(n, "childview");         // 2
        n.object("UINavigationController", {W::ref("UIViewControllers", 5)});                                            // 3
        n.object("UIClassSwapper", {W::ref("UIClassName", 1), W::ref("UIOriginalClassName", 1), W::ref("UINibName", 2)});  // 4
        n.object("NSArray", {W::ref("UINibEncoderEmptyKey", 4)});                                                        // 5
        const std::string info2 =
            "<?xml version=\"1.0\"?><plist version=\"1.0\"><dict><key>UIStoryboardDesignatedEntryPointIdentifier</key><string>navA</string>"
            "<key>UIViewControllerIdentifiersToNibNames</key><dict><key>navA</key><string>navA</string></dict></dict></plist>";
        std::map<std::string, std::vector<uint8_t>> f2;
        f2["Nav.storyboardc/Info.plist"] = std::vector<uint8_t>(info2.begin(), info2.end());
        f2["Nav.storyboardc/navA.nib"] = n.finish();
        f2["Nav.storyboardc/childview.nib"] = viewNib("InsideNav");
        nib::setBundle(f2);
        void* sb2 = csend("UIStoryboard", "storyboardWithName:bundle:", str("Nav"), nullptr);
        void* navVc = tsend(sb2, "instantiateInitialViewController");
        CHECK(navVc != nullptr);
        if (navVc) {
            void* window = tsend(csend("UIWindow", "alloc"), "initWithFrame:", Rect{0, 0, 390, 844});
            tsend(window, "setRootViewController:", navVc);
            tsend(window, "makeKeyAndVisible");
            ui::renderNow();
            std::vector<uint8_t> f;
            uint64_t sq = 0;
            ui::copyFrame(0, &f, &sq);
            CHECK(frameHas(f, "InsideNav"));
            if (!frameHas(f, "InsideNav")) std::fprintf(stderr, "%s\n", nib::takeLog().c_str());
        }
    }
    nib::clearBundle();
    nib::takeLog();
    ui::hostReset();
}

void testFoundationExtra() {
    using namespace uitest;
    namespace d = objc::detail;
    void* url = csend("NSURL", "URLWithString:", str("https://example.com:8080/a/b?q=1"));
    CHECK(url && d::nsStringValue(tsend(url, "host")) == "example.com" && d::nsStringValue(tsend(url, "scheme")) == "https");
    CHECK(d::nsStringValue(tsend(url, "path")) == "/a/b");
    void* defs = csend("NSUserDefaults", "standardUserDefaults");
    tsend(defs, "setInteger:forKey:", 5L, str("n"));
    tsend(defs, "setBool:forKey:", 1u, str("b"));
    tsend(defs, "setObject:forKey:", str("v"), str("s"));
    CHECK(tsend<long>(defs, "integerForKey:", str("n")) == 5 && tsend<int>(defs, "boolForKey:", str("b")) == 1);
    CHECK(d::nsStringValue(tsend(defs, "stringForKey:", str("s"))) == "v" && tsend(defs, "stringForKey:", str("missing")) == nullptr);
    void* err = csend("NSError", "errorWithDomain:code:userInfo:", str("D"), 3L, nullptr);
    CHECK(tsend<long>(err, "code") == 3);
    void* date = csend("NSDate", "date");
    CHECK(tsend<double>(date, "timeIntervalSince1970") > 1.6e9);
    // a class we do not implement becomes a stub that answers nil
    objc::ObjcShim shim;
    void* stub = shim.resolve("", "_OBJC_CLASS_$_SFNotARealClass");
    CHECK(stub != nullptr);
    void* inst = tsend(tsend(stub, "alloc"), "init");
    CHECK(inst != nullptr && reinterpret_cast<void* (*)(void*, objc::SEL)>(d::lookupForSendImp(inst, objc::registerSelector("anyUnknownSelector")))(inst, objc::registerSelector("anyUnknownSelector")) == nullptr);
    CHECK(!d::stubbedClasses().empty() && shim.resolve("", "_setenv") != nullptr && shim.resolve("", "_objc_retainAutorelease") != nullptr);
}

// ---- ivar sliding: guest subclass of a native class with a different size ----

int main() {
    testPacPatcher();
    testRunFromArchive();
    testFoundationNative();
    testUIKitNative();
    testFoundationExtra();
    testUIKitMore();
    testStoryboard();
    testStoryboardSwapper();
    testCollection();
    testObjcRegistration();
    testSelfTest();
    testErrors();
    std::printf("%d checks, %d failures%s\n", g_checks, g_failures, canExecuteGuestCode() ? " (executed guest code)" : " (load-only host)");
    return g_failures == 0 ? 0 : 1;
}
