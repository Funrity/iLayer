// Stage 5: a native subset of Foundation (NSString, NSNumber, NSArray, NSDictionary,
// their mutable variants, NSNull), NSLog, and the blocks runtime.
//
// Instances are plain structs whose first word is the isa pointer, so compiled code
// that reads constant strings (___CFConstantStringClassReference layout) works with
// the same representation. Variadic Darwin calls (NSLog, stringWithFormat:, ...) pass
// every variadic argument on the stack, so small assembly stubs hand a pointer to the
// stack arguments to the C++ implementations.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "../loader/runner.h"
#include "objc_internal.h"

namespace ilayer::objc::detail {
namespace {

// ------------------------------------------------------------------ helpers --

struct NSRange {
    unsigned long location;
    unsigned long length;
};
constexpr unsigned long kNotFound = 0x7fffffffffffffffUL;

SEL S(const char* n) { return registerSelector(n); }

void* msg0(void* self, const char* name) { return reinterpret_cast<void* (*)(void*, SEL)>(lookupForSendImp(self, S(name)))(self, S(name)); }

Class gNSString, gNSMutableString, gNSConstantString, gNSNumber, gNSArray, gNSMutableArray, gNSDictionary, gNSMutableDictionary, gNSNull;
void* gNull = nullptr;

// ---------------------------------------------------------------- NSString --

constexpr uint64_t kAsciiFlags = 0x7c8;
constexpr uint64_t kUtf16Flag = 0x10;
constexpr uint64_t kOwned = 0x80000000ull;

struct NSStr {
    Class isa;
    uint64_t flags;
    char* str;
    int64_t len;  // bytes (UTF-8 after normalize); UTF-16 units for an unnormalized UTF-16 literal
};

std::mutex gNormMu;

void appendUtf8(std::string& o, uint32_t cp) {
    if (cp < 0x80) o.push_back(static_cast<char>(cp));
    else if (cp < 0x800) { o.push_back(static_cast<char>(0xC0 | (cp >> 6))); o.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else if (cp < 0x10000) { o.push_back(static_cast<char>(0xE0 | (cp >> 12))); o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); o.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else { o.push_back(static_cast<char>(0xF0 | (cp >> 18))); o.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F))); o.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); o.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
}

std::string utf16ToUtf8(const char16_t* p, size_t n) {
    std::string o;
    for (size_t i = 0; i < n; ++i) {
        uint32_t c = p[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && p[i + 1] >= 0xDC00 && p[i + 1] < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (p[i + 1] - 0xDC00);
            ++i;
        }
        appendUtf8(o, c);
    }
    return o;
}

std::u16string utf8ToUtf16(const std::string& s) {
    std::u16string o;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        uint32_t cp = c;
        size_t n = 1;
        if (c >= 0xF0 && i + 3 < s.size() + 0) { cp = c & 7; n = 4; }
        else if (c >= 0xE0) { cp = c & 0xF; n = 3; }
        else if (c >= 0xC0) { cp = c & 0x1F; n = 2; }
        if (n > 1) {
            if (i + n > s.size()) { cp = 0xFFFD; n = 1; }
            else for (size_t k = 1; k < n; ++k) cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3F);
        }
        i += n;
        if (cp >= 0x10000) { cp -= 0x10000; o.push_back(static_cast<char16_t>(0xD800 + (cp >> 10))); o.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF))); }
        else o.push_back(static_cast<char16_t>(cp));
    }
    return o;
}

// Makes the string readable as UTF-8 (converts a UTF-16 constant in place, once).
void normalize(NSStr* s) {
    if (!(s->flags & kUtf16Flag)) return;
    std::lock_guard<std::mutex> lk(gNormMu);
    if (!(s->flags & kUtf16Flag)) return;
    const std::string u8 = utf16ToUtf8(reinterpret_cast<const char16_t*>(s->str), static_cast<size_t>(s->len));
    char* buf = static_cast<char*>(std::malloc(u8.size() + 1));
    std::memcpy(buf, u8.c_str(), u8.size() + 1);
    s->str = buf;
    s->len = static_cast<int64_t>(u8.size());
    s->flags = kAsciiFlags;  // never freed: constants outlive the image
}

std::string sv(void* o) {
    if (!o) return std::string();
    NSStr* s = static_cast<NSStr*>(o);
    normalize(s);
    return s->str ? std::string(s->str, static_cast<size_t>(s->len)) : std::string();
}

void setStr(NSStr* s, const std::string& v) {
    if (s->flags & kOwned) std::free(s->str);
    s->str = static_cast<char*>(std::malloc(v.size() + 1));
    std::memcpy(s->str, v.c_str(), v.size() + 1);
    s->len = static_cast<int64_t>(v.size());
    s->flags = kAsciiFlags | kOwned;
}

NSStr* newStr(Class cls, const std::string& v) {  // +1
    NSStr* s = static_cast<NSStr*>(allocInstance(cls));
    setStr(s, v);
    return s;
}
void* ret(void* o) { return autoreleaseObj(o); }
void* retStr(const std::string& v) { return ret(newStr(gNSString, v)); }

bool isStr(void* o) { return o && isKindOf(o, gNSString); }

std::string descOf(void* o);

unsigned long hashBytes(const std::string& b) {
    unsigned long h = 1469598103934665603ul;
    for (unsigned char c : b) { h ^= c; h *= 1099511628211ul; }
    return h;
}

// --------------------------------------------------------------- formatting --

std::string fmtDouble(double d) {
    if (std::isnan(d)) return "nan";
    if (std::isinf(d)) return d < 0 ? "-inf" : "inf";
    char b[64];
    for (int p = 1; p <= 17; ++p) {
        std::snprintf(b, sizeof(b), "%.*g", p, d);
        if (std::strtod(b, nullptr) == d) break;
    }
    return b;
}

}  // namespace

std::string formatWithArgs(const char* fmt, const uint64_t* args) {
    std::string out;
    size_t ai = 0;
    auto next = [&]() -> uint64_t { return args ? args[ai++] : 0; };
    for (const char* p = fmt; p && *p; ++p) {
        if (*p != '%') { out.push_back(*p); continue; }
        ++p;
        if (*p == '%') { out.push_back('%'); continue; }
        std::string spec = "%";
        while (*p && std::strchr("-+ #0", *p)) spec.push_back(*p++);
        if (*p == '*') { spec += std::to_string(static_cast<int>(next())); ++p; }
        else while (*p >= '0' && *p <= '9') spec.push_back(*p++);
        if (*p == '.') {
            spec.push_back(*p++);
            if (*p == '*') { spec += std::to_string(static_cast<int>(next())); ++p; }
            else while (*p >= '0' && *p <= '9') spec.push_back(*p++);
        }
        int lng = 0;  // 0 int, 1 long, 2 long long, -1 short, -2 char
        while (*p && std::strchr("hlqzjtL", *p)) {
            if (*p == 'h') lng = lng == -1 ? -2 : -1;
            else if (*p == 'l') lng = lng >= 1 ? 2 : 1;
            else lng = 2;  // q z j t L: 64-bit
            ++p;
        }
        const char conv = *p;
        if (!conv) break;
        char buf[512];
        switch (conv) {
            case '@': {
                const std::string d = descOf(reinterpret_cast<void*>(next()));
                spec += "s";
                std::snprintf(buf, sizeof(buf), spec.c_str(), d.c_str());
                out += d.size() + 1 > sizeof(buf) && spec == "%s" ? d : std::string(buf);
                break;
            }
            case 'd': case 'i': {
                const uint64_t v = next();
                spec += "lld";
                const long long x = lng == 0 ? static_cast<int>(v) : lng == -1 ? static_cast<short>(v) : lng == -2 ? static_cast<signed char>(v) : static_cast<long long>(v);
                std::snprintf(buf, sizeof(buf), spec.c_str(), x);
                out += buf;
                break;
            }
            case 'u': case 'x': case 'X': case 'o': {
                const uint64_t v = next();
                spec += "ll";
                spec.push_back(conv);
                const unsigned long long x = lng == 0 ? static_cast<uint32_t>(v) : lng == -1 ? static_cast<uint16_t>(v) : lng == -2 ? static_cast<uint8_t>(v) : v;
                std::snprintf(buf, sizeof(buf), spec.c_str(), x);
                out += buf;
                break;
            }
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                const uint64_t v = next();
                double d;
                std::memcpy(&d, &v, 8);
                spec.push_back(conv);
                std::snprintf(buf, sizeof(buf), spec.c_str(), d);
                out += buf;
                break;
            }
            case 'c': {
                const uint64_t v = next();
                spec += "c";
                std::snprintf(buf, sizeof(buf), spec.c_str(), static_cast<int>(v));
                out += buf;
                break;
            }
            case 's': {
                const char* s = reinterpret_cast<const char*>(next());
                if (!s) s = "(null)";
                spec += "s";
                const int n = std::snprintf(buf, sizeof(buf), spec.c_str(), s);
                if (n >= static_cast<int>(sizeof(buf))) out += s; else out += buf;
                break;
            }
            case 'p': {
                spec += "p";
                std::snprintf(buf, sizeof(buf), spec.c_str(), reinterpret_cast<void*>(next()));
                out += buf;
                break;
            }
            default:  // unknown conversion: keep it visible
                out += spec;
                out.push_back(conv);
        }
    }
    return out;
}

