#include "objc_runtime.h"

#include "objc_internal.h"

#include <map>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "../loader/libsystem_shim.h"
#include "../loader/runner.h"

extern "C" {
void ilayer_objc_release_x0();
void ilayer_objc_release_x1();
void ilayer_objc_release_x2();
void ilayer_objc_release_x3();
void ilayer_objc_release_x4();
void ilayer_objc_release_x5();
void ilayer_objc_release_x6();
void ilayer_objc_release_x7();
void ilayer_objc_release_x8();
void ilayer_objc_release_x9();
void ilayer_objc_release_x10();
void ilayer_objc_release_x11();
void ilayer_objc_release_x12();
void ilayer_objc_release_x13();
void ilayer_objc_release_x14();
void ilayer_objc_release_x15();
void ilayer_objc_release_x16();
void ilayer_objc_release_x17();
void ilayer_objc_release_x18();
void ilayer_objc_release_x19();
void ilayer_objc_release_x20();
void ilayer_objc_release_x21();
void ilayer_objc_release_x22();
void ilayer_objc_release_x23();
void ilayer_objc_release_x24();
void ilayer_objc_release_x25();
void ilayer_objc_release_x26();
void ilayer_objc_release_x27();
void ilayer_objc_release_x28();
void ilayer_objc_retain_x0();
void ilayer_objc_retain_x1();
void ilayer_objc_retain_x2();
void ilayer_objc_retain_x3();
void ilayer_objc_retain_x4();
void ilayer_objc_retain_x5();
void ilayer_objc_retain_x6();
void ilayer_objc_retain_x7();
void ilayer_objc_retain_x8();
void ilayer_objc_retain_x9();
void ilayer_objc_retain_x10();
void ilayer_objc_retain_x11();
void ilayer_objc_retain_x12();
void ilayer_objc_retain_x13();
void ilayer_objc_retain_x14();
void ilayer_objc_retain_x15();
void ilayer_objc_retain_x16();
void ilayer_objc_retain_x17();
void ilayer_objc_retain_x18();
void ilayer_objc_retain_x19();
void ilayer_objc_retain_x20();
void ilayer_objc_retain_x21();
void ilayer_objc_retain_x22();
void ilayer_objc_retain_x23();
void ilayer_objc_retain_x24();
void ilayer_objc_retain_x25();
void ilayer_objc_retain_x26();
void ilayer_objc_retain_x27();
void ilayer_objc_retain_x28();
}

