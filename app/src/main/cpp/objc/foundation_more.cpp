// Foundation, part three: what third-party apps touch during launch. NSNotificationCenter (real),
// NSSet, NSMutableData, NSLock, NSFileManager (no real file system), CoreFoundation shims, and
// string constants for well-known framework keys.
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "objc_internal.h"
#include "../loader/vfs.h"

namespace ilayer::objc::detail {
namespace {

template <typename F>
void* P(F f) { return reinterpret_cast<void*>(f); }
SEL S(const char* n) { return registerSelector(n); }
template <typename R = void*, typename... A>
R send(void* o, const char* name, A... a) {
    SEL s = S(name);
    return reinterpret_cast<R (*)(void*, SEL, A...)>(lookupForSendImp(o, s))(o, s, a...);
}
void setObj(void** slot, void* v) {
    if (*slot == v) return;
    void* old = *slot;
    *slot = v ? retainObj(v) : nullptr;
    if (old) releaseObj(old);
}
void callBlock1(void* blk, void* a) {
    if (blk) reinterpret_cast<void (*)(void*, void*)>(*reinterpret_cast<void**>(static_cast<char*>(blk) + 16))(blk, a);
}

// ------------------------------------------------------------ notifications --

struct Note { Class isa; void* name; void* object; void* info; };
struct Observer { void* observer; SEL sel; void* name; void* object; void* block; void* token; };
struct Center { Class isa; };
struct Token { Class isa; };
Class gNote, gCenter, gToken, gSet, gData2, gLock, gFm;
std::vector<Observer> gObservers;

extern "C" {
void* nc_default(void* cls, SEL) {
    static void* c = nullptr;
    if (!c) c = allocInstance(static_cast<Class>(cls));
    return c;
}
void nc_add(void* self, SEL, void* obs, SEL sel, void* name, void* object) {
    Observer o{obs, sel, name ? retainObj(name) : nullptr, object, nullptr, nullptr};
    gObservers.push_back(o);
}
void* nc_addBlock(void* self, SEL, void* name, void* object, void* queue, void* blk) {
    void* token = allocInstance(gToken);
    Observer o{token, nullptr, name ? retainObj(name) : nullptr, object, blockRetain(blk), token};
    gObservers.push_back(o);
    return autoreleaseObj(token);
}
void nc_removeAll(void*, SEL, void* obs) {
    for (size_t i = 0; i < gObservers.size();) {
        if (gObservers[i].observer == obs) {
            if (gObservers[i].name) releaseObj(gObservers[i].name);
            if (gObservers[i].block) blockRelease(gObservers[i].block);
            gObservers.erase(gObservers.begin() + static_cast<long>(i));
        } else ++i;
    }
}
void nc_remove(void* self, SEL, void* obs, void* name, void* object) {
    for (size_t i = 0; i < gObservers.size();) {
        const Observer& o = gObservers[i];
        const bool nameOk = !name || (o.name && nsStringValue(o.name) == nsStringValue(name));
        if (o.observer == obs && nameOk && (!object || o.object == object)) {
            if (o.name) releaseObj(o.name);
            if (o.block) blockRelease(o.block);
            gObservers.erase(gObservers.begin() + static_cast<long>(i));
        } else ++i;
    }
}
void nc_post(void* self, SEL, void* note) {
    Note* n = static_cast<Note*>(note);
    const std::string name = n->name ? nsStringValue(n->name) : std::string();
    const std::vector<Observer> copy = gObservers;  // handlers may add/remove observers
    for (const Observer& o : copy) {
        if (o.name && nsStringValue(o.name) != name) continue;
        if (o.object && n->object && o.object != n->object) continue;
        if (o.block) callBlock1(o.block, note);
        else if (o.sel) {
            if (o.sel[std::strlen(o.sel) - 1] == ':') send(o.observer, o.sel, note);
            else send(o.observer, o.sel);
        }
    }
}
void* note_make(void* cls, SEL, void* name, void* object, void* info) {
    Note* n = static_cast<Note*>(allocInstance(static_cast<Class>(cls)));
    setObj(&n->name, name);
    n->object = object;
    setObj(&n->info, info);
    return autoreleaseObj(n);
}
void nc_postName(void* self, SEL, void* name, void* object) { nc_post(self, nullptr, note_make(gNote, nullptr, name, object, nullptr)); }
void nc_postNameInfo(void* self, SEL, void* name, void* object, void* info) { nc_post(self, nullptr, note_make(gNote, nullptr, name, object, info)); }
void* note_name(void* s, SEL) { return static_cast<Note*>(s)->name; }
void* note_object(void* s, SEL) { return static_cast<Note*>(s)->object; }
void* note_info(void* s, SEL) { return static_cast<Note*>(s)->info; }
void note_dealloc(void* s, SEL) {
    setObj(&static_cast<Note*>(s)->name, nullptr);
    setObj(&static_cast<Note*>(s)->info, nullptr);
    nsobjectDealloc(s);
}

// ------------------------------------------------------------------ NSSet --
struct Set { Class isa; void* arr; };
void* set_init(void* s, SEL) {
    Set* x = static_cast<Set*>(s);
    if (!x->arr) x->arr = send<void*>(send<void*>(lookUpClass("NSMutableArray"), "alloc"), "init");
    return s;
}
void* set_new(void* cls, SEL) { return autoreleaseObj(set_init(allocInstance(static_cast<Class>(cls)), nullptr)); }
void* set_withArray(void* cls, SEL, void* array) {
    void* s = set_new(cls, nullptr);
    const unsigned long n = array ? send<unsigned long>(array, "count") : 0;
    for (unsigned long i = 0; i < n; ++i) {
        void* o = send<void*>(array, "objectAtIndex:", i);
        if (!send<int>(static_cast<Set*>(s)->arr, "containsObject:", o)) send(static_cast<Set*>(s)->arr, "addObject:", o);
    }
    return s;
}
void* set_withObject(void* cls, SEL, void* o) {
    void* s = set_new(cls, nullptr);
    if (o) send(static_cast<Set*>(s)->arr, "addObject:", o);
    return s;
}
void set_add(void* s, SEL, void* o) {
    if (!o) return;
    set_init(s, nullptr);
    if (!send<int>(static_cast<Set*>(s)->arr, "containsObject:", o)) send(static_cast<Set*>(s)->arr, "addObject:", o);
}
void set_remove(void* s, SEL, void* o) { if (static_cast<Set*>(s)->arr && o) send(static_cast<Set*>(s)->arr, "removeObject:", o); }
void set_removeAll(void* s, SEL) { if (static_cast<Set*>(s)->arr) send(static_cast<Set*>(s)->arr, "removeAllObjects"); }
int set_contains(void* s, SEL, void* o) { return static_cast<Set*>(s)->arr && o && send<int>(static_cast<Set*>(s)->arr, "containsObject:", o); }
unsigned long set_count(void* s, SEL) { return static_cast<Set*>(s)->arr ? send<unsigned long>(static_cast<Set*>(s)->arr, "count") : 0; }
void* set_all(void* s, SEL) { set_init(s, nullptr); return static_cast<Set*>(s)->arr; }
void* set_any(void* s, SEL) { return set_count(s, nullptr) ? send<void*>(static_cast<Set*>(s)->arr, "objectAtIndex:", 0UL) : nullptr; }
unsigned long set_enum(void* s, SEL, void* state, void* objs, unsigned long n) {
    set_init(s, nullptr);
    return send<unsigned long>(static_cast<Set*>(s)->arr, "countByEnumeratingWithState:objects:count:", state, objs, n);
}
void set_dealloc(void* s, SEL) { setObj(&static_cast<Set*>(s)->arr, nullptr); nsobjectDealloc(s); }
}  // extern "C"

// ------------------------------------------------------------ misc classes --
struct Lock { Class isa; };
extern "C" {
void lock_noop(void*, SEL) {}
int lock_try(void*, SEL) { return 1; }

void* fm_default(void* cls, SEL) {
    static void* f = nullptr;
    if (!f) f = allocInstance(static_cast<Class>(cls));
    return f;
}
int fm_no(void*, SEL, void* path) { return path && loader::vfs::exists(nsStringValue(path).c_str()); }
int fm_existsDir(void*, SEL, void* path, uint8_t* isDir) {
    bool d = false;
    const bool e = path && loader::vfs::exists(nsStringValue(path).c_str(), &d);
    if (isDir) *isDir = d;
    return e;
}
int fm_rw(void*, SEL, void* path) { return path && loader::vfs::exists(nsStringValue(path).c_str()); }
int fm_createFile(void*, SEL, void* path, void* data, void*) {
    const std::string p = path ? nsStringValue(path) : "";
    const int fd = loader::vfs::open(p.c_str(), 1 | 0x200 | 0x400);
    if (fd < 0) return 0;
    if (data) loader::vfs::write(fd, send<const void*>(data, "bytes"), send<unsigned long>(data, "length"));
    loader::vfs::close(fd);
    return 1;
}
int fm_remove(void*, SEL, void* path, void*) { return path && loader::vfs::removeAll(nsStringValue(path).c_str()) == 0; }
int fm_createDir2(void*, SEL, void* path, uint32_t inter, void*, void*) {
    if (!path) return 0;
    const std::string p = nsStringValue(path);
    return (inter ? loader::vfs::mkdirs(p.c_str()) : loader::vfs::mkdir(p.c_str())) == 0 || loader::vfs::exists(p.c_str());
}
void* fm_list(void*, SEL, void* path, void*) {
    std::vector<void*> items;
    if (path) for (auto& n : loader::vfs::list(nsStringValue(path).c_str())) items.push_back(nsStringMake(n));
    return nsArrayMake(items);
}
int fm_yes2(void*, SEL, void*, void*) { return 1; }
int fm_createDir(void*, SEL, void*, uint32_t, void*, void*) { return 1; }
void* fm_emptyArray(void*, SEL, void*, void*) { return nsArrayMake({}); }
void* fm_urls(void*, SEL, long, unsigned long) { return nsArrayMake({}); }

// CoreData: no real store. Objects exist so that the Xcode template code ("if (![coordinator add...]) abort()") passes.
void* cd_self(void* self, SEL) { return self; }
void* cd_newClass(void* cls, SEL) { return allocInstance(static_cast<Class>(cls)); }
void* cd_emptyFetch(void*, SEL, void*, void*) { return nsArrayMake({}); }
int cd_yes(void*, SEL, void*) { return 1; }
int cd_no(void*, SEL) { return 0; }
void* cd_insert(void*, SEL, void*, void*) {
    Class c = lookUpClass("NSManagedObject");
    return c ? allocInstance(c) : nullptr;
}

void* ilayer_NSSearchPath(long dir, unsigned long, uint32_t) {
    const char* p = dir == 9 ? "/var/mobile/Documents" : dir == 5 ? "/var/mobile/Library" : dir == 13 ? "/var/mobile/Library/Caches" : "/var/mobile/Library";
    return nsArrayMake({nsStringMake(p)});
}
void* ilayer_NSHomeDirectory() { return nsStringMake("/var/mobile"); }
void* ilayer_NSHomeDirectoryForUser(void*) { return nsStringMake("/var/mobile"); }
void* ilayer_NSUserName() { return nsStringMake("mobile"); }
void* ilayer_NSTemporaryDirectory() { return nsStringMake("/tmp/"); }
void* ilayer_CFRetain(void* o) { return o ? retainObj(o) : nullptr; }
void ilayer_CFRelease(void* o) { if (o) releaseObj(o); }
void* ilayer_CFDictionaryCreate(void*, void** keys, void** values, long n, const void*, const void*) {
    void* d = send<void*>(send<void*>(lookUpClass("NSMutableDictionary"), "alloc"), "init");
    for (long i = 0; i < n && keys && values; ++i) send(d, "setObject:forKey:", values[i], keys[i]);
    return d;
}
void* ilayer_CFDictionaryCreateMutable(void*, long, const void*, const void*) {
    return send<void*>(send<void*>(lookUpClass("NSMutableDictionary"), "alloc"), "init");
}
void* ilayer_CFArrayCreate(void*, void** values, long n, const void*) {
    void* a = send<void*>(send<void*>(lookUpClass("NSMutableArray"), "alloc"), "init");
    for (long i = 0; i < n && values; ++i) send(a, "addObject:", values[i]);
    return a;
}
void* ilayer_CFArrayCreateMutable(void*, long, const void*) {
    return send<void*>(send<void*>(lookUpClass("NSMutableArray"), "alloc"), "init");
}
void ilayer_CFArrayAppendValue(void* a, void* v) { if (a) send(a, "addObject:", v); }
void* ilayer_CFDataCreate(void*, const void* bytes, long n) {
    return send<void*>(lookUpClass("NSData"), "dataWithBytes:length:", bytes, static_cast<unsigned long>(n));
}
void* ilayer_CFDictionaryGetValue(void* d, void* k) { return d ? send<void*>(d, "objectForKey:", k) : nullptr; }
void ilayer_CFDictionarySetValue(void* d, void* k, void* v) { if (d) send(d, "setObject:forKey:", v, k); }
void* ilayer_CFArrayGetValueAtIndex(void* a, long i) { return a ? send<void*>(a, "objectAtIndex:", static_cast<unsigned long>(i)) : nullptr; }
long ilayer_CFArrayGetCount(void* a) { return a ? send<long>(a, "count") : 0; }
}  // extern "C"

// Constants of well-known frameworks (NSString*): every name maps to a distinct string.
std::map<std::string, void**>& constSlots() {
    static std::map<std::string, void**> m;
    return m;
}
bool endsWith(const std::string& s, const char* suf) {
    const size_t n = std::strlen(suf);
    return s.size() > n && s.compare(s.size() - n, n, suf) == 0;
}

}  // namespace

// ---- NSString path helpers ----
std::string pathTrim(std::string t) {
    while (t.size() > 1 && t.back() == '/') t.pop_back();
    return t;
}
void* str_appendPath(void* self, SEL, void* comp) {
    const std::string a = nsStringValue(self), b = comp ? nsStringValue(comp) : std::string();
    if (b.empty()) return nsStringMake(a);
    if (a.empty()) return nsStringMake(b);
    return nsStringMake(a.back() == '/' ? a + b : a + "/" + b);
}
void* str_lastPath(void* self, SEL) {
    const std::string t = pathTrim(nsStringValue(self));
    const size_t i = t.rfind('/');
    return nsStringMake(i == std::string::npos || t.size() == 1 ? t : t.substr(i + 1));
}
void* str_delLastPath(void* self, SEL) {
    const std::string t = pathTrim(nsStringValue(self));
    const size_t i = t.rfind('/');
    if (i == std::string::npos) return nsStringMake("");
    return nsStringMake(i == 0 ? "/" : t.substr(0, i));
}
void* str_pathExt(void* self, SEL) {
    const std::string t = pathTrim(nsStringValue(self));
    const size_t sl = t.rfind('/'), dot = t.rfind('.');
    return nsStringMake(dot == std::string::npos || (sl != std::string::npos && dot < sl) ? "" : t.substr(dot + 1));
}
void* str_delPathExt(void* self, SEL) {
    const std::string t = nsStringValue(self);
    const size_t sl = t.rfind('/'), dot = t.rfind('.');
    return nsStringMake(dot == std::string::npos || (sl != std::string::npos && dot < sl) || dot == 0 ? t : t.substr(0, dot));
}
void* str_appendExt(void* self, SEL, void* ext) { return nsStringMake(nsStringValue(self) + "." + (ext ? nsStringValue(ext) : std::string())); }

void initFoundationMore() {
    {
        Class sc = lookUpClass("NSString");
        addNativeMethod(sc, "stringByAppendingPathComponent:", P(str_appendPath));
        addNativeMethod(sc, "lastPathComponent", P(str_lastPath));
        addNativeMethod(sc, "stringByDeletingLastPathComponent", P(str_delLastPath));
        addNativeMethod(sc, "pathExtension", P(str_pathExt));
        addNativeMethod(sc, "stringByDeletingPathExtension", P(str_delPathExt));
        addNativeMethod(sc, "stringByAppendingPathExtension:", P(str_appendExt));
    }
    Class nso = lookUpClass("NSObject");
    gNote = defineNativeClass("NSNotification", nso, sizeof(Note));
    addNativeClassMethod(gNote, "notificationWithName:object:", P(+[](void* c, SEL s, void* n, void* o) { return note_make(c, s, n, o, nullptr); }));
    addNativeClassMethod(gNote, "notificationWithName:object:userInfo:", P(note_make));
    addNativeMethod(gNote, "name", P(note_name));
    addNativeMethod(gNote, "object", P(note_object));
    addNativeMethod(gNote, "userInfo", P(note_info));
    addNativeMethod(gNote, "dealloc", P(note_dealloc));
    gToken = defineNativeClass("_NSNotificationToken", nso, sizeof(Token));
    gCenter = defineNativeClass("NSNotificationCenter", nso, sizeof(Center));
    addNativeClassMethod(gCenter, "defaultCenter", P(nc_default));
    addNativeMethod(gCenter, "addObserver:selector:name:object:", P(nc_add));
    addNativeMethod(gCenter, "addObserverForName:object:queue:usingBlock:", P(nc_addBlock));
    addNativeMethod(gCenter, "removeObserver:", P(nc_removeAll));
    addNativeMethod(gCenter, "removeObserver:name:object:", P(nc_remove));
    addNativeMethod(gCenter, "postNotification:", P(nc_post));
    addNativeMethod(gCenter, "postNotificationName:object:", P(nc_postName));
    addNativeMethod(gCenter, "postNotificationName:object:userInfo:", P(nc_postNameInfo));

    gSet = defineNativeClass("NSSet", nso, sizeof(Set));
    addNativeClassMethod(gSet, "set", P(set_new));
    addNativeClassMethod(gSet, "setWithArray:", P(set_withArray));
    addNativeClassMethod(gSet, "setWithObject:", P(set_withObject));
    addNativeMethod(gSet, "init", P(set_init));
    addNativeMethod(gSet, "count", P(set_count));
    addNativeMethod(gSet, "containsObject:", P(set_contains));
    addNativeMethod(gSet, "allObjects", P(set_all));
    addNativeMethod(gSet, "anyObject", P(set_any));
    addNativeMethod(gSet, "countByEnumeratingWithState:objects:count:", P(set_enum));
    addNativeMethod(gSet, "dealloc", P(set_dealloc));
    Class ms = defineNativeClass("NSMutableSet", gSet, sizeof(Set));
    addNativeClassMethod(ms, "set", P(set_new));
    addNativeClassMethod(ms, "setWithCapacity:", P(+[](void* c, SEL, unsigned long) { return set_new(c, nullptr); }));
    addNativeMethod(ms, "addObject:", P(set_add));
    addNativeMethod(ms, "removeObject:", P(set_remove));
    addNativeMethod(ms, "removeAllObjects", P(set_removeAll));

    for (const char* n : {"NSLock", "NSRecursiveLock"}) {
        Class l = defineNativeClass(n, nso, sizeof(Lock));
        addNativeMethod(l, "lock", P(lock_noop));
        addNativeMethod(l, "unlock", P(lock_noop));
        addNativeMethod(l, "tryLock", P(lock_try));
    }
    {
        Class mo = defineNativeClass("NSManagedObjectModel", nso, sizeof(Lock));
        addNativeClassMethod(mo, "mergedModelFromBundles:", P(cd_newClass));
        addNativeMethod(mo, "initWithContentsOfURL:", P(cd_self));
        Class co = defineNativeClass("NSPersistentStoreCoordinator", nso, sizeof(Lock));
        addNativeMethod(co, "initWithManagedObjectModel:", P(cd_self));
        addNativeMethod(co, "addPersistentStoreWithType:configuration:URL:options:error:", P(cd_self));
        Class cx = defineNativeClass("NSManagedObjectContext", nso, sizeof(Lock));
        addNativeMethod(cx, "init", P(cd_self));
        addNativeMethod(cx, "initWithConcurrencyType:", P(cd_self));
        addNativeMethod(cx, "save:", P(cd_yes));
        addNativeMethod(cx, "hasChanges", P(cd_no));
        addNativeMethod(cx, "executeFetchRequest:error:", P(cd_emptyFetch));
        Class fr = defineNativeClass("NSFetchRequest", nso, sizeof(Lock));
        addNativeMethod(fr, "initWithEntityName:", P(cd_self));
        addNativeClassMethod(fr, "fetchRequestWithEntityName:", P(+[](void* c, SEL, void*) { return allocInstance(static_cast<Class>(c)); }));
        Class ed = defineNativeClass("NSEntityDescription", nso, sizeof(Lock));
        addNativeClassMethod(ed, "insertNewObjectForEntityForName:inManagedObjectContext:", P(cd_insert));
        addNativeClassMethod(ed, "entityForName:inManagedObjectContext:", P(cd_insert));
        defineNativeClass("NSManagedObject", nso, sizeof(Lock));
    }
    {
        Class cx = lookUpClass("NSManagedObjectContext");
        addNativeMethod(cx, "setPersistentStoreCoordinator:", P(+[](void*, SEL, void*) {}));
        addNativeMethod(cx, "setMergePolicy:", P(+[](void*, SEL, void*) {}));
        Class fr = lookUpClass("NSFetchRequest");
        addNativeMethod(fr, "setEntity:", P(+[](void*, SEL, void*) {}));
        addNativeMethod(fr, "setAffectedStores:", P(+[](void*, SEL, void*) {}));
        addNativeMethod(fr, "setPredicate:", P(+[](void*, SEL, void*) {}));
        addNativeMethod(fr, "setSortDescriptors:", P(+[](void*, SEL, void*) {}));
        addNativeMethod(lookUpClass("NSPersistentStoreCoordinator"), "persistentStoreForURL:", P(cd_self));
        addNativeMethod(lookUpClass("NSManagedObject"), "initWithEntity:insertIntoManagedObjectContext:", P(cd_self));
        addNativeMethod(lookUpClass("NSArray"), "makeObjectsPerformSelector:", P(+[](void* self, SEL, SEL sel) {
            const unsigned long n = send<unsigned long>(self, "count");
            for (unsigned long i = 0; i < n; ++i) send(send<void*>(self, "objectAtIndex:", i), sel);
        }));
        addNativeMethod(ms, "addObjectsFromArray:", P(+[](void* self, SEL, void* arr) {
            if (!arr) return;
            const unsigned long n = send<unsigned long>(arr, "count");
            for (unsigned long i = 0; i < n; ++i) send(self, "addObject:", send<void*>(arr, "objectAtIndex:", i));
        }));
    }
    {
        ::setenv("HOME", "/var/mobile", 1);
        ::setenv("CFFIXED_USER_HOME", "/var/mobile", 1);
        ::setenv("TMPDIR", "/tmp/", 1);
        // NSProcessInfo
        Class pi = defineNativeClass("NSProcessInfo", nso, sizeof(Lock));
        addNativeClassMethod(pi, "processInfo", P(+[](void* c, SEL) { static void* p = nullptr; if (!p) p = allocInstance(static_cast<Class>(c)); return p; }));
        addNativeMethod(pi, "processName", P(+[](void*, SEL) { return nsStringMake("app"); }));
        addNativeMethod(pi, "hostName", P(+[](void*, SEL) { return nsStringMake("localhost"); }));
        addNativeMethod(pi, "globallyUniqueString", P(+[](void*, SEL) { return nsStringMake("00000000-0000-4000-8000-000000000000"); }));
        addNativeMethod(pi, "environment", P(+[](void*, SEL) { return send<void*>(lookUpClass("NSDictionary"), "dictionary"); }));
        addNativeMethod(pi, "arguments", P(+[](void*, SEL) { return nsArrayMake({}); }));
        addNativeMethod(pi, "activeProcessorCount", P(+[](void*, SEL) -> unsigned long { return 4; }));
        addNativeMethod(pi, "processorCount", P(+[](void*, SEL) -> unsigned long { return 8; }));
        addNativeMethod(pi, "physicalMemory", P(+[](void*, SEL) -> unsigned long long { return 8ull << 30; }));
        addNativeMethod(pi, "systemUptime", P(+[](void*, SEL) -> double { return 1000.0; }));
        addNativeMethod(pi, "isLowPowerModeEnabled", P(+[](void*, SEL) -> int { return 0; }));
        addNativeMethod(pi, "isOperatingSystemAtLeastVersion:", P(+[](void*, SEL, void*, void*, void*) -> int { return 1; }));
        for (const char* n : {"setProcessName:", "disableSuddenTermination", "enableSuddenTermination"}) addNativeMethod(pi, n, P(+[](void*, SEL, void*) {}));
        // NSUUID
        Class uu = defineNativeClass("NSUUID", nso, sizeof(Lock));
        addNativeMethod(uu, "UUIDString", P(+[](void*, SEL) { return nsStringMake("00000000-0000-4000-8000-000000000001"); }));
        addNativeClassMethod(uu, "UUID", P(+[](void* c, SEL) { return autoreleaseObj(allocInstance(static_cast<Class>(c))); }));
    }
    gFm = defineNativeClass("NSFileManager", nso, sizeof(Lock));
    addNativeClassMethod(gFm, "defaultManager", P(fm_default));
    addNativeMethod(gFm, "fileExistsAtPath:", P(fm_no));
    addNativeMethod(gFm, "createDirectoryAtPath:withIntermediateDirectories:attributes:error:", P(fm_createDir2));
    addNativeMethod(gFm, "fileExistsAtPath:isDirectory:", P(fm_existsDir));
    addNativeMethod(gFm, "isReadableFileAtPath:", P(fm_rw));
    addNativeMethod(gFm, "isWritableFileAtPath:", P(fm_rw));
    addNativeMethod(gFm, "createFileAtPath:contents:attributes:", P(fm_createFile));
    addNativeMethod(gFm, "removeItemAtPath:error:", P(fm_remove));
    addNativeMethod(gFm, "contentsOfDirectoryAtPath:error:", P(fm_list));
    addNativeMethod(gFm, "URLsForDirectory:inDomains:", P(fm_urls));
}

void* foundationMoreResolve(const std::string& s) {
    if (s == "_NSSearchPathForDirectoriesInDomains") return P(ilayer_NSSearchPath);
    if (s == "_NSHomeDirectory") return P(ilayer_NSHomeDirectory);
    if (s == "_NSHomeDirectoryForUser") return P(ilayer_NSHomeDirectoryForUser);
    if (s == "_NSUserName" || s == "_NSFullUserName") return P(ilayer_NSUserName);
    if (s == "_NSTemporaryDirectory") return P(ilayer_NSTemporaryDirectory);
    if (s == "_CFRetain") return P(ilayer_CFRetain);
    if (s == "_CFRelease") return P(ilayer_CFRelease);
    if (s == "_CTFontManagerRegisterFontsForURL" || s == "_CTFontManagerRegisterFontsForURLs" || s == "_CTFontManagerRegisterGraphicsFont" ||
        s == "_CTFontManagerUnregisterFontsForURL" || s == "_CTFontManagerUnregisterGraphicsFont" || s == "_CTFontManagerRegisterFontURLs")
        return P(+[](void*, int, void*) -> int { return 1; });  // "registered"
    if (s == "_CFDictionaryCreate") return P(ilayer_CFDictionaryCreate);
    if (s == "_CFDictionaryCreateMutable") return P(ilayer_CFDictionaryCreateMutable);
    if (s == "_CFArrayCreate") return P(ilayer_CFArrayCreate);
    if (s == "_CFArrayCreateMutable") return P(ilayer_CFArrayCreateMutable);
    if (s == "_CFArrayAppendValue") return P(ilayer_CFArrayAppendValue);
    if (s == "_CFDataCreate") return P(ilayer_CFDataCreate);
    if (s == "_CFDictionaryGetValue") return P(ilayer_CFDictionaryGetValue);
    if (s == "_CFDictionarySetValue") return P(ilayer_CFDictionarySetValue);
    if (s == "_CFArrayGetValueAtIndex") return P(ilayer_CFArrayGetValueAtIndex);
    if (s == "_CFArrayGetCount") return P(ilayer_CFArrayGetCount);
    if (s == "_UIScrollViewDecelerationRateNormal" || s == "_UIScrollViewDecelerationRateFast") {
        static double* slots[2] = {new double(0.998), new double(0.99)};
        return slots[s == "_UIScrollViewDecelerationRateFast"];
    }
    if (s == "_SecItemAdd" || s == "_SecItemUpdate" || s == "_SecItemDelete" || s == "_SecItemCopyMatching")
        return P(+[](void*, void*) -> int { return -25300; });  // errSecItemNotFound: an empty keychain
    if (s == "_SecCopyErrorMessageString") return P(+[](int, void*) { return nsStringMake("keychain unavailable"); });
    // string constants: NSFontAttributeName, UIApplicationWillResignActiveNotification, ...
    if (s.size() > 3 && s[0] == '_' && (std::isupper(static_cast<unsigned char>(s[1])) != 0) &&
        (endsWith(s, "Notification") || endsWith(s, "Key") || endsWith(s, "AttributeName") || endsWith(s, "Option") ||
         endsWith(s, "Options") || endsWith(s, "StoreType") || endsWith(s, "Category") || endsWith(s, "Mode") ||
         endsWith(s, "Name") || endsWith(s, "Domain") || endsWith(s, "Style") || endsWith(s, "URLString") ||
         s.rfind("_UIFontTextStyle", 0) == 0 || s.rfind("_kSec", 0) == 0 || s.rfind("_kCFProxy", 0) == 0 || s.rfind("_AVMediaType", 0) == 0 ||
         s.rfind("_AVMetadataObjectType", 0) == 0 || s.rfind("_AVLayerVideoGravity", 0) == 0 || s.rfind("_UIWindowSceneSessionRole", 0) == 0 ||
         s.rfind("_NSFile", 0) == 0 || s.rfind("_UN", 0) == 0)) {
        auto& m = constSlots();
        auto it = m.find(s);
        if (it == m.end()) {
            void** slot = new void*(retainObj(nsStringMake(s.substr(1))));
            it = m.emplace(s, slot).first;
        }
        return it->second;
    }
    return nullptr;
}

}  // namespace ilayer::objc::detail