namespace {

std::string fmtStr(void* fmtObj, const uint64_t* va) { return formatWithArgs(sv(fmtObj).c_str(), va); }

// --------------------------------------------------------------- NSNumber --

struct NSNum {
    Class isa;
    uint64_t kind;  // 0 signed int, 1 unsigned, 2 double, 3 bool
    union { int64_t i; uint64_t u; double d; } v;
};

NSNum* newNum(uint64_t kind) {
    NSNum* n = static_cast<NSNum*>(allocInstance(gNSNumber));
    n->kind = kind;
    return n;
}
void* numI(int64_t x) { NSNum* n = newNum(0); n->v.i = x; return ret(n); }
void* numU(uint64_t x) { NSNum* n = newNum(1); n->v.u = x; return ret(n); }
void* numD(double x) { NSNum* n = newNum(2); n->v.d = x; return ret(n); }
void* numB(bool x) { NSNum* n = newNum(3); n->v.i = x ? 1 : 0; return ret(n); }

double numAsD(const NSNum* n) { return n->kind == 2 ? n->v.d : n->kind == 1 ? static_cast<double>(n->v.u) : static_cast<double>(n->v.i); }
int64_t numAsI(const NSNum* n) { return n->kind == 2 ? static_cast<int64_t>(n->v.d) : static_cast<int64_t>(n->v.i); }

std::string numDesc(const NSNum* n) {
    switch (n->kind) {
        case 0: case 3: return std::to_string(n->v.i);
        case 1: return std::to_string(n->v.u);
        default: return fmtDouble(n->v.d);
    }
}

extern "C" {
void* num_withInt(void*, SEL, int x) { return numI(x); }
void* num_withLong(void*, SEL, long x) { return numI(x); }
void* num_withLongLong(void*, SEL, long long x) { return numI(x); }
void* num_withUInt(void*, SEL, unsigned x) { return numU(x); }
void* num_withULong(void*, SEL, unsigned long x) { return numU(x); }
void* num_withULongLong(void*, SEL, unsigned long long x) { return numU(x); }
void* num_withDouble(void*, SEL, double x) { return numD(x); }
void* num_withFloat(void*, SEL, float x) { return numD(x); }
void* num_withBool(void*, SEL, int x) { return numB((x & 0xff) != 0); }
int num_intValue(void* s, SEL) { return static_cast<int>(numAsI(static_cast<NSNum*>(s))); }
long num_longValue(void* s, SEL) { return numAsI(static_cast<NSNum*>(s)); }
long long num_longLongValue(void* s, SEL) { return numAsI(static_cast<NSNum*>(s)); }
unsigned long num_uLongValue(void* s, SEL) { return static_cast<unsigned long>(numAsI(static_cast<NSNum*>(s))); }
double num_doubleValue(void* s, SEL) { return numAsD(static_cast<NSNum*>(s)); }
float num_floatValue(void* s, SEL) { return static_cast<float>(numAsD(static_cast<NSNum*>(s))); }
int num_boolValue(void* s, SEL) { const NSNum* n = static_cast<NSNum*>(s); return n->kind == 2 ? n->v.d != 0 : n->v.i != 0; }
void* num_description(void* s, SEL) { return retStr(numDesc(static_cast<NSNum*>(s))); }
long num_compare(void* a, SEL, void* b) {
    if (!b) return 1;
    const double x = numAsD(static_cast<NSNum*>(a)), y = numAsD(static_cast<NSNum*>(b));
    return x < y ? -1 : x > y ? 1 : 0;
}
int num_isEqualToNumber(void* a, SEL, void* b) {
    return b && isKindOf(b, gNSNumber) && num_compare(a, nullptr, b) == 0;
}
int num_isEqual(void* a, SEL, void* b) { return a == b || num_isEqualToNumber(a, nullptr, b); }
unsigned long num_hash(void* s, SEL) {
    const NSNum* n = static_cast<NSNum*>(s);
    const double d = numAsD(n);
    uint64_t bits;
    std::memcpy(&bits, &d, 8);
    return bits * 0x9E3779B97F4A7C15ull;
}
}  // extern "C"

// ------------------------------------------------------------- NSString API --

extern "C" {

void* str_description(void* s, SEL) { return s; }
unsigned long str_length(void* s, SEL) {
    NSStr* st = static_cast<NSStr*>(s);
    normalize(st);
    bool ascii = true;
    for (int64_t i = 0; i < st->len; ++i) if (static_cast<unsigned char>(st->str[i]) >= 0x80) { ascii = false; break; }
    return ascii ? static_cast<unsigned long>(st->len) : utf8ToUtf16(sv(s)).size();
}
const char* str_UTF8String(void* s, SEL) { NSStr* st = static_cast<NSStr*>(s); normalize(st); return st->str ? st->str : ""; }
int str_isEqualToString(void* a, SEL, void* b) { return b && isStr(b) && sv(a) == sv(b); }
int str_isEqual(void* a, SEL, void* b) { return a == b || str_isEqualToString(a, nullptr, b); }
unsigned long str_hash(void* s, SEL) { return hashBytes(sv(s)); }
void* str_copy(void* s, SEL) {
    if (!isKindOf(s, gNSMutableString)) return retainObj(s);
    return newStr(gNSString, sv(s));
}
void* str_mutableCopy(void* s, SEL) { return newStr(gNSMutableString, sv(s)); }
void* str_append(void* s, SEL, void* o) { return retStr(sv(s) + sv(o)); }

std::string sub(void* s, unsigned long from, unsigned long len) {
    const std::u16string u = utf8ToUtf16(sv(s));
    if (from > u.size()) from = u.size();
    if (len > u.size() - from) len = u.size() - from;
    return utf16ToUtf8(u.data() + from, len);
}
void* str_substringToIndex(void* s, SEL, unsigned long i) { return retStr(sub(s, 0, i)); }
void* str_substringFromIndex(void* s, SEL, unsigned long i) { return retStr(sub(s, i, ~0ul)); }
void* str_substringWithRange(void* s, SEL, NSRange r) { return retStr(sub(s, r.location, r.length)); }
int str_hasPrefix(void* s, SEL, void* p) { const std::string a = sv(s), b = sv(p); return a.compare(0, b.size(), b) == 0 && a.size() >= b.size(); }
int str_hasSuffix(void* s, SEL, void* p) { const std::string a = sv(s), b = sv(p); return a.size() >= b.size() && a.compare(a.size() - b.size(), b.size(), b) == 0; }
NSRange str_rangeOfString(void* s, SEL, void* o) {
    const std::string a = sv(s), b = sv(o);
    const size_t pos = a.find(b);
    if (pos == std::string::npos) return {kNotFound, 0};
    return {utf8ToUtf16(a.substr(0, pos)).size(), utf8ToUtf16(b).size()};
}
int str_containsString(void* s, SEL, void* o) { return sv(s).find(sv(o)) != std::string::npos; }
unsigned short str_characterAtIndex(void* s, SEL, unsigned long i) {
    const std::u16string u = utf8ToUtf16(sv(s));
    if (i >= u.size()) loader::guestFatal("NSString characterAtIndex: index out of range");
    return u[i];
}
int str_intValue(void* s, SEL) { return static_cast<int>(std::strtol(sv(s).c_str(), nullptr, 10)); }
long str_integerValue(void* s, SEL) { return std::strtol(sv(s).c_str(), nullptr, 10); }
long long str_longLongValue(void* s, SEL) { return std::strtoll(sv(s).c_str(), nullptr, 10); }
double str_doubleValue(void* s, SEL) { return std::strtod(sv(s).c_str(), nullptr); }
float str_floatValue(void* s, SEL) { return static_cast<float>(std::strtod(sv(s).c_str(), nullptr)); }
int str_boolValue(void* s, SEL) {
    const std::string a = sv(s);
    size_t i = 0;
    while (i < a.size() && (a[i] == ' ' || a[i] == '\t' || a[i] == '\n')) ++i;
    if (i < a.size() && (a[i] == '-' || a[i] == '+')) ++i;
    while (i < a.size() && a[i] == '0') ++i;
    return i < a.size() && (a[i] == 'Y' || a[i] == 'y' || a[i] == 'T' || a[i] == 't' || (a[i] >= '1' && a[i] <= '9'));
}
long str_compare(void* a, SEL, void* b) {
    const int c = sv(a).compare(sv(b));
    return c < 0 ? -1 : c > 0 ? 1 : 0;
}
void* str_upper(void* s, SEL) { std::string a = sv(s); for (char& c : a) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 32); return retStr(a); }
void* str_lower(void* s, SEL) { std::string a = sv(s); for (char& c : a) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32); return retStr(a); }
void* str_replace(void* s, SEL, void* from, void* to) {
    std::string a = sv(s);
    const std::string f = sv(from), t = sv(to);
    if (f.empty()) return retStr(a);
    std::string o;
    size_t pos = 0;
    for (size_t i; (i = a.find(f, pos)) != std::string::npos; pos = i + f.size()) { o += a.substr(pos, i - pos); o += t; }
    o += a.substr(pos);
    return retStr(o);
}
void* arrFromVector(const std::vector<void*>& v);
void* str_components(void* s, SEL, void* sep) {
    const std::string a = sv(s), d = sv(sep);
    std::vector<void*> parts;
    if (d.empty()) parts.push_back(retStr(a));
    else {
        size_t pos = 0;
        for (size_t i; (i = a.find(d, pos)) != std::string::npos; pos = i + d.size()) parts.push_back(retStr(a.substr(pos, i - pos)));
        parts.push_back(retStr(a.substr(pos)));
    }
    return arrFromVector(parts);
}