namespace ilayer::objc {

namespace {

constexpr uint32_t kRoMeta = 0x1;
constexpr uint32_t kRoHasCxxStructors = 0x4;
constexpr size_t kMaxList = 1u << 20;

struct ClassInfo {
    Class cls = nullptr;
    std::string name;
    bool meta = false;
    uint32_t instanceSize = sizeof(void*);
    uint32_t roFlags = 0;
    std::unordered_map<SEL, IMP> methods;  // own methods, categories included
    std::vector<void*> protocols;          // protocol_t* adopted directly
    bool initialized = false;
    bool loaded = false;
    bool stub = false;  // stands in for a class we do not implement: unknown messages return nil
    uint64_t imageId = 0;  // 0 = built in
};

struct State {
    std::recursive_mutex mu;
    std::unordered_map<Class, std::unique_ptr<ClassInfo>> classes;
    std::unordered_map<std::string, Class> byName;  // non-metaclasses
    std::unordered_set<std::string> sels;
    std::unordered_map<void*, long> live;           // object -> retain count (-1: deallocating)
};

State& st() {
    static State* s = new State();  // never destroyed: guest threads may outlive static destruction
    return *s;
}

ClassInfo* infoOf(Class c) {
    auto it = st().classes.find(c);
    return it == st().classes.end() ? nullptr : it->second.get();
}

// -------------------------------------------------------------- selectors --

SEL sel(const char* name) { return registerSelector(name); }

// ---------------------------------------------------------------- objects --

thread_local std::vector<void*> t_pool;  // autoreleased objects of this thread
thread_local std::vector<size_t> t_poolMarks;

void* instanceOf(Class cls) {
    ClassInfo* ci = infoOf(cls);
    const size_t size = ci ? std::max<size_t>(ci->instanceSize, sizeof(void*)) : sizeof(void*);
    void* obj = std::calloc(1, size);
    if (!obj) return nullptr;
    *static_cast<Class*>(obj) = cls;
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    st().live[obj] = 1;
    return obj;
}

Class isaOf(const void* obj) { return obj ? *static_cast<Class const*>(obj) : nullptr; }

IMP lookupForSend(void* self, SEL s);

template <typename R = void*>
R send(void* self, SEL s) {
    return reinterpret_cast<R (*)(void*, SEL)>(lookupForSend(self, s))(self, s);
}

std::atomic<bool> g_lenientMsgs{false};
std::mutex g_lenientMu;
std::vector<std::pair<std::string, int>> g_lenientLog;

std::string describeSend(void* self, SEL s) {
    const Class c = isaOf(self);
    const ClassInfo* ci = infoOf(c);
    if (ci && ci->meta) return "+[" + classNameOf(static_cast<Class>(self)) + " " + (s ? s : "?") + "]";
    return "-[" + (ci ? ci->name : std::string("?")) + " " + (s ? s : "?") + "]";
}

[[noreturn]] void fatalUnrecognized(void* self, SEL s) {
    std::string msg = "unrecognized selector sent to ";
    const std::string d = describeSend(self, s);
    msg += d[0] == '+' ? "class " : "instance ";
    msg += d;
    loader::guestFatal(msg);
}

// Lenient mode (programs run for exploration): an unknown message is recorded and answers nil.
std::map<std::pair<void*, std::string>, void*> g_dynProps;

bool isManagedObject(void* self) {
    if (!self) return false;
    const Class c0 = isaOf(self);
    const ClassInfo* c0i = infoOf(c0);
    if (!c0i || c0i->meta) return false;
    for (Class c = c0; c; c = c->superclass) {
        const ClassInfo* ci = infoOf(c);
        if (ci && ci->name == "NSManagedObject") return true;
    }
    return false;
}

extern "C" void* ilayer_objc_unrecognized(void* self, SEL s, void* a0) {
    // Core Data @dynamic properties: setFoo: stores, foo returns the stored value.
    if (s && isManagedObject(self)) {
        std::string n = s;
        std::lock_guard<std::mutex> lk(g_lenientMu);
        if (n.size() > 4 && n.compare(0, 3, "set") == 0 && n.back() == ':') {
            std::string key = n.substr(3, n.size() - 4);
            if (!key.empty()) key[0] = static_cast<char>(tolower(key[0]));
            g_dynProps[{self, key}] = a0;
            return nullptr;
        }
        if (n.find(':') == std::string::npos) {
            auto it = g_dynProps.find({self, n});
            return it == g_dynProps.end() ? nullptr : it->second;
        }
    }
    if (!g_lenientMsgs.load()) fatalUnrecognized(self, s);
    const std::string d = describeSend(self, s);
    std::lock_guard<std::mutex> lk(g_lenientMu);
    for (auto& e : g_lenientLog)
        if (e.first == d) { ++e.second; return nullptr; }
    if (g_lenientLog.size() < 500) g_lenientLog.emplace_back(d, 1);
    return nullptr;
}
// Singleton accessors of stub classes (+[UNUserNotificationCenter currentNotificationCenter], +sharedInstance, ...)
// return one shared instance, so that code which unwraps the result goes on.
void* stubSingleton(void* self, SEL s) {
    if (!s || !self) return nullptr;
    const ClassInfo* meta = infoOf(isaOf(self));
    const ClassInfo* ci = infoOf(static_cast<Class>(self));
    if (!(meta && meta->meta && ci && ci->stub)) return nullptr;
    const std::string n = s;
    static const char* const kPre[] = {"current", "shared", "default", "main", "standard", "global", "instance"};
    if (n.find(':') != std::string::npos) return nullptr;
    bool pre = false;
    for (const char* p : kPre) if (n.compare(0, std::strlen(p), p) == 0) pre = true;
    if (!pre) return nullptr;
    static std::map<void*, void*> inst;
    std::lock_guard<std::mutex> lk(g_lenientMu);
    auto it = inst.find(self);
    if (it == inst.end()) it = inst.emplace(self, detail::allocInstance(static_cast<Class>(self))).first;
    return it->second;
}
extern "C" void* ilayer_objc_nilreturn(void* self, SEL s) { return stubSingleton(self, s); }
std::vector<std::string> g_stubbedClasses;

// --------------------------------------------------------------- lookups --

IMP findInChain(Class cls, SEL s) {
    for (Class c = cls; c; c = c->superclass) {
        const ClassInfo* ci = infoOf(c);
        if (!ci) continue;
        auto it = ci->methods.find(s);
        if (it != ci->methods.end()) return it->second;
    }
    return nullptr;
}

void ensureInitialized(Class cls) {
    ClassInfo* ci = infoOf(cls);
    if (!ci || ci->initialized || ci->meta) return;
    if (cls->superclass) ensureInitialized(cls->superclass);
    ci->initialized = true;
    if (IMP init = findInChain(cls->isa, sel("initialize"))) reinterpret_cast<void (*)(void*, SEL)>(init)(cls, sel("initialize"));
}

IMP lookupForSend(void* self, SEL s) {
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    Class cls = isaOf(self);
    if (!cls) return reinterpret_cast<IMP>(&ilayer_objc_unrecognized);
    const ClassInfo* ci = infoOf(cls);
    if (ci && ci->meta) ensureInitialized(static_cast<Class>(self));  // messaging a class
    IMP imp = findInChain(cls, s);
    if (!imp && ci && ci->stub) return reinterpret_cast<IMP>(&ilayer_objc_nilreturn);
    return imp ? imp : reinterpret_cast<IMP>(&ilayer_objc_unrecognized);
}

}  // namespace

SEL registerSelector(const char* name) {
    if (!name) return nullptr;
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    return st().sels.emplace(name).first->c_str();
}

Class lookUpClass(const std::string& name) {
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    auto it = st().byName.find(name);
    return it == st().byName.end() ? nullptr : it->second;
}

std::string classNameOf(Class cls) {
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    const ClassInfo* ci = infoOf(cls);
    return ci ? ci->name : std::string();
}

IMP lookupMethod(Class cls, SEL s) {
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    return findInChain(cls, s);
}

size_t liveObjectCount() {
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    return st().live.size();
}

namespace {

// ------------------------------------------------------ reference counting --

void* retainObject(void* obj) {
    if (!obj) return nullptr;
    if (detail::isBlockObject(obj)) return detail::blockRetain(obj);
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    auto it = st().live.find(obj);
    if (it != st().live.end() && it->second > 0) ++it->second;
    return obj;
}

void deallocObject(void* obj) {
    // -dealloc runs with the count at -1 (deallocating): retains / releases are ignored.
    send(obj, sel("dealloc"));
}

void releaseObject(void* obj) {
    if (!obj) return;
    if (detail::isBlockObject(obj)) {
        detail::blockRelease(obj);
        return;
    }
    bool dealloc = false;
    {
        std::lock_guard<std::recursive_mutex> lk(st().mu);
        auto it = st().live.find(obj);
        if (it == st().live.end() || it->second <= 0) return;
        if (--it->second == 0) {
            it->second = -1;
            dealloc = true;
        }
    }
    if (dealloc) deallocObject(obj);
}

void* autoreleaseObject(void* obj) {
    if (obj) t_pool.push_back(obj);
    return obj;
}

// ---------------------------------------------------------- NSObject natives --

extern "C" {

void* nso_alloc(void* cls, SEL) { return instanceOf(static_cast<Class>(cls)); }
void* nso_new(void* cls, SEL) {
    void* o = send(cls, sel("alloc"));
    return send(o, sel("init"));
}
void* nso_class_self(void* cls, SEL) { return cls; }
void* nso_superclass_c(void* cls, SEL) { return static_cast<Class>(cls)->superclass; }
void nso_noop(void*, SEL) {}
int nso_isSubclassOfClass(void* cls, SEL, void* other) {
    for (Class c = static_cast<Class>(cls); c; c = c->superclass)
        if (c == other) return 1;
    return 0;
}
int nso_instancesRespondToSelector(void* cls, SEL, SEL s) { return findInChain(static_cast<Class>(cls), s) != nullptr; }
void* nso_class_name(void* cls, SEL) { return cls; }

void* nso_init(void* self, SEL) { return self; }
void* nso_self(void* self, SEL) { return self; }
void* nso_class(void* self, SEL) {
    Class c = isaOf(self);
    return c;
}
void* nso_superclass(void* self, SEL) {
    Class c = isaOf(self);
    return c ? c->superclass : nullptr;
}
void* nso_retain(void* self, SEL) { return retainObject(self); }
void nso_release(void* self, SEL) { releaseObject(self); }
void* nso_autorelease(void* self, SEL) { return autoreleaseObject(self); }
unsigned long nso_retainCount(void* self, SEL) {
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    auto it = st().live.find(self);
    return it == st().live.end() ? ~0ul : (it->second < 0 ? 0 : static_cast<unsigned long>(it->second));
}
int nso_isKindOfClass(void* self, SEL, void* cls) {
    for (Class c = isaOf(self); c; c = c->superclass)
        if (c == cls) return 1;
    return 0;
}
int nso_isMemberOfClass(void* self, SEL, void* cls) { return isaOf(self) == cls; }
int nso_respondsToSelector(void* self, SEL, SEL s) {
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    return s && findInChain(isaOf(self), s) != nullptr;
}
int nso_isEqual(void* self, SEL, void* other) { return self == other; }
unsigned long nso_hash(void* self, SEL) { return reinterpret_cast<unsigned long>(self); }
int nso_isProxy(void*, SEL) { return 0; }

bool conformsRec(void* proto, const char* name, int depth) {
    if (!proto || depth > 16) return false;
    const char* pn = *reinterpret_cast<const char* const*>(static_cast<char*>(proto) + 8);
    if (pn && std::strcmp(pn, name) == 0) return true;
    const uintptr_t* list = *reinterpret_cast<const uintptr_t* const*>(static_cast<char*>(proto) + 16);  // protocol_list_t*
    if (!list) return false;
    const uint64_t n = list[0];
    for (uint64_t i = 0; i < n && i < 256; ++i)
        if (conformsRec(reinterpret_cast<void*>(list[1 + i]), name, depth + 1)) return true;
    return false;
}

int nso_conformsToProtocol(void* self, SEL, void* proto) {
    if (!proto) return 0;
    const char* name = *reinterpret_cast<const char* const*>(static_cast<char*>(proto) + 8);
    if (!name) return 0;
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    for (Class c = isaOf(self); c; c = c->superclass) {
        const ClassInfo* ci = infoOf(c);
        if (!ci) continue;
        for (void* p : ci->protocols)
            if (conformsRec(p, name, 0)) return 1;
    }
    return 0;
}
int nso_class_conformsToProtocol(void* cls, SEL s, void* proto) {
    // +conformsToProtocol: asks about instances of the class
    void* tmp[1] = {cls};
    (void)tmp;
    if (!proto) return 0;
    const char* name = *reinterpret_cast<const char* const*>(static_cast<char*>(proto) + 8);
    (void)s;
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    for (Class c = static_cast<Class>(cls); c; c = c->superclass) {
        const ClassInfo* ci = infoOf(c);
        if (!ci) continue;
        for (void* p : ci->protocols)
            if (conformsRec(p, name, 0)) return 1;
    }
    return 0;
}

void* nso_performSelector(void* self, SEL, SEL s) { return send(self, s); }
void* nso_performSelector1(void* self, SEL, SEL s, void* a) {
    return reinterpret_cast<void* (*)(void*, SEL, void*)>(lookupForSend(self, s))(self, s, a);
}

void nso_dealloc(void* self, SEL) {
    // Run .cxx_destruct (ARC ivar cleanup) from the most derived class up, then free.
    {
        std::lock_guard<std::recursive_mutex> lk(st().mu);
    }
    SEL dtor = sel(".cxx_destruct");
    for (Class c = isaOf(self); c; c = c->superclass) {
        IMP imp = nullptr;
        {
            std::lock_guard<std::recursive_mutex> lk(st().mu);
            const ClassInfo* ci = infoOf(c);
            if (ci && (ci->roFlags & kRoHasCxxStructors)) {
                auto it = ci->methods.find(dtor);
                if (it != ci->methods.end()) imp = it->second;
            }
        }
        if (imp) reinterpret_cast<void (*)(void*, SEL)>(imp)(self, dtor);
    }
    {
        std::lock_guard<std::recursive_mutex> lk(st().mu);
        st().live.erase(self);
    }
    std::free(self);
}

// ------------------------------------------------- libobjc C entry points --

void* ilayer_objc_retain(void* o) { return retainObject(o); }
void ilayer_objc_release(void* o) { releaseObject(o); }
void* ilayer_objc_autorelease(void* o) { return autoreleaseObject(o); }
void* ilayer_objc_autoreleaseReturnValue(void* o) { return autoreleaseObject(o); }
void* ilayer_objc_retainAutoreleasedReturnValue(void* o) { return retainObject(o); }
void* ilayer_objc_retainAutoreleaseReturnValue(void* o) { return autoreleaseObject(retainObject(o)); }
void* ilayer_objc_unsafeClaimAutoreleasedReturnValue(void* o) { return o; }
void ilayer_objc_storeStrong(void** location, void* value) {
    void* old = *location;
    if (old == value) return;
    retainObject(value);
    *location = value;
    releaseObject(old);
}
void* ilayer_objc_autoreleasePoolPush() {
    t_poolMarks.push_back(t_pool.size());
    return reinterpret_cast<void*>(t_poolMarks.size());
}
void ilayer_objc_autoreleasePoolPop(void* token) {
    const size_t depth = reinterpret_cast<size_t>(token);
    if (depth == 0 || depth > t_poolMarks.size()) return;
    const size_t mark = t_poolMarks[depth - 1];
    t_poolMarks.resize(depth - 1);
    while (t_pool.size() > mark) {
        void* o = t_pool.back();
        t_pool.pop_back();
        releaseObject(o);
    }
}
void* ilayer_objc_alloc(void* cls) { return send(cls, sel("alloc")); }
void* ilayer_objc_allocWithZone(void* cls, void*) { return send(cls, sel("alloc")); }
void* ilayer_objc_alloc_init(void* cls) { return send(send(cls, sel("alloc")), sel("init")); }
void* ilayer_objc_opt_new(void* cls) { return send(cls, sel("new")); }
void* ilayer_objc_opt_class(void* o) { return o ? send(o, sel("class")) : nullptr; }
void* ilayer_objc_opt_self(void* o) { return o; }
int ilayer_objc_opt_isKindOfClass(void* o, void* cls) { return o ? nso_isKindOfClass(o, nullptr, cls) : 0; }
int ilayer_objc_opt_respondsToSelector(void* o, SEL s) { return o ? nso_respondsToSelector(o, nullptr, s) : 0; }

void ilayer_objc_setProperty_atomic(void* self, SEL, void* value, ptrdiff_t offset) {
    void** slot = reinterpret_cast<void**>(static_cast<char*>(self) + offset);
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    ilayer_objc_storeStrong(slot, value);
}
void ilayer_objc_setProperty_nonatomic(void* self, SEL, void* value, ptrdiff_t offset) {
    ilayer_objc_storeStrong(reinterpret_cast<void**>(static_cast<char*>(self) + offset), value);
}
void* ilayer_objc_getProperty(void* self, SEL, ptrdiff_t offset, int) {
    void* v = *reinterpret_cast<void**>(static_cast<char*>(self) + offset);
    return autoreleaseObject(retainObject(v));
}

// A class asked for by name that this runtime does not know is handed out as a stub when it looks like a framework
// class (two capital letters, e.g. UNUserNotificationCenter): Rust and Swift code panics on nil here, a stub lets it go on.
Class lookUpOrStub(const char* name) {
    if (!name) return nullptr;
    if (Class c = lookUpClass(name)) return c;
    const size_t n = std::strlen(name);
    if (n < 4 || !std::isupper(static_cast<unsigned char>(name[0])) || !std::isupper(static_cast<unsigned char>(name[1]))) return nullptr;
    for (size_t i = 0; i < n; ++i)
        if (!std::isalnum(static_cast<unsigned char>(name[i])) && name[i] != '_') return nullptr;
    return detail::makeStubClass(name);
}
void* ilayer_objc_getClass(const char* name) { return lookUpOrStub(name); }
void* ilayer_object_getClass(void* o) { return isaOf(o); }
SEL ilayer_sel_registerName(const char* n) { return registerSelector(n); }
// The object returned by missing Create/Copy functions of Core* frameworks: a stub instance that answers every message with nil.
void* ilayer_lenient_placeholder() {
    static void* p = detail::allocInstance(detail::makeStubClass("__LenientPlaceholder"));
    return p;
}

// ---- classes built at run time (Rust's objc crates, plugins): allocateClassPair + addMethod/addIvar ----
struct DynIvar { std::string name; uint32_t offset; };
struct DynClass { uint32_t end; uint32_t cap; };
std::map<Class, DynClass>& dynClasses() { static std::map<Class, DynClass> m; return m; }
std::map<std::pair<Class, std::string>, DynIvar*>& dynIvars() { static std::map<std::pair<Class, std::string>, DynIvar*> m; return m; }

void* ilayer_objc_allocateClassPair(Class super, const char* name, size_t extra) {
    (void)extra;
    if (!name || lookUpClass(name)) return nullptr;  // the name is taken
    const ClassInfo* si = super ? infoOf(super) : nullptr;
    const uint32_t base = si ? si->instanceSize : sizeof(void*);
    constexpr uint32_t kSlack = 1024;
    static std::deque<std::string> names;
    names.push_back(name);
    Class c = detail::defineNativeClass(names.back().c_str(), super, base + kSlack);
    dynClasses()[c] = {base, base + kSlack};
    return c;
}
void ilayer_objc_registerClassPair(Class) {}
void ilayer_objc_disposeClassPair(Class) {}
int ilayer_class_addMethod(Class cls, SEL s, IMP imp, const char*) {
    ClassInfo* ci = infoOf(cls);
    if (!ci || !s || !imp) return 0;
    const bool had = ci->methods.count(s) != 0;
    ci->methods[s] = imp;
    return had ? 0 : 1;
}
IMP ilayer_class_replaceMethod(Class cls, SEL s, IMP imp, const char*) {
    ClassInfo* ci = infoOf(cls);
    if (!ci || !s || !imp) return nullptr;
    IMP old = ci->methods.count(s) ? ci->methods[s] : nullptr;
    ci->methods[s] = imp;
    return old;
}
int ilayer_class_addIvar(Class cls, const char* name, size_t size, uint8_t alignLog2, const char*) {
    auto it = dynClasses().find(cls);
    if (it == dynClasses().end() || !name) return 0;
    const uint32_t al = 1u << std::min<uint8_t>(alignLog2, 6);
    uint32_t off = (it->second.end + al - 1) & ~(al - 1);
    if (off + size > it->second.cap) return 0;
    it->second.end = static_cast<uint32_t>(off + size);
    infoOf(cls)->instanceSize = std::max<uint32_t>(infoOf(cls)->instanceSize, it->second.end);
    static std::deque<DynIvar> store;
    store.push_back(DynIvar{name, off});
    dynIvars()[{cls, name}] = &store.back();
    return 1;
}
void* ilayer_class_getInstanceVariable(Class cls, const char* name) {
    if (!name) return nullptr;
    for (Class c = cls; c; c = c->superclass) {
        auto it = dynIvars().find({c, name});
        if (it != dynIvars().end()) return it->second;
    }
    return nullptr;
}
ptrdiff_t ilayer_ivar_getOffset(void* iv) { return iv ? static_cast<ptrdiff_t>(static_cast<DynIvar*>(iv)->offset) : 0; }
const char* ilayer_ivar_getName(void* iv) { return iv ? static_cast<DynIvar*>(iv)->name.c_str() : nullptr; }
int ilayer_class_addProtocol(Class, void*) { return 1; }
int ilayer_class_conformsToProtocol(Class, void*) { return 0; }
void* ilayer_objc_getProtocol(const char*) { return nullptr; }
void* ilayer_objc_lookUpClass(const char* name) { return lookUpOrStub(name); }
void* ilayer_class_getSuperclass(Class c) { return c ? c->superclass : nullptr; }
const char* ilayer_sel_getName(SEL s) { return s; }
int ilayer_class_respondsToSelector(Class c, SEL s) { return c && s && findInChain(c, s) != nullptr; }
const char* ilayer_object_getClassName(void* o) { return o ? classNameOf(isaOf(o)).c_str() : "nil"; }
const char* ilayer_class_getName(void* c) {
    static thread_local std::string tmp;
    tmp = classNameOf(static_cast<Class>(c));
    return tmp.c_str();
}

// Trampolines (assembly below).
void ilayer_objc_msgSend();
void ilayer_objc_msgSendSuper();
void ilayer_objc_msgSendSuper2();

struct ObjcSuper {
    void* receiver;
    Class cls;
};

// Called by the trampolines. Never returns null.
void* ilayer_objc_lookup(void* self, SEL s) { return lookupForSend(self, s); }

void* ilayer_objc_lookup_super(ObjcSuper* sup, SEL s, long skipCurrent) {
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    Class start = skipCurrent ? (sup->cls ? sup->cls->superclass : nullptr) : sup->cls;
    IMP imp = start ? findInChain(start, s) : nullptr;
    return imp ? imp : reinterpret_cast<void*>(&ilayer_objc_unrecognized);
}

}  // extern "C"

// ---------------------------------------------------------- built-in classes --

ObjcClass g_nsobject, g_nsobjectMeta;
char g_emptyCache[64];
uintptr_t g_emptyVtable[4];

void addNative(Class owner, const char* name, void* fn) { infoOf(owner)->methods[sel(name)] = fn; }

void initBuiltins() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::lock_guard<std::recursive_mutex> lk(st().mu);
        g_nsobject = {&g_nsobjectMeta, nullptr, g_emptyCache, 0, 0};
        g_nsobjectMeta = {&g_nsobjectMeta, &g_nsobject, g_emptyCache, 0, 0};  // root metaclass inherits the root class
        auto mk = [](Class c, const char* name, bool meta) {
            auto ci = std::make_unique<ClassInfo>();
            ci->cls = c;
            ci->name = name;
            ci->meta = meta;
            ci->initialized = true;
            ci->loaded = true;
            st().classes[c] = std::move(ci);
        };
        mk(&g_nsobject, "NSObject", false);
        mk(&g_nsobjectMeta, "NSObject", true);
        st().byName["NSObject"] = &g_nsobject;

