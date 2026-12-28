// More of Foundation, as far as system apps need it to start: NSBundle, NSURL, NSUserDefaults
// (in memory), NSDate, NSError, NSData, plus a few C functions. Deliberately small.
#include <chrono>
#include <cstdlib>
#include <cstring>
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
void* ret(void* o) { return autoreleaseObj(o); }

struct Bundle { Class isa; };
struct Url { Class isa; void* str; };
struct Defaults { Class isa; void* dict; };
struct Date { Class isa; double t; };  // seconds since 1970
struct Error { Class isa; void* domain; long code; void* info; };
struct Data { Class isa; uint8_t* bytes; unsigned long len; };

Class gBundle, gUrl, gDefaults, gDate, gError, gData;

extern "C" {
// NSBundle: there is no real bundle on disk, so lookups find nothing.
void* bundle_main(void* cls, SEL) {
    static void* b = nullptr;
    if (!b) b = allocInstance(static_cast<Class>(cls));
    return b;
}
void* bundle_nil(void*, SEL) { return nullptr; }
void* bundle_path(void*, SEL) { return nsStringMake("/Applications/App.app"); }
void* bundle_id(void*, SEL) { return nsStringMake("com.ilayer.app"); }
void* bundle_pathFor(void*, SEL, void*, void*) { return nullptr; }
void* bundle_objectForKey(void*, SEL, void*) { return nullptr; }
void* bundle_localized(void*, SEL, void* key, void* value, void*) { return value && !nsStringValue(value).empty() ? value : key; }

// NSURL
void* url_with(void* cls, SEL, void* s) {
    if (!s) return nullptr;
    Url* u = static_cast<Url*>(allocInstance(static_cast<Class>(cls)));
    setObj(&u->str, s);
    return ret(u);
}
void* url_file(void* cls, SEL, void* path) {
    if (!path) return nullptr;
    return url_with(cls, nullptr, nsStringMake("file://" + nsStringValue(path)));
}
void* url_abs(void* s, SEL) { return static_cast<Url*>(s)->str; }
void* url_scheme(void* s, SEL) {
    const std::string v = nsStringValue(static_cast<Url*>(s)->str);
    const size_t i = v.find("://");
    return i == std::string::npos ? nullptr : nsStringMake(v.substr(0, i));
}
void* url_host(void* s, SEL) {
    const std::string v = nsStringValue(static_cast<Url*>(s)->str);
    size_t i = v.find("://");
    if (i == std::string::npos) return nullptr;
    i += 3;
    const size_t e = v.find_first_of("/?#:", i);
    return nsStringMake(v.substr(i, e == std::string::npos ? std::string::npos : e - i));
}
void* url_path(void* s, SEL) {
    const std::string v = nsStringValue(static_cast<Url*>(s)->str);
    size_t i = v.find("://");
    i = i == std::string::npos ? 0 : i + 3;
    const size_t p = v.find('/', i);
    if (p == std::string::npos) return nsStringMake("");
    const size_t e = v.find_first_of("?#", p);
    return nsStringMake(v.substr(p, e == std::string::npos ? std::string::npos : e - p));
}
int url_isFile(void* s, SEL) { return nsStringValue(static_cast<Url*>(s)->str).rfind("file://", 0) == 0; }
void url_dealloc(void* s, SEL) { setObj(&static_cast<Url*>(s)->str, nullptr); nsobjectDealloc(s); }

// NSUserDefaults (memory only)
void* def_standard(void* cls, SEL) {
    static Defaults* d = nullptr;
    if (!d) {
        d = static_cast<Defaults*>(allocInstance(static_cast<Class>(cls)));
        d->dict = send<void*>(send<void*>(lookUpClass("NSMutableDictionary"), "alloc"), "init");
    }
    return d;
}
void* def_object(void* s, SEL, void* key) { return key ? send<void*>(static_cast<Defaults*>(s)->dict, "objectForKey:", key) : nullptr; }
void def_setObject(void* s, SEL, void* v, void* key) {
    if (!key) return;
    if (v) send(static_cast<Defaults*>(s)->dict, "setObject:forKey:", v, key);
    else send(static_cast<Defaults*>(s)->dict, "removeObjectForKey:", key);
}
void def_remove(void* s, SEL, void* key) { def_setObject(s, nullptr, nullptr, key); }
void* def_string(void* s, SEL, void* key) {
    void* o = def_object(s, nullptr, key);
    return o && nsIsString(o) ? o : nullptr;
}
int def_bool(void* s, SEL, void* key) {
    void* o = def_object(s, nullptr, key);
    return o ? send<int>(o, "boolValue") : 0;
}
long def_integer(void* s, SEL, void* key) {
    void* o = def_object(s, nullptr, key);
    return o ? send<long>(o, "integerValue") : 0;
}
double def_double(void* s, SEL, void* key) {
    void* o = def_object(s, nullptr, key);
    return o ? send<double>(o, "doubleValue") : 0;
}
void def_setBool(void* s, SEL, uint32_t v, void* key) { def_setObject(s, nullptr, send<void*>(lookUpClass("NSNumber"), "numberWithBool:", v & 0xff), key); }
void def_setInteger(void* s, SEL, long v, void* key) { def_setObject(s, nullptr, send<void*>(lookUpClass("NSNumber"), "numberWithInteger:", v), key); }
void def_setDouble(void* s, SEL, double v, void* key) { def_setObject(s, nullptr, send<void*>(lookUpClass("NSNumber"), "numberWithDouble:", v), key); }
int def_sync(void*, SEL) { return 1; }
void def_registerDefaults(void* s, SEL, void* dict) {
    // existing values win: only fill in keys that are missing (done lazily for brevity: set when absent)
    if (!dict) return;
    void* keys = send<void*>(dict, "allKeys");
    const unsigned long n = send<unsigned long>(keys, "count");
    for (unsigned long i = 0; i < n; ++i) {
        void* k = send<void*>(keys, "objectAtIndex:", i);
        if (!def_object(s, nullptr, k)) def_setObject(s, nullptr, send<void*>(dict, "objectForKey:", k), k);
    }
}

// NSDate
double nowSec() { return std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count(); }
void* date_now(void* cls, SEL) { Date* d = static_cast<Date*>(allocInstance(static_cast<Class>(cls))); d->t = nowSec(); return ret(d); }
void* date_since1970(void* cls, SEL, double t) { Date* d = static_cast<Date*>(allocInstance(static_cast<Class>(cls))); d->t = t; return ret(d); }
void* date_init(void* s, SEL) { static_cast<Date*>(s)->t = nowSec(); return s; }
double date_t1970(void* s, SEL) { return static_cast<Date*>(s)->t; }
double date_tRef(void* s, SEL) { return static_cast<Date*>(s)->t - 978307200.0; }
double date_sinceNow(void* s, SEL) { return static_cast<Date*>(s)->t - nowSec(); }
double date_since(void* s, SEL, void* o) { return static_cast<Date*>(s)->t - static_cast<Date*>(o)->t; }
void* date_addingInterval(void* s, SEL, double i) { return date_since1970(*static_cast<Class*>(s), nullptr, static_cast<Date*>(s)->t + i); }
long date_compare(void* s, SEL, void* o) {
    const double a = static_cast<Date*>(s)->t, b = static_cast<Date*>(o)->t;
    return a < b ? -1 : a > b ? 1 : 0;
}
double cf_absoluteTime() { return nowSec() - 978307200.0; }

// NSError
void* err_make(void* cls, SEL, void* domain, long code, void* info) {
    Error* e = static_cast<Error*>(allocInstance(static_cast<Class>(cls)));
    setObj(&e->domain, domain);
    e->code = code;
    setObj(&e->info, info);
    return ret(e);
}
void* err_domain(void* s, SEL) { return static_cast<Error*>(s)->domain; }
long err_code(void* s, SEL) { return static_cast<Error*>(s)->code; }
void* err_info(void* s, SEL) { return static_cast<Error*>(s)->info; }
void* err_desc(void* s, SEL) {
    Error* e = static_cast<Error*>(s);
    return nsStringMake("The operation couldn't be completed. (" + nsStringValue(e->domain) + " error " + std::to_string(e->code) + ".)");
}
void err_dealloc(void* s, SEL) {
    Error* e = static_cast<Error*>(s);
    setObj(&e->domain, nullptr);
    setObj(&e->info, nullptr);
    nsobjectDealloc(s);
}

// NSData
void* data_make(Class cls, const void* b, unsigned long n) {
    Data* d = static_cast<Data*>(allocInstance(cls));
    d->bytes = static_cast<uint8_t*>(std::malloc(n ? n : 1));
    if (b && n) std::memcpy(d->bytes, b, n);
    d->len = n;
    return d;
}
void* data_with(void* cls, SEL, const void* b, unsigned long n) { return ret(data_make(static_cast<Class>(cls), b, n)); }
void* data_data(void* cls, SEL) { return ret(data_make(static_cast<Class>(cls), nullptr, 0)); }
void* data_init(void* s, SEL) { return s; }
unsigned long data_length(void* s, SEL) { return static_cast<Data*>(s)->len; }
const void* data_bytes(void* s, SEL) { return static_cast<Data*>(s)->bytes; }
void data_dealloc(void* s, SEL) { std::free(static_cast<Data*>(s)->bytes); static_cast<Data*>(s)->bytes = nullptr; nsobjectDealloc(s); }

void data_append(void* s, SEL, void* o) {
    Data* d = static_cast<Data*>(s);
    if (!o) return;
    Data* e = static_cast<Data*>(o);
    d->bytes = static_cast<uint8_t*>(std::realloc(d->bytes, d->len + e->len + 1));
    if (e->len) std::memcpy(d->bytes + d->len, e->bytes, e->len);
    d->len += e->len;
}
void data_appendBytes(void* s, SEL, const void* b, unsigned long n) {
    Data* d = static_cast<Data*>(s);
    d->bytes = static_cast<uint8_t*>(std::realloc(d->bytes, d->len + n + 1));
    if (b && n) std::memcpy(d->bytes + d->len, b, n);
    d->len += n;
}
void data_setLength(void* s, SEL, unsigned long n) {
    Data* d = static_cast<Data*>(s);
    d->bytes = static_cast<uint8_t*>(std::realloc(d->bytes, n + 1));
    if (n > d->len) std::memset(d->bytes + d->len, 0, n - d->len);
    d->len = n;
}
void* data_initWithData(void* s, SEL, void* o) {
    if (o) data_appendBytes(s, nullptr, static_cast<Data*>(o)->bytes, static_cast<Data*>(o)->len);
    return s;
}
void* data_cls_withData(void* cls, SEL, void* o) {
    return ret(data_make(static_cast<Class>(cls), o ? static_cast<Data*>(o)->bytes : nullptr, o ? static_cast<Data*>(o)->len : 0));
}
void* data_fromFile(void* cls, SEL, void* path) {
    const std::string p = path ? nsStringValue(path) : "";
    const int fd = loader::vfs::open(p.c_str(), 0);
    if (fd < 0) return nullptr;
    std::string all;
    char buf[65536];
    for (long r; (r = loader::vfs::read(fd, buf, sizeof(buf))) > 0;) all.append(buf, static_cast<size_t>(r));
    loader::vfs::close(fd);
    return ret(data_make(static_cast<Class>(cls), all.data(), all.size()));
}
int data_writeToFile(void* s, SEL, void* path, uint32_t) {
    const std::string p = path ? nsStringValue(path) : "";
    const int fd = loader::vfs::open(p.c_str(), 1 | 0x200 | 0x400);
    if (fd < 0) return 0;
    Data* d = static_cast<Data*>(s);
    const long w = loader::vfs::write(fd, d->bytes, d->len);
    loader::vfs::close(fd);
    return w == static_cast<long>(d->len);
}
struct Rng { uint64_t location, length; };
void* data_subdata(void* s, SEL, Rng r) {
    Data* d = static_cast<Data*>(s);
    unsigned long a = r.location > d->len ? d->len : r.location;
    unsigned long n = r.length > d->len - a ? d->len - a : r.length;
    return ret(data_make(*reinterpret_cast<Class*>(s), d->bytes + a, n));
}

// C functions
void* ilayer_objc_retainAutorelease(void* o) { return o ? autoreleaseObj(retainObj(o)) : nullptr; }
int ilayer_setenv(const char* n, const char* v, int overwrite) { return n && v ? ::setenv(n, v, overwrite) : -1; }
}  // extern "C"

}  // namespace