// class-side constructors and initializers
void* str_cls_string(void* cls, SEL) { return ret(newStr(static_cast<Class>(cls), "")); }
void* str_cls_withString(void* cls, SEL, void* o) { return ret(newStr(static_cast<Class>(cls), sv(o))); }
void* str_cls_withUTF8(void* cls, SEL, const char* c) { return ret(newStr(static_cast<Class>(cls), c ? c : "")); }
void* str_cls_withCapacity(void* cls, SEL, unsigned long) { return ret(newStr(static_cast<Class>(cls), "")); }
void* str_init(void* s, SEL) { setStr(static_cast<NSStr*>(s), ""); return s; }
void* str_initWithString(void* s, SEL, void* o) { setStr(static_cast<NSStr*>(s), sv(o)); return s; }
void* str_initWithUTF8(void* s, SEL, const char* c) { setStr(static_cast<NSStr*>(s), c ? c : ""); return s; }
void* str_initWithCapacity(void* s, SEL, unsigned long) { setStr(static_cast<NSStr*>(s), ""); return s; }
void* str_cls_withFormat_impl(void* cls, SEL, void* fmt, const uint64_t* va) { return ret(newStr(static_cast<Class>(cls), fmtStr(fmt, va))); }
void* str_initWithFormat_impl(void* s, SEL, void* fmt, const uint64_t* va) { setStr(static_cast<NSStr*>(s), fmtStr(fmt, va)); return s; }
void* str_appendFormat_impl(void* s, SEL, void* fmt, const uint64_t* va) {
    NSStr* st = static_cast<NSStr*>(s);
    setStr(st, sv(s) + fmtStr(fmt, va));
    return nullptr;
}
void str_appendString(void* s, SEL, void* o) { setStr(static_cast<NSStr*>(s), sv(s) + sv(o)); }
static size_t clampOff(const std::string& t, uint64_t v) { return v > t.size() ? t.size() : static_cast<size_t>(v); }
void str_deleteChars(void* s, SEL, NSRange r) {
    std::string t = sv(s);
    size_t a = clampOff(t, r.location), n = clampOff(t, r.length);
    if (a + n > t.size()) n = t.size() - a;
    t.erase(a, n);
    setStr(static_cast<NSStr*>(s), t);
}
void str_insertString(void* s, SEL, void* o, unsigned long at) {
    std::string t = sv(s);
    t.insert(clampOff(t, at), sv(o));
    setStr(static_cast<NSStr*>(s), t);
}
void str_replaceChars(void* s, SEL, NSRange r, void* o) {
    std::string t = sv(s);
    size_t a = clampOff(t, r.location), n = clampOff(t, r.length);
    if (a + n > t.size()) n = t.size() - a;
    t.replace(a, n, sv(o));
    setStr(static_cast<NSStr*>(s), t);
}
void str_setString(void* s, SEL, void* o) { setStr(static_cast<NSStr*>(s), sv(o)); }
void str_dealloc(void* s, SEL) {
    NSStr* st = static_cast<NSStr*>(s);
    if (st->flags & kOwned) std::free(st->str);
    st->str = nullptr;
    nsobjectDealloc(s);
}

}  // extern "C"

// -------------------------------------------------------------- collections --

struct NSArr {
    Class isa;
    void** items;
    uint64_t count;
    uint64_t cap;
    unsigned long mutations;
};

void arrReserve(NSArr* a, uint64_t n) {
    if (n <= a->cap) return;
    uint64_t c = a->cap ? a->cap * 2 : 8;
    while (c < n) c *= 2;
    a->items = static_cast<void**>(std::realloc(a->items, c * sizeof(void*)));
    a->cap = c;
}
void arrPush(NSArr* a, void* o) {
    arrReserve(a, a->count + 1);
    a->items[a->count++] = retainObj(o);
    ++a->mutations;
}
void checkIndex(NSArr* a, unsigned long i, bool allowEnd = false) {
    if (i > a->count || (!allowEnd && i == a->count)) {
        loader::guestFatal("NSArray index " + std::to_string(i) + " beyond bounds for count " + std::to_string(a->count));
    }
}
bool eq(void* a, void* b) {
    if (a == b) return true;
    if (!a || !b) return false;
    return reinterpret_cast<int (*)(void*, SEL, void*)>(lookupForSendImp(a, S("isEqual:")))(a, S("isEqual:"), b) != 0;
}
unsigned long hashOf(void* o) { return o ? reinterpret_cast<unsigned long (*)(void*, SEL)>(lookupForSendImp(o, S("hash")))(o, S("hash")) : 0; }

NSArr* newArr(Class cls) { return static_cast<NSArr*>(allocInstance(cls)); }

extern "C" {
void* arrFromVector(const std::vector<void*>& v) {
    NSArr* a = newArr(gNSArray);
    for (void* o : v) arrPush(a, o);
    return ret(a);
}
}