        Class m = &g_nsobjectMeta, c = &g_nsobject;
        addNative(m, "alloc", reinterpret_cast<void*>(nso_alloc));
        addNative(m, "allocWithZone:", reinterpret_cast<void*>(nso_alloc));
        addNative(m, "new", reinterpret_cast<void*>(nso_new));
        addNative(m, "class", reinterpret_cast<void*>(nso_class_self));
        addNative(m, "superclass", reinterpret_cast<void*>(nso_superclass_c));
        addNative(m, "initialize", reinterpret_cast<void*>(nso_noop));
        addNative(m, "isSubclassOfClass:", reinterpret_cast<void*>(nso_isSubclassOfClass));
        addNative(m, "instancesRespondToSelector:", reinterpret_cast<void*>(nso_instancesRespondToSelector));
        addNative(m, "conformsToProtocol:", reinterpret_cast<void*>(nso_class_conformsToProtocol));
        (void)nso_class_name;
        addNative(c, "init", reinterpret_cast<void*>(nso_init));
        addNative(c, "self", reinterpret_cast<void*>(nso_self));
        addNative(c, "class", reinterpret_cast<void*>(nso_class));
        addNative(c, "superclass", reinterpret_cast<void*>(nso_superclass));
        addNative(c, "retain", reinterpret_cast<void*>(nso_retain));
        addNative(c, "release", reinterpret_cast<void*>(nso_release));
        addNative(c, "autorelease", reinterpret_cast<void*>(nso_autorelease));
        addNative(c, "retainCount", reinterpret_cast<void*>(nso_retainCount));
        addNative(c, "isKindOfClass:", reinterpret_cast<void*>(nso_isKindOfClass));
        addNative(c, "isMemberOfClass:", reinterpret_cast<void*>(nso_isMemberOfClass));
        addNative(c, "respondsToSelector:", reinterpret_cast<void*>(nso_respondsToSelector));
        addNative(c, "conformsToProtocol:", reinterpret_cast<void*>(nso_conformsToProtocol));
        addNative(c, "isEqual:", reinterpret_cast<void*>(nso_isEqual));
        addNative(c, "hash", reinterpret_cast<void*>(nso_hash));
        addNative(c, "isProxy", reinterpret_cast<void*>(nso_isProxy));
        addNative(c, "performSelector:", reinterpret_cast<void*>(nso_performSelector));
        addNative(c, "performSelector:withObject:", reinterpret_cast<void*>(nso_performSelector1));
        addNative(c, "dealloc", reinterpret_cast<void*>(nso_dealloc));
        infoOf(c)->instanceSize = sizeof(void*);
        detail::initFoundation();
    });
}