void initFoundationExtra() {
    Class nso = lookUpClass("NSObject");
    gBundle = defineNativeClass("NSBundle", nso, sizeof(Bundle));
    addNativeClassMethod(gBundle, "mainBundle", P(bundle_main));
    addNativeClassMethod(gBundle, "bundleForClass:", P(bundle_main));
    for (const char* n : {"resourcePath", "infoDictionary", "executablePath", "bundleURL", "resourceURL"}) addNativeMethod(gBundle, n, P(bundle_nil));
    addNativeMethod(gBundle, "bundlePath", P(bundle_path));
    addNativeMethod(gBundle, "bundleIdentifier", P(bundle_id));
    addNativeMethod(gBundle, "pathForResource:ofType:", P(bundle_pathFor));
    addNativeMethod(gBundle, "objectForInfoDictionaryKey:", P(bundle_objectForKey));
    addNativeMethod(gBundle, "localizedStringForKey:value:table:", P(bundle_localized));

    gUrl = defineNativeClass("NSURL", nso, sizeof(Url));
    addNativeClassMethod(gUrl, "URLWithString:", P(url_with));
    addNativeClassMethod(gUrl, "fileURLWithPath:", P(url_file));
    addNativeMethod(gUrl, "absoluteString", P(url_abs));
    addNativeMethod(gUrl, "description", P(url_abs));
    addNativeMethod(gUrl, "scheme", P(url_scheme));
    addNativeMethod(gUrl, "host", P(url_host));
    addNativeMethod(gUrl, "path", P(url_path));
    addNativeMethod(gUrl, "isFileURL", P(url_isFile));
    addNativeMethod(gUrl, "dealloc", P(url_dealloc));

    gDefaults = defineNativeClass("NSUserDefaults", nso, sizeof(Defaults));
    addNativeClassMethod(gDefaults, "standardUserDefaults", P(def_standard));
    addNativeMethod(gDefaults, "objectForKey:", P(def_object));
    addNativeMethod(gDefaults, "setObject:forKey:", P(def_setObject));
    addNativeMethod(gDefaults, "removeObjectForKey:", P(def_remove));
    addNativeMethod(gDefaults, "stringForKey:", P(def_string));
    addNativeMethod(gDefaults, "boolForKey:", P(def_bool));
    addNativeMethod(gDefaults, "integerForKey:", P(def_integer));
    addNativeMethod(gDefaults, "doubleForKey:", P(def_double));
    addNativeMethod(gDefaults, "setBool:forKey:", P(def_setBool));
    addNativeMethod(gDefaults, "setInteger:forKey:", P(def_setInteger));
    addNativeMethod(gDefaults, "setDouble:forKey:", P(def_setDouble));
    addNativeMethod(gDefaults, "synchronize", P(def_sync));
    addNativeMethod(gDefaults, "registerDefaults:", P(def_registerDefaults));

    gDate = defineNativeClass("NSDate", nso, sizeof(Date));
    addNativeClassMethod(gDate, "date", P(date_now));
    addNativeClassMethod(gDate, "dateWithTimeIntervalSince1970:", P(date_since1970));
    addNativeMethod(gDate, "init", P(date_init));
    addNativeMethod(gDate, "timeIntervalSince1970", P(date_t1970));
    addNativeMethod(gDate, "timeIntervalSinceReferenceDate", P(date_tRef));
    addNativeMethod(gDate, "timeIntervalSinceNow", P(date_sinceNow));
    addNativeMethod(gDate, "timeIntervalSinceDate:", P(date_since));
    addNativeMethod(gDate, "dateByAddingTimeInterval:", P(date_addingInterval));
    addNativeMethod(gDate, "compare:", P(date_compare));

    gError = defineNativeClass("NSError", nso, sizeof(Error));
    addNativeClassMethod(gError, "errorWithDomain:code:userInfo:", P(err_make));
    addNativeMethod(gError, "domain", P(err_domain));
    addNativeMethod(gError, "code", P(err_code));
    addNativeMethod(gError, "userInfo", P(err_info));
    addNativeMethod(gError, "localizedDescription", P(err_desc));
    addNativeMethod(gError, "description", P(err_desc));
    addNativeMethod(gError, "dealloc", P(err_dealloc));

    gData = defineNativeClass("NSData", nso, sizeof(Data));
    addNativeClassMethod(gData, "dataWithBytes:length:", P(data_with));
    addNativeClassMethod(gData, "data", P(data_data));
    addNativeMethod(gData, "init", P(data_init));
    addNativeMethod(gData, "length", P(data_length));
    addNativeMethod(gData, "bytes", P(data_bytes));
    addNativeMethod(gData, "dealloc", P(data_dealloc));
    addNativeClassMethod(gData, "dataWithData:", P(data_cls_withData));
    addNativeClassMethod(gData, "dataWithContentsOfFile:", P(data_fromFile));
    addNativeClassMethod(gData, "dataWithContentsOfURL:", P(data_fromFile));
    addNativeMethod(gData, "initWithData:", P(data_initWithData));
    addNativeMethod(gData, "writeToFile:atomically:", P(data_writeToFile));
    addNativeMethod(gData, "subdataWithRange:", P(data_subdata));
    Class mdata = defineNativeClass("NSMutableData", gData, sizeof(Data));
    addNativeClassMethod(mdata, "data", P(data_data));
    addNativeClassMethod(mdata, "dataWithCapacity:", P(+[](void* c, SEL, unsigned long) { return data_data(c, nullptr); }));
    addNativeMethod(mdata, "appendData:", P(data_append));
    addNativeMethod(mdata, "appendBytes:length:", P(data_appendBytes));
    addNativeMethod(mdata, "setLength:", P(data_setLength));
}

void* foundationExtraResolve(const std::string& s) {
    if (s == "_objc_retainAutorelease") return P(ilayer_objc_retainAutorelease);
    if (s == "_setenv") return P(ilayer_setenv);
    if (s == "_CFAbsoluteTimeGetCurrent") return P(cf_absoluteTime);
    return nullptr;
}

}  // namespace ilayer::objc::detail