extern "C" {

unsigned long arr_count(void* s, SEL) { return static_cast<NSArr*>(s)->count; }
void* arr_objectAtIndex(void* s, SEL, unsigned long i) { NSArr* a = static_cast<NSArr*>(s); checkIndex(a, i); return a->items[i]; }
void* arr_firstObject(void* s, SEL) { NSArr* a = static_cast<NSArr*>(s); return a->count ? a->items[0] : nullptr; }
void* arr_lastObject(void* s, SEL) { NSArr* a = static_cast<NSArr*>(s); return a->count ? a->items[a->count - 1] : nullptr; }
unsigned long arr_indexOfObject(void* s, SEL, void* o) {
    NSArr* a = static_cast<NSArr*>(s);
    for (uint64_t i = 0; i < a->count; ++i) if (eq(a->items[i], o)) return i;
    return kNotFound;
}
int arr_containsObject(void* s, SEL, void* o) { return arr_indexOfObject(s, nullptr, o) != kNotFound; }
void* arr_cls_array(void* cls, SEL) { return ret(newArr(static_cast<Class>(cls))); }
void* arr_cls_withObjectsCount(void* cls, SEL, void** objs, unsigned long n) {
    NSArr* a = newArr(static_cast<Class>(cls));
    for (unsigned long i = 0; i < n; ++i) {
        if (!objs[i]) loader::guestFatal("NSArray: attempt to insert nil object at index " + std::to_string(i));
        arrPush(a, objs[i]);
    }
    return ret(a);
}
void* arr_cls_withObject(void* cls, SEL, void* o) { return arr_cls_withObjectsCount(cls, nullptr, &o, o ? 1 : 0); }
void* arr_cls_withArray(void* cls, SEL, void* other) {
    NSArr* src = static_cast<NSArr*>(other);
    NSArr* a = newArr(static_cast<Class>(cls));
    for (uint64_t i = 0; i < src->count; ++i) arrPush(a, src->items[i]);
    return ret(a);
}
void* arr_cls_withCapacity(void* cls, SEL, unsigned long) { return ret(newArr(static_cast<Class>(cls))); }
void* arr_cls_withObjects_impl(void* cls, SEL, void* first, const uint64_t* va) {
    NSArr* a = newArr(static_cast<Class>(cls));
    if (first) {
        arrPush(a, first);
        for (size_t i = 0; va[i]; ++i) arrPush(a, reinterpret_cast<void*>(va[i]));
    }
    return ret(a);
}
void* arr_init(void* s, SEL) { return s; }
void* arr_initWithCapacity(void* s, SEL, unsigned long) { return s; }
void* arr_initWithObjectsCount(void* s, SEL, void** objs, unsigned long n) {
    for (unsigned long i = 0; i < n; ++i) arrPush(static_cast<NSArr*>(s), objs[i]);
    return s;
}
void* arr_initWithArray(void* s, SEL, void* other) {
    NSArr* src = static_cast<NSArr*>(other);
    for (uint64_t i = 0; i < src->count; ++i) arrPush(static_cast<NSArr*>(s), src->items[i]);
    return s;
}
void* arr_copy(void* s, SEL) {
    if (!isKindOf(s, gNSMutableArray)) return retainObj(s);
    NSArr* a = newArr(gNSArray);
    NSArr* src = static_cast<NSArr*>(s);
    for (uint64_t i = 0; i < src->count; ++i) arrPush(a, src->items[i]);
    return a;
}
void* arr_mutableCopy(void* s, SEL) {
    NSArr* a = newArr(gNSMutableArray);
    NSArr* src = static_cast<NSArr*>(s);
    for (uint64_t i = 0; i < src->count; ++i) arrPush(a, src->items[i]);
    return a;
}
int arr_isEqual(void* s, SEL, void* o) {
    if (s == o) return 1;
    if (!o || !isKindOf(o, gNSArray)) return 0;
    NSArr *a = static_cast<NSArr*>(s), *b = static_cast<NSArr*>(o);
    if (a->count != b->count) return 0;
    for (uint64_t i = 0; i < a->count; ++i) if (!eq(a->items[i], b->items[i])) return 0;
    return 1;
}
unsigned long arr_hash(void* s, SEL) { return static_cast<NSArr*>(s)->count; }
void* arr_componentsJoined(void* s, SEL, void* sep) {
    NSArr* a = static_cast<NSArr*>(s);
    std::string o;
    for (uint64_t i = 0; i < a->count; ++i) { if (i) o += sv(sep); o += descOf(a->items[i]); }
    return retStr(o);
}
std::string indentNested(const std::string& d) {
    std::string o;
    for (char c : d) { o.push_back(c); if (c == '\n') o += "    "; }
    return o;
}
std::string itemDesc(void* o) {
    if (o && isStr(o)) {
        const std::string t = sv(o);
        bool plain = !t.empty();
        for (unsigned char c : t) if (!(std::isalnum(c) || c == '_' || c == '.' || c == '/' || c == '$' || c == '-' || c == ':' || c >= 0x80)) plain = false;
        if (!plain) return "\"" + t + "\"";
        return t;
    }
    return indentNested(descOf(o));
}
void* arr_description(void* s, SEL) {
    NSArr* a = static_cast<NSArr*>(s);
    if (!a->count) return retStr("(\n)");
    std::string o = "(\n";
    for (uint64_t i = 0; i < a->count; ++i) { o += "    " + itemDesc(a->items[i]); o += i + 1 < a->count ? ",\n" : "\n"; }
    return retStr(o + ")");
}
struct FastEnum { unsigned long state; void** itemsPtr; unsigned long* mutationsPtr; unsigned long extra[5]; };
unsigned long arr_countByEnumerating(void* s, SEL, FastEnum* st, void**, unsigned long) {
    NSArr* a = static_cast<NSArr*>(s);
    if (st->state != 0) return 0;
    st->state = 1;
    st->itemsPtr = a->items;
    st->mutationsPtr = &a->mutations;
    return a->count;
}
void arr_enumerateObjectsUsingBlock(void* s, SEL, void* block) {
    NSArr* a = static_cast<NSArr*>(s);
    using Fn = void (*)(void*, void*, unsigned long, char*);
    Fn fn = reinterpret_cast<Fn>(static_cast<void**>(block)[2]);
    char stop = 0;
    for (uint64_t i = 0; i < a->count && !stop; ++i) fn(block, a->items[i], i, &stop);
}
// mutable
void arr_addObject(void* s, SEL, void* o) {
    if (!o) loader::guestFatal("NSMutableArray addObject: attempt to insert nil object");
    arrPush(static_cast<NSArr*>(s), o);
}
void arr_insertObjectAtIndex(void* s, SEL, void* o, unsigned long i) {
    NSArr* a = static_cast<NSArr*>(s);
    if (!o) loader::guestFatal("NSMutableArray insertObject:atIndex: attempt to insert nil object");
    checkIndex(a, i, true);
    arrReserve(a, a->count + 1);
    std::memmove(a->items + i + 1, a->items + i, (a->count - i) * sizeof(void*));
    a->items[i] = retainObj(o);
    ++a->count;
    ++a->mutations;
}
void arr_removeObjectAtIndex(void* s, SEL, unsigned long i) {
    NSArr* a = static_cast<NSArr*>(s);
    checkIndex(a, i);
    void* old = a->items[i];
    std::memmove(a->items + i, a->items + i + 1, (a->count - i - 1) * sizeof(void*));
    --a->count;
    ++a->mutations;
    releaseObj(old);
}
void arr_removeLastObject(void* s, SEL) { NSArr* a = static_cast<NSArr*>(s); if (a->count) arr_removeObjectAtIndex(s, nullptr, a->count - 1); }
void arr_removeAllObjects(void* s, SEL) { NSArr* a = static_cast<NSArr*>(s); while (a->count) arr_removeLastObject(s, nullptr); }
void arr_removeObject(void* s, SEL, void* o) {
    NSArr* a = static_cast<NSArr*>(s);
    for (uint64_t i = a->count; i-- > 0;) if (eq(a->items[i], o)) arr_removeObjectAtIndex(s, nullptr, i);
}
void arr_replaceObjectAtIndex(void* s, SEL, unsigned long i, void* o) {
    NSArr* a = static_cast<NSArr*>(s);
    checkIndex(a, i);
    if (!o) loader::guestFatal("NSMutableArray replaceObjectAtIndex:withObject: nil object");
    void* old = a->items[i];
    a->items[i] = retainObj(o);
    ++a->mutations;
    releaseObj(old);
}
void arr_setObjectAtIndexedSubscript(void* s, SEL, void* o, unsigned long i) {
    NSArr* a = static_cast<NSArr*>(s);
    if (i == a->count) arr_addObject(s, nullptr, o); else arr_replaceObjectAtIndex(s, nullptr, i, o);
}
void arr_dealloc(void* s, SEL) {
    NSArr* a = static_cast<NSArr*>(s);
    for (uint64_t i = 0; i < a->count; ++i) releaseObj(a->items[i]);
    std::free(a->items);
    a->items = nullptr;
    nsobjectDealloc(s);
}

}  // extern "C"

struct DictEntry { void* key; void* val; unsigned long hash; };
struct NSDict {
    Class isa;
    DictEntry* ents;
    uint64_t count;
    uint64_t cap;
    void** snap;
    unsigned long mutations;
};