// ------------------------------------------------------------ image metadata --

struct Reg {
    loader::LoadedImage& img;
    ImageSummary& sum;
    std::string error;
    std::vector<Class> classes;                  // registered in this call
    std::vector<std::pair<Class, SEL>> catLoads;  // category +load methods (class, selector "load")
    std::vector<IMP> catLoadImps;

    bool fail(const std::string& m) {
        if (error.empty()) error = m;
        return false;
    }
    template <typename T>
    const T* ptr(const void* p, size_t n = sizeof(T)) const {
        return img.contains(p, n) ? static_cast<const T*>(p) : nullptr;
    }
    // A NUL-terminated string that lies entirely inside the image.
    const char* str(const char* p) const {
        if (!p || !img.contains(p, 1)) return nullptr;
        const size_t room = img.base() + img.mappedSize() - reinterpret_cast<uintptr_t>(p);
        return strnlen(p, room) < room ? p : nullptr;
    }
};

uint32_t u32(const void* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
uint64_t u64(const void* p) { uint64_t v; std::memcpy(&v, p, 8); return v; }
const void* ptrAt(const void* p) { const void* v; std::memcpy(&v, p, 8); return v; }

bool parseMethodList(Reg& r, const void* list, std::unordered_map<SEL, IMP>& out, bool isCategoryClassList) {
    if (!list) return true;
    if (!r.img.contains(list, 8)) return r.fail("a method list lies outside the image");
    const uint32_t flags = u32(list), count = u32(static_cast<const char*>(list) + 4);
    const bool small = (flags & 0x80000000u) != 0;
    const uint32_t entsize = flags & 0xFFFCu;
    if (count > kMaxList || entsize != (small ? 12u : 24u)) return r.fail("unsupported method list layout");
    if (!r.img.contains(list, 8 + static_cast<size_t>(count) * entsize)) return r.fail("a method list is truncated");
    for (uint32_t i = 0; i < count; ++i) {
        const char* m = static_cast<const char*>(list) + 8 + static_cast<size_t>(i) * entsize;
        const char* name;
        IMP imp;
        if (!small) {
            name = r.str(static_cast<const char*>(ptrAt(m)));
            imp = const_cast<void*>(ptrAt(m + 16));
        } else {
            const int32_t nameOff = static_cast<int32_t>(u32(m));
            const char* ref = m + nameOff;  // address of a selector reference
            if (!r.img.contains(ref, 8)) return r.fail("a small method name reference is outside the image");
            name = r.str(static_cast<const char*>(ptrAt(ref)));
            const int32_t impOff = static_cast<int32_t>(u32(m + 8));
            imp = const_cast<char*>(m + 8 + impOff);
        }
        if (!name || !imp) {
            r.sum.warnings.push_back("skipped a method with an unreadable name or implementation");
            continue;
        }
        const SEL s = registerSelector(name);
        if (isCategoryClassList && std::strcmp(name, "load") == 0) {
            r.catLoadImps.push_back(imp);
            continue;
        }
        out[s] = imp;
    }
    return true;
}

bool parseProtocolList(Reg& r, const void* list, std::vector<void*>& out) {
    if (!list) return true;
    if (!r.img.contains(list, 8)) return r.fail("a protocol list lies outside the image");
    const uint64_t n = u64(list);
    if (n > 4096 || !r.img.contains(list, 8 + n * 8)) return r.fail("a protocol list is invalid");
    for (uint64_t i = 0; i < n; ++i) {
        void* p = const_cast<void*>(ptrAt(static_cast<const char*>(list) + 8 + i * 8));
        if (p && r.img.contains(p, 24)) out.push_back(p);
    }
    return true;
}

bool registerClass(Reg& r, Class cls) {
    if (!r.ptr<ObjcClass>(cls)) return r.fail("a class object lies outside the image");
    Class meta = cls->isa;
    if (!r.ptr<ObjcClass>(meta)) return r.fail("a metaclass lies outside the image");
    const char* ro = reinterpret_cast<const char*>(cls->bits & ~static_cast<uintptr_t>(7));
    const char* roMeta = reinterpret_cast<const char*>(meta->bits & ~static_cast<uintptr_t>(7));
    if (!r.ptr<char>(ro, 72) || !r.ptr<char>(roMeta, 72)) return r.fail("class_ro_t lies outside the image");
    const char* name = r.str(static_cast<const char*>(ptrAt(ro + 24)));
    if (!name) return r.fail("a class has an unreadable name");
    if (cls->bits & 3) return r.fail(std::string("class ") + name + " is a Swift class (not supported)");

    auto ci = std::make_unique<ClassInfo>();
    auto mi = std::make_unique<ClassInfo>();
    ci->cls = cls; ci->name = name; ci->meta = false; ci->instanceSize = u32(ro + 8); ci->roFlags = u32(ro);
    mi->cls = meta; mi->name = name; mi->meta = true; mi->instanceSize = u32(roMeta + 8); mi->roFlags = u32(roMeta);
    ci->imageId = mi->imageId = r.img.id();
    if (!parseMethodList(r, ptrAt(ro + 32), ci->methods, false) || !parseMethodList(r, ptrAt(roMeta + 32), mi->methods, false)) return false;
    if (!parseProtocolList(r, ptrAt(ro + 40), ci->protocols)) return false;
    if (!(u32(ro) & kRoMeta) == false) return r.fail(std::string("class ") + name + " is flagged as a metaclass");

    std::lock_guard<std::recursive_mutex> lk(st().mu);
    if (st().byName.count(name)) r.sum.warnings.push_back(std::string("class ") + name + " was already registered; the new definition replaces it");
    st().byName[name] = cls;
    st().classes[cls] = std::move(ci);
    st().classes[meta] = std::move(mi);
    r.classes.push_back(cls);
    r.sum.classNames.push_back(name);
    ++r.sum.classes;
    return true;
}

bool registerCategory(Reg& r, const char* cat) {
    if (!r.ptr<char>(cat, 48)) return r.fail("a category lies outside the image");
    Class cls = static_cast<Class>(const_cast<void*>(ptrAt(cat + 8)));
    if (!cls) {
        r.sum.warnings.push_back("a category on a class that is not available was skipped");
        return true;
    }
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    ClassInfo* ci = infoOf(cls);
    ClassInfo* mi = infoOf(cls->isa);
    if (!ci || !mi) return r.fail("a category extends an unknown class");
    if (!parseMethodList(r, ptrAt(cat + 16), ci->methods, false)) return false;
    if (!parseMethodList(r, ptrAt(cat + 24), mi->methods, true)) return false;
    if (!parseProtocolList(r, ptrAt(cat + 32), ci->protocols)) return false;
    ++r.sum.categories;
    return true;
}

template <typename F>
bool forEachPointer(Reg& r, const char* section, F f) {
    const loader::SectionInfo* sec = r.img.findSection(section);
    if (!sec) return true;
    const size_t n = static_cast<size_t>(sec->size / 8);
    const char* base = reinterpret_cast<const char*>(sec->addr);
    for (size_t i = 0; i < n; ++i) {
        if (!f(base + i * 8)) return false;
    }
    return true;
}

void unregisterImage(uint64_t imageId) {
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    for (auto it = st().classes.begin(); it != st().classes.end();) {
        if (it->second->imageId == imageId) {
            if (!it->second->meta) {
                auto b = st().byName.find(it->second->name);
                if (b != st().byName.end() && b->second == it->first) st().byName.erase(b);
            }
            it = st().classes.erase(it);
        } else {
            ++it;
        }
    }
}

void callLoad(Class cls) {
    ClassInfo* ci = infoOf(cls);
    if (!ci || ci->loaded) return;
    ci->loaded = true;
    if (cls->superclass) callLoad(cls->superclass);
    ClassInfo* mi = infoOf(cls->isa);
    if (!mi) return;
    auto it = mi->methods.find(sel("load"));
    if (it != mi->methods.end()) reinterpret_cast<void (*)(void*, SEL)>(it->second)(cls, sel("load"));
}

}  // namespace

bool registerImage(loader::LoadedImage& image, ImageSummary* summary, std::string* error) {
    initBuiltins();
    ImageSummary local;
    ImageSummary& sum = summary ? *summary : local;
    Reg r{image, sum, {}, {}, {}, {}};
    auto fail = [&]() {
        if (error) *error = "Objective-C metadata: " + r.error;
        unregisterImage(image.id());
        return false;
    };
    image.addUnloadCallback([id = image.id()] { unregisterImage(id); });

    // 1. classes
    if (!forEachPointer(r, "__objc_classlist", [&](const char* slot) { return registerClass(r, static_cast<Class>(const_cast<void*>(ptrAt(slot)))); })) return fail();

    // 2. instance layout: ivar offsets were baked in by the compiler against the superclass size that
    //    was current at build time. When our (native) superclass has a different size, slide them.
    {
        std::unordered_set<Class> done;
        std::function<bool(Class)> slide = [&](Class cls) -> bool {
            if (!done.insert(cls).second) return true;
            if (!cls->superclass) return true;
            ClassInfo* ci = infoOf(cls);
            ClassInfo* sup = infoOf(cls->superclass);
            if (!sup) {
                r.fail("class " + ci->name + " has a superclass that is not registered");
                return false;
            }
            if (sup->imageId == image.id() && !slide(cls->superclass)) return false;
            char* ro = reinterpret_cast<char*>(cls->bits & ~static_cast<uintptr_t>(7));
            const uint32_t start = u32(ro + 4), size = u32(ro + 8);
            if (start == sup->instanceSize) {
                ci->instanceSize = size;
                return true;
            }
            const int64_t delta = static_cast<int64_t>(sup->instanceSize) - static_cast<int64_t>(start);
            if (static_cast<int64_t>(size) + delta < static_cast<int64_t>(sup->instanceSize)) {
                r.fail("class " + ci->name + ": cannot slide instance layout");
                return false;
            }
            const uint32_t newSize = static_cast<uint32_t>(size + delta);
            std::memcpy(ro + 4, &sup->instanceSize, 4);
            std::memcpy(ro + 8, &newSize, 4);
            ci->instanceSize = newSize;
            const void* ivars = ptrAt(ro + 48);
            if (ivars) {
                const char* il = static_cast<const char*>(ivars);
                if (!image.contains(il, 8)) {
                    r.fail("class " + ci->name + ": ivar list outside the image");
                    return false;
                }
                const uint32_t entsize = u32(il) & ~3u, count = u32(il + 4);
                if (entsize < 32 || !image.contains(il, 8 + static_cast<size_t>(count) * entsize)) {
                    r.fail("class " + ci->name + ": malformed ivar list");
                    return false;
                }
                for (uint32_t i = 0; i < count; ++i) {
                    char* ent = const_cast<char*>(il) + 8 + static_cast<size_t>(i) * entsize;
                    void* offp = const_cast<void*>(ptrAt(ent));
                    if (!offp || !image.contains(offp, 4)) continue;
                    int32_t off;
                    std::memcpy(&off, offp, 4);
                    const int64_t n = static_cast<int64_t>(off) + delta;
                    if (n < 0 || n > 0x7fffffff) {
                        r.fail("class " + ci->name + ": ivar offset out of range after sliding");
                        return false;
                    }
                    off = static_cast<int32_t>(n);
                    std::memcpy(offp, &off, 4);
                }
            }
            return true;
        };
        for (Class cls : r.classes)
            if (!slide(cls)) return fail();
    }

    // 3. categories (method names are still plain strings here)
    if (!forEachPointer(r, "__objc_catlist", [&](const char* slot) { return registerCategory(r, static_cast<const char*>(ptrAt(slot))); })) return fail();

    // 4. protocols: only counted (conformance is answered from the class lists)
    forEachPointer(r, "__objc_protolist", [&](const char*) { ++sum.protocols; return true; });

    // 5. selector references: point them at the interned selectors
    if (!forEachPointer(r, "__objc_selrefs", [&](const char* slot) {
            const char* name = r.str(static_cast<const char*>(ptrAt(slot)));
            if (!name) return r.fail("a selector reference does not point at a string");
            const SEL canon = registerSelector(name);
            std::memcpy(const_cast<char*>(slot), &canon, sizeof(canon));
            ++sum.selectorRefs;
            return true;
        }))
        return fail();

    // 6. +load runs on the guest thread, right before main
    std::vector<Class> nonLazy;
    forEachPointer(r, "__objc_nlclslist", [&](const char* slot) { nonLazy.push_back(static_cast<Class>(const_cast<void*>(ptrAt(slot)))); return true; });
    std::vector<IMP> catImps = r.catLoadImps;
    std::vector<Class> catClasses;
    (void)catClasses;
    sum.loadMethods = nonLazy.size() + catImps.size();
    image.addStartupHook([nonLazy, catImps] {
        for (Class c : nonLazy) callLoad(c);
        for (IMP imp : catImps) reinterpret_cast<void (*)(void*, SEL)>(imp)(nullptr, sel("load"));
    });
    return true;
}