NSDict* newDict(Class cls) { return static_cast<NSDict*>(allocInstance(cls)); }

long dictFind(NSDict* d, void* key, unsigned long h) {
    for (uint64_t i = 0; i < d->count; ++i) if (d->ents[i].hash == h && eq(d->ents[i].key, key)) return static_cast<long>(i);
    return -1;
}
void dictSet(NSDict* d, void* key, void* val) {
    if (!key) loader::guestFatal("NSDictionary: attempt to insert nil key");
    if (!val) loader::guestFatal("NSDictionary: attempt to insert nil value");
    if (isKindOf(key, gNSMutableString)) key = msg0(key, "copy");  // keys are copied; the copy is +1 and the dictionary keeps it
    else retainObj(key);
    const unsigned long h = hashOf(key);
    const long at = dictFind(d, key, h);
    if (at >= 0) {
        void* oldv = d->ents[at].val;
        d->ents[at].val = retainObj(val);
        releaseObj(oldv);
        releaseObj(key);  // the existing key stays
    } else {
        if (d->count == d->cap) {
            d->cap = d->cap ? d->cap * 2 : 8;
            d->ents = static_cast<DictEntry*>(std::realloc(d->ents, d->cap * sizeof(DictEntry)));
        }
        d->ents[d->count++] = {key, retainObj(val), h};
    }
    ++d->mutations;
}
void dictRemove(NSDict* d, void* key) {
    const long at = dictFind(d, key, hashOf(key));
    if (at < 0) return;
    DictEntry e = d->ents[at];
    std::memmove(d->ents + at, d->ents + at + 1, (d->count - at - 1) * sizeof(DictEntry));
    --d->count;
    ++d->mutations;
    releaseObj(e.key);
    releaseObj(e.val);
}

extern "C" {

unsigned long dict_count(void* s, SEL) { return static_cast<NSDict*>(s)->count; }
void* dict_objectForKey(void* s, SEL, void* k) {
    NSDict* d = static_cast<NSDict*>(s);
    if (!k) return nullptr;
    const long at = dictFind(d, k, hashOf(k));
    return at < 0 ? nullptr : d->ents[at].val;
}
void* dict_allKeys(void* s, SEL) {
    NSDict* d = static_cast<NSDict*>(s);
    std::vector<void*> v;
    for (uint64_t i = 0; i < d->count; ++i) v.push_back(d->ents[i].key);
    return arrFromVector(v);
}
void* dict_allValues(void* s, SEL) {
    NSDict* d = static_cast<NSDict*>(s);
    std::vector<void*> v;
    for (uint64_t i = 0; i < d->count; ++i) v.push_back(d->ents[i].val);
    return arrFromVector(v);
}
void* dict_cls_dictionary(void* cls, SEL) { return ret(newDict(static_cast<Class>(cls))); }
void* dict_cls_withObjectsForKeysCount(void* cls, SEL, void** objs, void** keys, unsigned long n) {
    NSDict* d = newDict(static_cast<Class>(cls));
    for (unsigned long i = 0; i < n; ++i) dictSet(d, keys[i], objs[i]);
    return ret(d);
}
void* dict_cls_withObjectForKey(void* cls, SEL, void* o, void* k) { return dict_cls_withObjectsForKeysCount(cls, nullptr, &o, &k, 1); }
void* dict_cls_withCapacity(void* cls, SEL, unsigned long) { return ret(newDict(static_cast<Class>(cls))); }
void* dict_cls_withObjectsAndKeys_impl(void* cls, SEL, void* firstObj, const uint64_t* va) {
    NSDict* d = newDict(static_cast<Class>(cls));
    if (firstObj) {
        void* key = reinterpret_cast<void*>(va[0]);
        dictSet(d, key, firstObj);
        for (size_t i = 1; va[i]; i += 2) {
            if (!va[i + 1]) break;
            dictSet(d, reinterpret_cast<void*>(va[i + 1]), reinterpret_cast<void*>(va[i]));
        }
    }
    return ret(d);
}
void* dict_init(void* s, SEL) { return s; }
void* dict_initWithCapacity(void* s, SEL, unsigned long) { return s; }
void* dict_copy(void* s, SEL) {
    NSDict* src = static_cast<NSDict*>(s);
    if (!isKindOf(s, gNSMutableDictionary)) return retainObj(s);
    NSDict* d = newDict(gNSDictionary);
    for (uint64_t i = 0; i < src->count; ++i) dictSet(d, src->ents[i].key, src->ents[i].val);
    return d;
}
void* dict_mutableCopy(void* s, SEL) {
    NSDict* src = static_cast<NSDict*>(s);
    NSDict* d = newDict(gNSMutableDictionary);
    for (uint64_t i = 0; i < src->count; ++i) dictSet(d, src->ents[i].key, src->ents[i].val);
    return d;
}
void* dict_description(void* s, SEL) {
    NSDict* d = static_cast<NSDict*>(s);
    if (!d->count) return retStr("{\n}");
    std::string o = "{\n";
    for (uint64_t i = 0; i < d->count; ++i) o += "    " + itemDesc(d->ents[i].key) + " = " + itemDesc(d->ents[i].val) + ";\n";
    return retStr(o + "}");
}
unsigned long dict_countByEnumerating(void* s, SEL, FastEnum* st, void**, unsigned long) {
    NSDict* d = static_cast<NSDict*>(s);
    if (st->state != 0) return 0;
    st->state = 1;
    d->snap = static_cast<void**>(std::realloc(d->snap, (d->count ? d->count : 1) * sizeof(void*)));
    for (uint64_t i = 0; i < d->count; ++i) d->snap[i] = d->ents[i].key;
    st->itemsPtr = d->snap;
    st->mutationsPtr = &d->mutations;
    return d->count;
}
void dict_setObjectForKey(void* s, SEL, void* o, void* k) { dictSet(static_cast<NSDict*>(s), k, o); }
void dict_setObjectForKeyedSubscript(void* s, SEL, void* o, void* k) {
    if (!o) dictRemove(static_cast<NSDict*>(s), k); else dictSet(static_cast<NSDict*>(s), k, o);
}
void dict_removeObjectForKey(void* s, SEL, void* k) { dictRemove(static_cast<NSDict*>(s), k); }
void dict_removeAllObjects(void* s, SEL) { NSDict* d = static_cast<NSDict*>(s); while (d->count) dictRemove(d, d->ents[d->count - 1].key); }
void dict_dealloc(void* s, SEL) {
    NSDict* d = static_cast<NSDict*>(s);
    for (uint64_t i = 0; i < d->count; ++i) { releaseObj(d->ents[i].key); releaseObj(d->ents[i].val); }
    std::free(d->ents);
    std::free(d->snap);
    d->ents = nullptr;
    d->snap = nullptr;
    nsobjectDealloc(s);
}

// -------------------------------------------------------------------- NSNull --

void* null_null(void*, SEL) { return gNull; }
void* null_description(void*, SEL) { return retStr("<null>"); }

// ------------------------------------------------------------------ NSObject --

void* nso_description(void* s, SEL) {
    char b[64];
    std::snprintf(b, sizeof(b), ": %p>", s);
    return retStr("<" + classNameOf(*static_cast<Class*>(s)) + b);
}
void* nso_cls_description(void* c, SEL) { return retStr(classNameOf(static_cast<Class>(c))); }

}  // extern "C"

std::string descOf(void* o) {
    if (!o) return "(null)";
    void* d = msg0(o, "description");
    return d && isStr(d) ? sv(d) : std::string("(null)");
}

// -------------------------------------------------------- NSLog and friends --

void emitLine(const std::string& text) {
    std::string t = text;
    if (t.empty() || t.back() != '\n') t.push_back('\n');
    loader::guestWrite(2, t.data(), t.size());
}

extern "C" {
void ilayer_NSLog_impl(void* fmt, const uint64_t* va) { emitLine(fmtStr(fmt, va)); }
int ilayer_printf_impl(const char* fmt, const uint64_t* va) {
    const std::string o = formatWithArgs(fmt, va);
    loader::guestWrite(1, o.data(), o.size());
    return static_cast<int>(o.size());
}
int ilayer_sprintf_impl(char* buf, const char* fmt, const uint64_t* va) {
    const std::string o = formatWithArgs(fmt, va);
    std::memcpy(buf, o.c_str(), o.size() + 1);
    return static_cast<int>(o.size());
}
int ilayer_snprintf_impl(char* buf, unsigned long n, const char* fmt, const uint64_t* va) {
    const std::string o = formatWithArgs(fmt, va);
    if (n > 0) {
        const size_t c = std::min<size_t>(o.size(), n - 1);
        std::memcpy(buf, o.data(), c);
        buf[c] = 0;
    }
    return static_cast<int>(o.size());
}
int ilayer_sprintf_chk_impl(char* buf, int, unsigned long, const char* fmt, const uint64_t* va) { return ilayer_sprintf_impl(buf, fmt, va); }
int ilayer_snprintf_chk_impl(char* buf, unsigned long n, int, unsigned long, const char* fmt, const uint64_t* va) {
    return ilayer_snprintf_impl(buf, n, fmt, va);
}
int ilayer_fprintf_impl(void* file, const char* fmt, const uint64_t* va) {  // every stream is stderr here (no FILE objects)
    (void)file;
    const std::string o = formatWithArgs(fmt, va);
    loader::guestWrite(2, o.data(), o.size());
    return static_cast<int>(o.size());
}
void* ilayer_NSStringFromClass(void* cls) { return cls ? retStr(classNameOf(static_cast<Class>(cls))) : nullptr; }
void ilayer_objc_enumerationMutation(void*) { loader::guestFatal("Collection was mutated while being enumerated."); }
Class lookUpOrStubName(const std::string& n) {
    if (Class c = lookUpClass(n)) return c;
    if (n.size() < 4 || !std::isupper(static_cast<unsigned char>(n[0])) || !std::isupper(static_cast<unsigned char>(n[1]))) return nullptr;
    for (char ch : n) if (!std::isalnum(static_cast<unsigned char>(ch)) && ch != '_') return nullptr;
    return makeStubClass(n);
}
void* ilayer_NSClassFromString(void* name) { return name ? static_cast<void*>(lookUpOrStubName(sv(name))) : nullptr; }
}

// ------------------------------------------------------------------- blocks --

struct BlockDesc {
    unsigned long reserved;
    unsigned long size;
    void (*copy)(void*, const void*);
    void (*dispose)(const void*);
};
struct Block {
    void* isa;
    int flags;
    int reserved;
    void* invoke;
    BlockDesc* desc;
};
struct Byref {
    void* isa;
    Byref* forwarding;
    int flags;
    int size;
    void (*keep)(void*, void*);
    void (*destroy)(void*);
};

constexpr int kNeedsFree = 1 << 24, kHasCopyDispose = 1 << 25, kIsGlobal = 1 << 28, kRefMask = 0xfffe;

void* gStackBlock[32];
void* gGlobalBlock[32];
void* gMallocBlock[32];
std::recursive_mutex gBlockMu;

}  // namespace

bool isBlockObject(const void* obj) {
    const void* isa = *static_cast<void* const*>(obj);
    return isa == gMallocBlock || isa == gGlobalBlock || isa == gStackBlock;
}

namespace {

extern "C" {

void* ilayer_Block_copy(const void* arg) {
    if (!arg) return nullptr;
    Block* b = const_cast<Block*>(static_cast<const Block*>(arg));
    std::lock_guard<std::recursive_mutex> lk(gBlockMu);
    if (b->flags & kIsGlobal) return b;
    if (b->flags & kNeedsFree) {
        b->flags += 2;
        return b;
    }
    Block* c = static_cast<Block*>(std::malloc(b->desc->size));
    std::memcpy(c, b, b->desc->size);
    c->isa = gMallocBlock;
    c->flags = (b->flags & ~kRefMask) | kNeedsFree | 2;
    if (c->flags & kHasCopyDispose) c->desc->copy(c, b);
    return c;
}
void ilayer_Block_release(const void* arg) {
    if (!arg) return;
    Block* b = const_cast<Block*>(static_cast<const Block*>(arg));
    bool freeIt = false;
    {
        std::lock_guard<std::recursive_mutex> lk(gBlockMu);
        if ((b->flags & kIsGlobal) || !(b->flags & kNeedsFree)) return;
        b->flags -= 2;
        freeIt = (b->flags & kRefMask) == 0;
    }
    if (freeIt) {
        if (b->flags & kHasCopyDispose) b->desc->dispose(b);
        std::free(b);
    }
}
void* ilayer_objc_retainBlock(void* b) { return ilayer_Block_copy(b); }

void ilayer_Block_object_assign(void* dst, const void* src, const int flags) {
    switch (flags & 0x0f) {
        case 3:  // object
            *static_cast<void**>(dst) = retainObj(const_cast<void*>(src));
            break;
        case 7:  // block
            *static_cast<void**>(dst) = ilayer_Block_copy(src);
            break;
        case 8: {  // __block variable
            Byref* s = static_cast<Byref*>(const_cast<void*>(src));
            std::lock_guard<std::recursive_mutex> lk(gBlockMu);
            Byref* f = s->forwarding;
            if (f->flags & kNeedsFree) {
                f->flags += 2;
            } else {
                Byref* c = static_cast<Byref*>(std::malloc(static_cast<size_t>(s->size)));
                std::memcpy(c, s, static_cast<size_t>(s->size));
                c->flags = (s->flags & ~kRefMask) | kNeedsFree | 2;
                c->forwarding = c;
                s->forwarding = c;
                if (c->flags & kHasCopyDispose) c->keep(c, s);
                f = c;
            }
            *static_cast<Byref**>(dst) = f;
            break;
        }
        default: break;
    }
}
void ilayer_Block_object_dispose(const void* obj, const int flags) {
    switch (flags & 0x0f) {
        case 3: releaseObj(const_cast<void*>(obj)); break;
        case 7: ilayer_Block_release(obj); break;
        case 8: {
            Byref* b = static_cast<Byref*>(const_cast<void*>(obj))->forwarding;
            bool freeIt = false;
            {
                std::lock_guard<std::recursive_mutex> lk(gBlockMu);
                if (!(b->flags & kNeedsFree)) return;
                b->flags -= 2;
                freeIt = (b->flags & kRefMask) == 0;
            }
            if (freeIt) {
                if (b->flags & kHasCopyDispose) b->destroy(b);
                std::free(b);
            }
            break;
        }
        default: break;
    }
}

}  // extern "C"

}  // namespace

void* blockRetain(void* block) { return ilayer_Block_copy(block); }
void blockRelease(void* block) { ilayer_Block_release(block); }