// ----------------------------------------------------------------- libobjc --


// Weak references are not zeroing here: they keep the pointer (objects of a short run are rarely freed under them).
extern "C" void* ilayer_objc_initWeak(void** loc, void* o) { *loc = o; return o; }
extern "C" void* ilayer_objc_storeWeak(void** loc, void* o) { *loc = o; return o; }
extern "C" void* ilayer_objc_loadWeakRetained(void** loc) { return *loc ? retainObject(*loc) : nullptr; }
extern "C" void* ilayer_objc_loadWeak(void** loc) { return *loc ? autoreleaseObject(retainObject(*loc)) : nullptr; }
extern "C" void ilayer_objc_destroyWeak(void** loc) { *loc = nullptr; }
extern "C" void ilayer_objc_copyWeak(void** dst, void** src) { *dst = *src; }
extern "C" void ilayer_objc_moveWeak(void** dst, void** src) { *dst = *src; *src = nullptr; }

namespace {

#define ILAYER_OBJC_EXPORTS(X)                                                                             \
    X("_objc_msgSend", ilayer_objc_msgSend)                                                                 \
    X("_objc_msgSendSuper", ilayer_objc_msgSendSuper)                                                       \
    X("_objc_msgSendSuper2", ilayer_objc_msgSendSuper2)                                                     \
    X("_objc_initWeak", ilayer_objc_initWeak)                                                               \
    X("_objc_storeWeak", ilayer_objc_storeWeak)                                                             \
    X("_objc_loadWeakRetained", ilayer_objc_loadWeakRetained)                                               \
    X("_objc_loadWeak", ilayer_objc_loadWeak)                                                               \
    X("_objc_destroyWeak", ilayer_objc_destroyWeak)                                                         \
    X("_objc_copyWeak", ilayer_objc_copyWeak)                                                               \
    X("_objc_moveWeak", ilayer_objc_moveWeak)                                                               \
    X("_objc_retain", ilayer_objc_retain)                                                                   \
    X("_objc_release", ilayer_objc_release)                                                                 \
    X("_objc_autorelease", ilayer_objc_autorelease)                                                         \
    X("_objc_autoreleaseReturnValue", ilayer_objc_autoreleaseReturnValue)                                   \
    X("_objc_retainAutoreleasedReturnValue", ilayer_objc_retainAutoreleasedReturnValue)                     \
    X("_objc_retainAutoreleaseReturnValue", ilayer_objc_retainAutoreleaseReturnValue)                       \
    X("_objc_unsafeClaimAutoreleasedReturnValue", ilayer_objc_unsafeClaimAutoreleasedReturnValue)           \
    X("_objc_storeStrong", ilayer_objc_storeStrong)                                                         \
    X("_objc_autoreleasePoolPush", ilayer_objc_autoreleasePoolPush)                                         \
    X("_objc_autoreleasePoolPop", ilayer_objc_autoreleasePoolPop)                                           \
    X("_objc_alloc", ilayer_objc_alloc)                                                                     \
    X("_objc_allocWithZone", ilayer_objc_allocWithZone)                                                     \
    X("_objc_alloc_init", ilayer_objc_alloc_init)                                                           \
    X("_objc_opt_new", ilayer_objc_opt_new)                                                                 \
    X("_objc_opt_class", ilayer_objc_opt_class)                                                             \
    X("_objc_opt_self", ilayer_objc_opt_self)                                                               \
    X("_objc_opt_isKindOfClass", ilayer_objc_opt_isKindOfClass)                                             \
    X("_objc_opt_respondsToSelector", ilayer_objc_opt_respondsToSelector)                                   \
    X("_objc_setProperty_atomic", ilayer_objc_setProperty_atomic)                                           \
    X("_objc_setProperty_nonatomic", ilayer_objc_setProperty_nonatomic)                                     \
    X("_objc_getProperty", ilayer_objc_getProperty)                                                         \
    X("_objc_allocateClassPair", ilayer_objc_allocateClassPair)                                             \
    X("_objc_registerClassPair", ilayer_objc_registerClassPair)                                             \
    X("_objc_disposeClassPair", ilayer_objc_disposeClassPair)                                               \
    X("_class_addMethod", ilayer_class_addMethod)                                                           \
    X("_class_replaceMethod", ilayer_class_replaceMethod)                                                   \
    X("_class_addIvar", ilayer_class_addIvar)                                                               \
    X("_class_getInstanceVariable", ilayer_class_getInstanceVariable)                                       \
    X("_ivar_getOffset", ilayer_ivar_getOffset)                                                             \
    X("_ivar_getName", ilayer_ivar_getName)                                                                 \
    X("_class_addProtocol", ilayer_class_addProtocol)                                                       \
    X("_class_conformsToProtocol", ilayer_class_conformsToProtocol)                                         \
    X("_objc_getProtocol", ilayer_objc_getProtocol)                                                         \
    X("_objc_lookUpClass", ilayer_objc_lookUpClass)                                                         \
    X("_class_getSuperclass", ilayer_class_getSuperclass)                                                   \
    X("_sel_getName", ilayer_sel_getName)                                                                   \
    X("_class_respondsToSelector", ilayer_class_respondsToSelector)                                         \
    X("_object_getClassName", ilayer_object_getClassName)                                                   \
    X("_objc_getClass", ilayer_objc_getClass)                                                               \
    X("_object_getClass", ilayer_object_getClass)                                                           \
    X("_sel_registerName", ilayer_sel_registerName)                                                         \
    X("_class_getName", ilayer_class_getName)

}  // namespace

void* ObjcShim::resolve(const std::string&, const std::string& symbol) {
    // Resolution is by symbol name; the library a binary names does not matter (libobjc,
    // Foundation, CoreFoundation and libSystem's blocks runtime are all served from here).
    initBuiltins();
    if (symbol == "__objc_empty_cache") return g_emptyCache;
    if (symbol == "__objc_empty_vtable") return g_emptyVtable;
    static const char kClassPrefix[] = "_OBJC_CLASS_$_";
    static const char kMetaPrefix[] = "_OBJC_METACLASS_$_";
    if (symbol.rfind(kClassPrefix, 0) == 0) {
        const std::string n = symbol.substr(sizeof(kClassPrefix) - 1);
        Class c = lookUpClass(n);
        return c ? c : detail::makeStubClass(n);
    }
    if (symbol.rfind(kMetaPrefix, 0) == 0) {
        const std::string n = symbol.substr(sizeof(kMetaPrefix) - 1);
        Class c = lookUpClass(n);
        if (!c) c = detail::makeStubClass(n);
        return c ? static_cast<void*>(c->isa) : nullptr;
    }
#define X(name, fn) \
    if (symbol == name) return reinterpret_cast<void*>(&fn);
    ILAYER_OBJC_EXPORTS(X)
#undef X
    {
        static const char kRel[] = "_objc_release_x", kRet[] = "_objc_retain_x";
        static void (*const rel[])() = {&ilayer_objc_release_x0,&ilayer_objc_release_x1,&ilayer_objc_release_x2,&ilayer_objc_release_x3,&ilayer_objc_release_x4,&ilayer_objc_release_x5,&ilayer_objc_release_x6,&ilayer_objc_release_x7,&ilayer_objc_release_x8,&ilayer_objc_release_x9,&ilayer_objc_release_x10,&ilayer_objc_release_x11,&ilayer_objc_release_x12,&ilayer_objc_release_x13,&ilayer_objc_release_x14,&ilayer_objc_release_x15,&ilayer_objc_release_x16,&ilayer_objc_release_x17,&ilayer_objc_release_x18,&ilayer_objc_release_x19,&ilayer_objc_release_x20,&ilayer_objc_release_x21,&ilayer_objc_release_x22,&ilayer_objc_release_x23,&ilayer_objc_release_x24,&ilayer_objc_release_x25,&ilayer_objc_release_x26,&ilayer_objc_release_x27,&ilayer_objc_release_x28};
        static void (*const ret[])() = {&ilayer_objc_retain_x0,&ilayer_objc_retain_x1,&ilayer_objc_retain_x2,&ilayer_objc_retain_x3,&ilayer_objc_retain_x4,&ilayer_objc_retain_x5,&ilayer_objc_retain_x6,&ilayer_objc_retain_x7,&ilayer_objc_retain_x8,&ilayer_objc_retain_x9,&ilayer_objc_retain_x10,&ilayer_objc_retain_x11,&ilayer_objc_retain_x12,&ilayer_objc_retain_x13,&ilayer_objc_retain_x14,&ilayer_objc_retain_x15,&ilayer_objc_retain_x16,&ilayer_objc_retain_x17,&ilayer_objc_retain_x18,&ilayer_objc_retain_x19,&ilayer_objc_retain_x20,&ilayer_objc_retain_x21,&ilayer_objc_retain_x22,&ilayer_objc_retain_x23,&ilayer_objc_retain_x24,&ilayer_objc_retain_x25,&ilayer_objc_retain_x26,&ilayer_objc_retain_x27,&ilayer_objc_retain_x28};
        for (int pass = 0; pass < 2; ++pass) {
            const char* pre = pass ? kRet : kRel;
            const size_t pl = std::strlen(pre);
            if (symbol.compare(0, pl, pre) == 0 && symbol.size() > pl) {
                const int n = std::atoi(symbol.c_str() + pl);
                if (n >= 0 && n < 29) return reinterpret_cast<void*>(pass ? ret[n] : rel[n]);
            }
        }
    }
    return detail::foundationResolve(symbol);
}

void* CompositeResolver::resolve(const std::string& library, const std::string& symbol) {
    for (auto* p : parts_)
        if (void* r = p->resolve(library, symbol)) return r;
    return nullptr;
}


namespace detail {

Class defineNativeClass(const char* name, Class super, uint32_t instanceSize) {
    // Only called from initFoundation(), i.e. from inside initBuiltins()'s call_once.
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    Class cls = new ObjcClass{};
    Class meta = new ObjcClass{};
    Class rootMeta = &g_nsobjectMeta;
    Class superMeta = super ? super->isa : &g_nsobject;
    *cls = {meta, super, g_emptyCache, 0, 0};
    *meta = {rootMeta, superMeta, g_emptyCache, 0, 0};
    auto mk = [&](Class c, bool isMeta, uint32_t size) {
        auto ci = std::make_unique<ClassInfo>();
        ci->cls = c;
        ci->name = name;
        ci->meta = isMeta;
        ci->instanceSize = size;
        ci->initialized = true;
        ci->loaded = true;
        st().classes[c] = std::move(ci);
    };
    mk(cls, false, instanceSize);
    mk(meta, true, sizeof(ObjcClass));
    st().byName[name] = cls;
    return cls;
}

void setLenientMessages(bool on) {
    if (on) {
        std::lock_guard<std::mutex> lk(g_lenientMu);
        g_lenientLog.clear();
        g_dynProps.clear();
    }
    g_lenientMsgs.store(on);
}
std::vector<std::string> lenientMessageLog() {
    std::lock_guard<std::mutex> lk(g_lenientMu);
    std::vector<std::string> out;
    for (const auto& e : g_lenientLog) out.push_back(e.first + " x" + std::to_string(e.second));
    return out;
}

Class makeStubClass(const std::string& name) {
    Class nso = lookUpClass("NSObject");
    if (!nso || name.empty()) return nullptr;
    static std::deque<std::string> names;  // class names must stay valid as long as the class
    const char* cname;
    {
        std::lock_guard<std::recursive_mutex> lk(st().mu);
        names.push_back(name);
        cname = names.back().c_str();
    }
    Class cls = defineNativeClass(cname, nso, 64);  // generous: stubs have no ivars of their own
    {
        std::lock_guard<std::recursive_mutex> lk(st().mu);
        infoOf(cls)->stub = true;
        infoOf(cls->isa)->stub = true;
        g_stubbedClasses.push_back(name);
    }
    return cls;
}
std::vector<std::string> stubbedClasses() {
    std::lock_guard<std::recursive_mutex> lk(st().mu);
    return g_stubbedClasses;
}

void addNativeMethod(Class cls, const char* name, void* fn) { addNative(cls, name, fn); }
void addNativeClassMethod(Class cls, const char* name, void* fn) { addNative(cls->isa, name, fn); }
void* allocInstance(Class cls) { return instanceOf(cls); }
void* retainObj(void* o) { return retainObject(o); }
void releaseObj(void* o) { releaseObject(o); }
void* autoreleaseObj(void* o) { return autoreleaseObject(o); }
void nsobjectDealloc(void* self) { nso_dealloc(self, nullptr); }
void* poolPush() { return ilayer_objc_autoreleasePoolPush(); }
void poolPop(void* token) { ilayer_objc_autoreleasePoolPop(token); }
IMP lookupForSendImp(void* self, SEL s) { return lookupForSend(self, s); }
bool isKindOf(void* obj, Class cls) { return obj && nso_isKindOfClass(obj, nullptr, cls); }

}  // namespace detail

}  // namespace ilayer::objc

// ------------------------------------------------------- message trampolines --
//
// objc_msgSend must call the target method with the caller's arguments untouched,
// so it is written in assembly: save the argument registers, ask the C++ lookup for
// the IMP, restore the registers and tail-jump. Floating point arguments (q0-q7)
// and the indirect result register (x8) are preserved.

#if defined(__aarch64__)

#define ILAYER_SAVE_ARGS \
    "stp x29, x30, [sp, #-16]!\n" \
    "mov x29, sp\n" \
    "sub sp, sp, #208\n" \
    "stp x0, x1, [sp, #0]\n" \
    "stp x2, x3, [sp, #16]\n" \
    "stp x4, x5, [sp, #32]\n" \
    "stp x6, x7, [sp, #48]\n" \
    "str x8, [sp, #64]\n" \
    "stp q0, q1, [sp, #80]\n" \
    "stp q2, q3, [sp, #112]\n" \
    "stp q4, q5, [sp, #144]\n" \
    "stp q6, q7, [sp, #176]\n"

#define ILAYER_RESTORE_ARGS \
    "ldp x0, x1, [sp, #0]\n" \
    "ldp x2, x3, [sp, #16]\n" \
    "ldp x4, x5, [sp, #32]\n" \
    "ldp x6, x7, [sp, #48]\n" \
    "ldr x8, [sp, #64]\n" \
    "ldp q0, q1, [sp, #80]\n" \
    "ldp q2, q3, [sp, #112]\n" \
    "ldp q4, q5, [sp, #144]\n" \
    "ldp q6, q7, [sp, #176]\n" \
    "add sp, sp, #208\n" \
    "ldp x29, x30, [sp], #16\n"

__asm__(
    ".text\n"
    ".p2align 4\n"
    ".globl ilayer_objc_msgSend\n"
    ".type ilayer_objc_msgSend, %function\n"
    "ilayer_objc_msgSend:\n"
    "cbz x0, 1f\n"
    ILAYER_SAVE_ARGS
    "bl ilayer_objc_lookup\n"
    "mov x17, x0\n"
    ILAYER_RESTORE_ARGS
    "br x17\n"
    "1:\n"  // nil receiver: return zero in every return register
    "mov x1, xzr\n"
    "movi v0.2d, #0\n"
    "movi v1.2d, #0\n"
    "movi v2.2d, #0\n"
    "movi v3.2d, #0\n"
    "ret\n"
    ".size ilayer_objc_msgSend, .-ilayer_objc_msgSend\n"

    ".p2align 4\n"
    ".globl ilayer_objc_msgSendSuper2\n"
    ".type ilayer_objc_msgSendSuper2, %function\n"
    "ilayer_objc_msgSendSuper2:\n"
    ILAYER_SAVE_ARGS
    "mov x2, #1\n"  // start the search above the class in the super struct
    "bl ilayer_objc_lookup_super\n"
    "mov x17, x0\n"
    ILAYER_RESTORE_ARGS
    "ldr x0, [x0]\n"  // receiver
    "br x17\n"
    ".size ilayer_objc_msgSendSuper2, .-ilayer_objc_msgSendSuper2\n"

    ".p2align 4\n"
    ".globl ilayer_objc_msgSendSuper\n"
    ".type ilayer_objc_msgSendSuper, %function\n"
    "ilayer_objc_msgSendSuper:\n"
    ILAYER_SAVE_ARGS
    "mov x2, #0\n"  // the struct already names the class to start at
    "bl ilayer_objc_lookup_super\n"
    "mov x17, x0\n"
    ILAYER_RESTORE_ARGS
    "ldr x0, [x0]\n"
    "br x17\n"
    ".size ilayer_objc_msgSendSuper, .-ilayer_objc_msgSendSuper\n");