// ---------------------------------------------------- variadic entry stubs ----
//
// Darwin arm64 passes every variadic argument on the stack. The stubs below put a
// pointer to those stack slots in the register after the last named argument and
// jump to the C++ implementation.
#if defined(__aarch64__)
#define ILAYER_VA_STUB(NAME, IMPL, REG) \
    __asm__(".text\n.p2align 4\n.globl " #NAME "\n.type " #NAME ", %function\n" #NAME ":\n  mov " #REG ", sp\n  b " #IMPL "\n.size " #NAME ", .-" #NAME "\n");
ILAYER_VA_STUB(ilayer_va_NSLog, ilayer_NSLog_impl, x1)
ILAYER_VA_STUB(ilayer_va_printf, ilayer_printf_impl, x1)
ILAYER_VA_STUB(ilayer_va_sprintf, ilayer_sprintf_impl, x2)
ILAYER_VA_STUB(ilayer_va_snprintf, ilayer_snprintf_impl, x3)
ILAYER_VA_STUB(ilayer_va_sprintf_chk, ilayer_sprintf_chk_impl, x4)
ILAYER_VA_STUB(ilayer_va_snprintf_chk, ilayer_snprintf_chk_impl, x5)
ILAYER_VA_STUB(ilayer_va_fprintf, ilayer_fprintf_impl, x2)
ILAYER_VA_STUB(ilayer_va_stringWithFormat, str_cls_withFormat_impl, x3)
ILAYER_VA_STUB(ilayer_va_initWithFormat, str_initWithFormat_impl, x3)
ILAYER_VA_STUB(ilayer_va_appendFormat, str_appendFormat_impl, x3)
ILAYER_VA_STUB(ilayer_va_arrayWithObjects, arr_cls_withObjects_impl, x3)
ILAYER_VA_STUB(ilayer_va_dictWithObjectsAndKeys, dict_cls_withObjectsAndKeys_impl, x3)
#else
#define ILAYER_VA_STUB(NAME, IMPL, REG) extern "C" void NAME() { std::abort(); }
ILAYER_VA_STUB(ilayer_va_NSLog, 0, 0)
ILAYER_VA_STUB(ilayer_va_printf, 0, 0)
ILAYER_VA_STUB(ilayer_va_sprintf, 0, 0)
ILAYER_VA_STUB(ilayer_va_snprintf, 0, 0)
ILAYER_VA_STUB(ilayer_va_sprintf_chk, 0, 0)
ILAYER_VA_STUB(ilayer_va_snprintf_chk, 0, 0)
ILAYER_VA_STUB(ilayer_va_fprintf, 0, 0)
ILAYER_VA_STUB(ilayer_va_stringWithFormat, 0, 0)
ILAYER_VA_STUB(ilayer_va_initWithFormat, 0, 0)
ILAYER_VA_STUB(ilayer_va_appendFormat, 0, 0)
ILAYER_VA_STUB(ilayer_va_arrayWithObjects, 0, 0)
ILAYER_VA_STUB(ilayer_va_dictWithObjectsAndKeys, 0, 0)
#endif

extern "C" {
void ilayer_va_NSLog();
void ilayer_va_printf();
void ilayer_va_sprintf();
void ilayer_va_snprintf();
void ilayer_va_sprintf_chk();
void ilayer_va_snprintf_chk();
void ilayer_va_fprintf();
void ilayer_va_stringWithFormat();
void ilayer_va_initWithFormat();
void ilayer_va_appendFormat();
void ilayer_va_arrayWithObjects();
void ilayer_va_dictWithObjectsAndKeys();
}

// --------------------------------------------------------------------- setup --

namespace {
template <typename F>
void* P(F f) { return reinterpret_cast<void*>(f); }
}  // namespace

void initFoundation() {
    struct UIInit { ~UIInit() { initFoundationExtra(); initFoundationMore(); initUIKit(); } };  // after every Foundation class below exists
    UIInit uiInit;
    Class nso = lookUpClass("NSObject");
    addNativeMethod(nso, "description", P(nso_description));
    addNativeMethod(nso, "debugDescription", P(nso_description));
    addNativeClassMethod(nso, "description", P(nso_cls_description));

    // NSString family
    gNSString = defineNativeClass("NSString", nso, sizeof(NSStr));
    gNSMutableString = defineNativeClass("NSMutableString", gNSString, sizeof(NSStr));
    gNSConstantString = defineNativeClass("NSConstantString", gNSString, sizeof(NSStr));
    Class s = gNSString;
    addNativeMethod(s, "description", P(str_description));
    addNativeMethod(s, "length", P(str_length));
    addNativeMethod(s, "UTF8String", P(str_UTF8String));
    addNativeMethod(s, "isEqualToString:", P(str_isEqualToString));
    addNativeMethod(s, "isEqual:", P(str_isEqual));
    addNativeMethod(s, "hash", P(str_hash));
    addNativeMethod(s, "copy", P(str_copy));
    addNativeMethod(s, "copyWithZone:", P(str_copy));
    addNativeMethod(s, "mutableCopy", P(str_mutableCopy));
    addNativeMethod(s, "mutableCopyWithZone:", P(str_mutableCopy));
    addNativeMethod(s, "stringByAppendingString:", P(str_append));
    addNativeMethod(s, "substringToIndex:", P(str_substringToIndex));
    addNativeMethod(s, "substringFromIndex:", P(str_substringFromIndex));
    addNativeMethod(s, "substringWithRange:", P(str_substringWithRange));
    addNativeMethod(s, "hasPrefix:", P(str_hasPrefix));
    addNativeMethod(s, "hasSuffix:", P(str_hasSuffix));
    addNativeMethod(s, "rangeOfString:", P(str_rangeOfString));
    addNativeMethod(s, "containsString:", P(str_containsString));
    addNativeMethod(s, "characterAtIndex:", P(str_characterAtIndex));
    addNativeMethod(s, "intValue", P(str_intValue));
    addNativeMethod(s, "integerValue", P(str_integerValue));
    addNativeMethod(s, "longLongValue", P(str_longLongValue));
    addNativeMethod(s, "doubleValue", P(str_doubleValue));
    addNativeMethod(s, "floatValue", P(str_floatValue));
    addNativeMethod(s, "boolValue", P(str_boolValue));
    addNativeMethod(s, "compare:", P(str_compare));
    addNativeMethod(s, "uppercaseString", P(str_upper));
    addNativeMethod(s, "lowercaseString", P(str_lower));
    addNativeMethod(s, "stringByReplacingOccurrencesOfString:withString:", P(str_replace));
    addNativeMethod(s, "componentsSeparatedByString:", P(str_components));
    addNativeMethod(s, "init", P(str_init));
    addNativeMethod(s, "initWithString:", P(str_initWithString));
    addNativeMethod(s, "initWithUTF8String:", P(str_initWithUTF8));
    addNativeMethod(s, "initWithCapacity:", P(str_initWithCapacity));
    addNativeMethod(s, "initWithFormat:", P(ilayer_va_initWithFormat));
    addNativeMethod(s, "dealloc", P(str_dealloc));
    addNativeClassMethod(s, "string", P(str_cls_string));
    addNativeClassMethod(s, "stringWithString:", P(str_cls_withString));
    addNativeClassMethod(s, "stringWithUTF8String:", P(str_cls_withUTF8));
    addNativeClassMethod(s, "stringWithCapacity:", P(str_cls_withCapacity));
    addNativeClassMethod(s, "stringWithFormat:", P(ilayer_va_stringWithFormat));
    Class ms = gNSMutableString;
    addNativeMethod(ms, "appendString:", P(str_appendString));
    addNativeMethod(ms, "deleteCharactersInRange:", P(str_deleteChars));
    addNativeMethod(ms, "insertString:atIndex:", P(str_insertString));
    addNativeMethod(ms, "replaceCharactersInRange:withString:", P(str_replaceChars));
    addNativeMethod(ms, "appendFormat:", P(ilayer_va_appendFormat));
    addNativeMethod(ms, "setString:", P(str_setString));

    // NSNumber
    gNSNumber = defineNativeClass("NSNumber", nso, sizeof(NSNum));
    Class n = gNSNumber;
    addNativeClassMethod(n, "numberWithInt:", P(num_withInt));
    addNativeClassMethod(n, "numberWithInteger:", P(num_withLong));
    addNativeClassMethod(n, "numberWithLong:", P(num_withLong));
    addNativeClassMethod(n, "numberWithLongLong:", P(num_withLongLong));
    addNativeClassMethod(n, "numberWithUnsignedInt:", P(num_withUInt));
    addNativeClassMethod(n, "numberWithUnsignedInteger:", P(num_withULong));
    addNativeClassMethod(n, "numberWithUnsignedLong:", P(num_withULong));
    addNativeClassMethod(n, "numberWithUnsignedLongLong:", P(num_withULongLong));
    addNativeClassMethod(n, "numberWithDouble:", P(num_withDouble));
    addNativeClassMethod(n, "numberWithFloat:", P(num_withFloat));
    addNativeClassMethod(n, "numberWithBool:", P(num_withBool));
    addNativeMethod(n, "intValue", P(num_intValue));
    addNativeMethod(n, "integerValue", P(num_longValue));
    addNativeMethod(n, "longValue", P(num_longValue));
    addNativeMethod(n, "longLongValue", P(num_longLongValue));
    addNativeMethod(n, "unsignedIntegerValue", P(num_uLongValue));
    addNativeMethod(n, "doubleValue", P(num_doubleValue));
    addNativeMethod(n, "floatValue", P(num_floatValue));
    addNativeMethod(n, "boolValue", P(num_boolValue));
    addNativeMethod(n, "description", P(num_description));
    addNativeMethod(n, "stringValue", P(num_description));
    addNativeMethod(n, "compare:", P(num_compare));
    addNativeMethod(n, "isEqualToNumber:", P(num_isEqualToNumber));
    addNativeMethod(n, "isEqual:", P(num_isEqual));
    addNativeMethod(n, "hash", P(num_hash));
    addNativeMethod(n, "copy", P(+[](void* self, SEL) -> void* { return retainObj(self); }));

    // NSArray / NSMutableArray
    gNSArray = defineNativeClass("NSArray", nso, sizeof(NSArr));
    gNSMutableArray = defineNativeClass("NSMutableArray", gNSArray, sizeof(NSArr));
    Class a = gNSArray;
    addNativeMethod(a, "count", P(arr_count));
    addNativeMethod(a, "objectAtIndex:", P(arr_objectAtIndex));
    addNativeMethod(a, "objectAtIndexedSubscript:", P(arr_objectAtIndex));
    addNativeMethod(a, "firstObject", P(arr_firstObject));
    addNativeMethod(a, "anyObject", P(arr_firstObject));
    addNativeMethod(a, "lastObject", P(arr_lastObject));
    addNativeMethod(a, "indexOfObject:", P(arr_indexOfObject));
    addNativeMethod(a, "containsObject:", P(arr_containsObject));
    addNativeMethod(a, "copy", P(arr_copy));
    addNativeMethod(a, "copyWithZone:", P(arr_copy));
    addNativeMethod(a, "mutableCopy", P(arr_mutableCopy));
    addNativeMethod(a, "isEqual:", P(arr_isEqual));
    addNativeMethod(a, "isEqualToArray:", P(arr_isEqual));
    addNativeMethod(a, "hash", P(arr_hash));
    addNativeMethod(a, "componentsJoinedByString:", P(arr_componentsJoined));
    addNativeMethod(a, "description", P(arr_description));
    addNativeMethod(a, "countByEnumeratingWithState:objects:count:", P(arr_countByEnumerating));
    addNativeMethod(a, "enumerateObjectsUsingBlock:", P(arr_enumerateObjectsUsingBlock));
    addNativeMethod(a, "init", P(arr_init));
    addNativeMethod(a, "initWithCapacity:", P(arr_initWithCapacity));
    addNativeMethod(a, "initWithObjects:count:", P(arr_initWithObjectsCount));
    addNativeMethod(a, "initWithArray:", P(arr_initWithArray));
    addNativeMethod(a, "dealloc", P(arr_dealloc));
    addNativeClassMethod(a, "array", P(arr_cls_array));
    addNativeClassMethod(a, "arrayWithObjects:count:", P(arr_cls_withObjectsCount));
    addNativeClassMethod(a, "arrayWithObject:", P(arr_cls_withObject));
    addNativeClassMethod(a, "arrayWithArray:", P(arr_cls_withArray));
    addNativeClassMethod(a, "arrayWithCapacity:", P(arr_cls_withCapacity));
    addNativeClassMethod(a, "arrayWithObjects:", P(ilayer_va_arrayWithObjects));
    Class ma = gNSMutableArray;
    addNativeMethod(ma, "addObject:", P(arr_addObject));
    addNativeMethod(ma, "insertObject:atIndex:", P(arr_insertObjectAtIndex));
    addNativeMethod(ma, "removeObjectAtIndex:", P(arr_removeObjectAtIndex));
    addNativeMethod(ma, "removeLastObject", P(arr_removeLastObject));
    addNativeMethod(ma, "removeAllObjects", P(arr_removeAllObjects));
    addNativeMethod(ma, "removeObject:", P(arr_removeObject));
    addNativeMethod(ma, "replaceObjectAtIndex:withObject:", P(arr_replaceObjectAtIndex));
    addNativeMethod(ma, "setObject:atIndexedSubscript:", P(arr_setObjectAtIndexedSubscript));

    // NSDictionary / NSMutableDictionary
    gNSDictionary = defineNativeClass("NSDictionary", nso, sizeof(NSDict));
    gNSMutableDictionary = defineNativeClass("NSMutableDictionary", gNSDictionary, sizeof(NSDict));
    Class d = gNSDictionary;
    addNativeMethod(d, "count", P(dict_count));
    addNativeMethod(d, "objectForKey:", P(dict_objectForKey));
    addNativeMethod(d, "objectForKeyedSubscript:", P(dict_objectForKey));
    addNativeMethod(d, "valueForKey:", P(dict_objectForKey));
    addNativeMethod(d, "allKeys", P(dict_allKeys));
    addNativeMethod(d, "allValues", P(dict_allValues));
    addNativeMethod(d, "copy", P(dict_copy));
    addNativeMethod(d, "copyWithZone:", P(dict_copy));
    addNativeMethod(d, "mutableCopy", P(dict_mutableCopy));
    addNativeMethod(d, "description", P(dict_description));
    addNativeMethod(d, "countByEnumeratingWithState:objects:count:", P(dict_countByEnumerating));
    addNativeMethod(d, "init", P(dict_init));
    addNativeMethod(d, "initWithCapacity:", P(dict_initWithCapacity));
    addNativeMethod(d, "dealloc", P(dict_dealloc));
    addNativeClassMethod(d, "dictionary", P(dict_cls_dictionary));
    addNativeClassMethod(d, "dictionaryWithObjects:forKeys:count:", P(dict_cls_withObjectsForKeysCount));
    addNativeClassMethod(d, "dictionaryWithObject:forKey:", P(dict_cls_withObjectForKey));
    addNativeClassMethod(d, "dictionaryWithCapacity:", P(dict_cls_withCapacity));
    addNativeClassMethod(d, "dictionaryWithObjectsAndKeys:", P(ilayer_va_dictWithObjectsAndKeys));
    Class md = gNSMutableDictionary;
    addNativeMethod(md, "setObject:forKey:", P(dict_setObjectForKey));
    addNativeMethod(md, "setObject:forKeyedSubscript:", P(dict_setObjectForKeyedSubscript));
    addNativeMethod(md, "removeObjectForKey:", P(dict_removeObjectForKey));
    addNativeMethod(md, "removeAllObjects", P(dict_removeAllObjects));

    // NSNull
    gNSNull = defineNativeClass("NSNull", nso, sizeof(void*));
    addNativeClassMethod(gNSNull, "null", P(null_null));
    addNativeMethod(gNSNull, "description", P(null_description));
    gNull = allocInstance(gNSNull);
}

std::string nsStringValue(void* str) { return sv(str); }
void* nsStringMake(const std::string& utf8) { return retStr(utf8); }
bool nsIsString(void* obj) { return isStr(obj); }
void* nsArrayMake(const std::vector<void*>& items) { return arrFromVector(items); }

void* foundationResolve(const std::string& symbol) {
    if (void* u = uikitResolve(symbol)) return u;
    if (void* x = foundationExtraResolve(symbol)) return x;
    if (void* m = foundationMoreResolve(symbol)) return m;
    if (symbol == "_NSLogv") return P(ilayer_NSLog_impl);
    if (symbol == "___CFConstantStringClassReference") return gNSConstantString;
    if (symbol == "__NSConcreteStackBlock") return gStackBlock;
    if (symbol == "__NSConcreteGlobalBlock") return gGlobalBlock;
    if (symbol == "__NSConcreteMallocBlock") return gMallocBlock;
    if (symbol == "__Block_copy") return P(ilayer_Block_copy);
    if (symbol == "__Block_release") return P(ilayer_Block_release);
    if (symbol == "__Block_object_assign") return P(ilayer_Block_object_assign);
    if (symbol == "__Block_object_dispose") return P(ilayer_Block_object_dispose);
    if (symbol == "_objc_retainBlock") return P(ilayer_objc_retainBlock);
    if (symbol == "_objc_enumerationMutation") return P(ilayer_objc_enumerationMutation);
    if (symbol == "_NSLog") return P(ilayer_va_NSLog);
    if (symbol == "_printf") return P(ilayer_va_printf);
    if (symbol == "_sprintf") return P(ilayer_va_sprintf);
    if (symbol == "_snprintf") return P(ilayer_va_snprintf);
    if (symbol == "___sprintf_chk") return P(ilayer_va_sprintf_chk);
    if (symbol == "___snprintf_chk") return P(ilayer_va_snprintf_chk);
    if (symbol == "_fprintf") return P(ilayer_va_fprintf);
    if (symbol == "_NSStringFromClass") return P(ilayer_NSStringFromClass);
    if (symbol == "_NSClassFromString") return P(ilayer_NSClassFromString);
    return nullptr;
}

}  // namespace ilayer::objc::detail