#else  // not ARM64: the trampolines exist only so that the symbol table is complete

extern "C" {
void ilayer_objc_msgSend() { std::abort(); }
void ilayer_objc_msgSendSuper() { std::abort(); }
void ilayer_objc_msgSendSuper2() { std::abort(); }
}

#endif

#if defined(__aarch64__)
__asm__(
    ".text\n"
    ".irp r,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28\n"
    ".p2align 4\n"
    ".globl ilayer_objc_release_x\\r\n"
    "ilayer_objc_release_x\\r:\n"
    "stp x29, x30, [sp, #-16]!\n"
    "sub sp, sp, #288\n"
    "stp x0, x1, [sp, #0]\nstp x2, x3, [sp, #16]\nstp x4, x5, [sp, #32]\nstp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\nstp x10, x11, [sp, #80]\nstp x12, x13, [sp, #96]\nstp x14, x15, [sp, #112]\n"
    "stp x16, x17, [sp, #128]\n"
    "stp q0, q1, [sp, #144]\nstp q2, q3, [sp, #176]\nstp q4, q5, [sp, #208]\nstp q6, q7, [sp, #240]\n"
    "mov x0, x\\r\n"
    "bl ilayer_objc_release\n"
    "ldp x0, x1, [sp, #0]\nldp x2, x3, [sp, #16]\nldp x4, x5, [sp, #32]\nldp x6, x7, [sp, #48]\n"
    "ldp x8, x9, [sp, #64]\nldp x10, x11, [sp, #80]\nldp x12, x13, [sp, #96]\nldp x14, x15, [sp, #112]\n"
    "ldp x16, x17, [sp, #128]\n"
    "ldp q0, q1, [sp, #144]\nldp q2, q3, [sp, #176]\nldp q4, q5, [sp, #208]\nldp q6, q7, [sp, #240]\n"
    "add sp, sp, #288\n"
    "ldp x29, x30, [sp], #16\n"
    "ret\n"
    ".p2align 4\n"
    ".globl ilayer_objc_retain_x\\r\n"
    "ilayer_objc_retain_x\\r:\n"
    "stp x29, x30, [sp, #-16]!\n"
    "sub sp, sp, #288\n"
    "stp x0, x1, [sp, #0]\nstp x2, x3, [sp, #16]\nstp x4, x5, [sp, #32]\nstp x6, x7, [sp, #48]\n"
    "stp x8, x9, [sp, #64]\nstp x10, x11, [sp, #80]\nstp x12, x13, [sp, #96]\nstp x14, x15, [sp, #112]\n"
    "stp x16, x17, [sp, #128]\n"
    "stp q0, q1, [sp, #144]\nstp q2, q3, [sp, #176]\nstp q4, q5, [sp, #208]\nstp q6, q7, [sp, #240]\n"
    "mov x0, x\\r\n"
    "bl ilayer_objc_retain\n"
    "ldp x0, x1, [sp, #0]\nldp x2, x3, [sp, #16]\nldp x4, x5, [sp, #32]\nldp x6, x7, [sp, #48]\n"
    "ldp x8, x9, [sp, #64]\nldp x10, x11, [sp, #80]\nldp x12, x13, [sp, #96]\nldp x14, x15, [sp, #112]\n"
    "ldp x16, x17, [sp, #128]\n"
    "ldp q0, q1, [sp, #144]\nldp q2, q3, [sp, #176]\nldp q4, q5, [sp, #208]\nldp q6, q7, [sp, #240]\n"
    "add sp, sp, #288\n"
    "ldp x29, x30, [sp], #16\n"
    "ret\n"
    ".endr\n");
#else
extern "C" {
void ilayer_objc_release_x0() { std::abort(); }
void ilayer_objc_release_x1() { std::abort(); }
void ilayer_objc_release_x2() { std::abort(); }
void ilayer_objc_release_x3() { std::abort(); }
void ilayer_objc_release_x4() { std::abort(); }
void ilayer_objc_release_x5() { std::abort(); }
void ilayer_objc_release_x6() { std::abort(); }
void ilayer_objc_release_x7() { std::abort(); }
void ilayer_objc_release_x8() { std::abort(); }
void ilayer_objc_release_x9() { std::abort(); }
void ilayer_objc_release_x10() { std::abort(); }
void ilayer_objc_release_x11() { std::abort(); }
void ilayer_objc_release_x12() { std::abort(); }
void ilayer_objc_release_x13() { std::abort(); }
void ilayer_objc_release_x14() { std::abort(); }
void ilayer_objc_release_x15() { std::abort(); }
void ilayer_objc_release_x16() { std::abort(); }
void ilayer_objc_release_x17() { std::abort(); }
void ilayer_objc_release_x18() { std::abort(); }
void ilayer_objc_release_x19() { std::abort(); }
void ilayer_objc_release_x20() { std::abort(); }
void ilayer_objc_release_x21() { std::abort(); }
void ilayer_objc_release_x22() { std::abort(); }
void ilayer_objc_release_x23() { std::abort(); }
void ilayer_objc_release_x24() { std::abort(); }
void ilayer_objc_release_x25() { std::abort(); }
void ilayer_objc_release_x26() { std::abort(); }
void ilayer_objc_release_x27() { std::abort(); }
void ilayer_objc_release_x28() { std::abort(); }
void ilayer_objc_retain_x0() { std::abort(); }
void ilayer_objc_retain_x1() { std::abort(); }
void ilayer_objc_retain_x2() { std::abort(); }
void ilayer_objc_retain_x3() { std::abort(); }
void ilayer_objc_retain_x4() { std::abort(); }
void ilayer_objc_retain_x5() { std::abort(); }
void ilayer_objc_retain_x6() { std::abort(); }
void ilayer_objc_retain_x7() { std::abort(); }
void ilayer_objc_retain_x8() { std::abort(); }
void ilayer_objc_retain_x9() { std::abort(); }
void ilayer_objc_retain_x10() { std::abort(); }
void ilayer_objc_retain_x11() { std::abort(); }
void ilayer_objc_retain_x12() { std::abort(); }
void ilayer_objc_retain_x13() { std::abort(); }
void ilayer_objc_retain_x14() { std::abort(); }
void ilayer_objc_retain_x15() { std::abort(); }
void ilayer_objc_retain_x16() { std::abort(); }
void ilayer_objc_retain_x17() { std::abort(); }
void ilayer_objc_retain_x18() { std::abort(); }
void ilayer_objc_retain_x19() { std::abort(); }
void ilayer_objc_retain_x20() { std::abort(); }
void ilayer_objc_retain_x21() { std::abort(); }
void ilayer_objc_retain_x22() { std::abort(); }
void ilayer_objc_retain_x23() { std::abort(); }
void ilayer_objc_retain_x24() { std::abort(); }
void ilayer_objc_retain_x25() { std::abort(); }
void ilayer_objc_retain_x26() { std::abort(); }
void ilayer_objc_retain_x27() { std::abort(); }
void ilayer_objc_retain_x28() { std::abort(); }
}
#endif
namespace ilayer::objc::detail {
// Stores a retained object into the named ivar of a compiled class (searching up the superclass chain).
bool setIvarByName(void* obj, const std::string& name, void* value) {
    if (!obj) return false;
    for (Class c = *static_cast<Class*>(obj); c; c = c->superclass) {
        if (!c->bits) continue;  // native classes carry no ivar metadata
        const char* ro = reinterpret_cast<const char*>(c->bits & ~static_cast<uintptr_t>(7));
        const char* il = static_cast<const char*>(ptrAt(ro + 48));
        if (!il) continue;
        uint32_t entsize, count;
        std::memcpy(&entsize, il, 4);
        std::memcpy(&count, il + 4, 4);
        entsize &= ~3u;
        if (entsize < 32) continue;
        for (uint32_t i = 0; i < count; ++i) {
            const char* ent = il + 8 + static_cast<size_t>(i) * entsize;
            const int32_t* offp = static_cast<const int32_t*>(ptrAt(ent));
            const char* nm = static_cast<const char*>(ptrAt(ent + 8));
            if (!offp || !nm || name != nm) continue;
            void** slot = reinterpret_cast<void**>(static_cast<char*>(obj) + *offp);
            void* old = *slot;
            *slot = value ? retainObj(value) : nullptr;
            if (old) releaseObj(old);
            return true;
        }
    }
    return false;
}
}  // namespace ilayer::objc::detail
