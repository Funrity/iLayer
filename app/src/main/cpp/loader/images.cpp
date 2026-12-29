#include "images.h"

#include <cstdio>
#include <cstring>
#include <mutex>

namespace ilayer::loader {
namespace {

struct Entry {
    LoadedImage* img;
    std::string name;
    bool isMain;
};

std::mutex g_mu;
std::vector<Entry>& entries() {
    static auto* v = new std::vector<Entry>;
    return *v;
}
std::vector<void (*)(const void*, intptr_t)>& addCallbacks() {
    static auto* v = new std::vector<void (*)(const void*, intptr_t)>;
    return *v;
}

const Entry* byHeader(const void* header) {
    for (const auto& e : entries())
        if (reinterpret_cast<const void*>(e.img->base()) == header) return &e;
    return nullptr;
}

extern "C" {
uint32_t d_image_count() {
    std::lock_guard<std::mutex> lk(g_mu);
    return static_cast<uint32_t>(entries().size());
}
const void* d_get_image_header(uint32_t i) {
    std::lock_guard<std::mutex> lk(g_mu);
    return i < entries().size() ? reinterpret_cast<const void*>(entries()[i].img->base()) : nullptr;
}
intptr_t d_get_image_slide(uint32_t i) {
    std::lock_guard<std::mutex> lk(g_mu);
    return i < entries().size() ? static_cast<intptr_t>(entries()[i].img->slide()) : 0;
}
const char* d_get_image_name(uint32_t i) {
    std::lock_guard<std::mutex> lk(g_mu);
    return i < entries().size() ? entries()[i].name.c_str() : nullptr;
}
void d_register_add(void (*cb)(const void*, intptr_t)) {
    if (!cb) return;
    std::vector<std::pair<const void*, intptr_t>> now;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        addCallbacks().push_back(cb);
        for (const auto& e : entries()) now.emplace_back(reinterpret_cast<const void*>(e.img->base()), static_cast<intptr_t>(e.img->slide()));
    }
    // like dyld: the callback hears about every image that is already loaded, right away
    for (const auto& p : now) cb(p.first, p.second);
}
void d_register_remove(void (*)(const void*, intptr_t)) {}

uint8_t* d_getsectiondata(const void* header, const char* seg, const char* sect, unsigned long* size) {
    const SectionInfo* s = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (const Entry* e = byHeader(header)) s = e->img->findSection(seg ? seg : "", sect ? sect : "");
    }
    if (!s) {
        if (size) *size = 0;
        return nullptr;
    }
    if (size) *size = static_cast<unsigned long>(s->size);
    return reinterpret_cast<uint8_t*>(s->addr);
}
uint8_t* d_getsegmentdata(const void*, const char*, unsigned long* size) {
    if (size) *size = 0;
    return nullptr;
}
int d_get_executable_path(char* buf, uint32_t* size) {
    static const char kPath[] = "/var/containers/Bundle/Application/App.app/App";
    if (!size || *size < sizeof(kPath)) {
        if (size) *size = sizeof(kPath);
        return -1;
    }
    std::memcpy(buf, kPath, sizeof(kPath));
    return 0;
}
}  // extern "C"

}  // namespace

void registerLoadedImage(LoadedImage* img, const std::string& name, bool isMain) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (isMain) entries().insert(entries().begin(), Entry{img, name, true});
    else entries().push_back({img, name, false});
}

void unregisterLoadedImage(LoadedImage* img) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto& v = entries();
    for (size_t i = 0; i < v.size(); ++i)
        if (v[i].img == img) {
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
}

void clearLoadedImages() {
    std::lock_guard<std::mutex> lk(g_mu);
    entries().clear();
    addCallbacks().clear();
}

size_t loadedImageCount() {
    std::lock_guard<std::mutex> lk(g_mu);
    return entries().size();
}

std::string describeInOtherImage(const LoadedImage* except, uintptr_t addr) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& e : entries()) {
        if (e.img == except) continue;
        const std::string d = e.img->describeOwn(addr);
        if (d.empty()) continue;
        if (d.rfind("image+", 0) == 0) return e.name + d.substr(5);
        return d;
    }
    return "";
}

void* findInDylibs(const std::string& symbol) {
    std::lock_guard<std::mutex> lk(g_mu);
    for (const auto& e : entries())
        if (!e.isMain)
            if (void* p = e.img->findSymbol(symbol)) return p;
    return nullptr;
}

void registerDyldShims(std::map<std::string, void*>& m) {
    auto P = [](auto* f) { return reinterpret_cast<void*>(f); };
    m["__dyld_image_count"] = P(&d_image_count);
    m["__dyld_get_image_header"] = P(&d_get_image_header);
    m["__dyld_get_image_vmaddr_slide"] = P(&d_get_image_slide);
    m["__dyld_get_image_name"] = P(&d_get_image_name);
    m["__dyld_register_func_for_add_image"] = P(&d_register_add);
    m["__dyld_register_func_for_remove_image"] = P(&d_register_remove);
    m["_getsectiondata"] = P(&d_getsectiondata);
    m["_getsegmentdata"] = P(&d_getsegmentdata);
    m["__NSGetExecutablePath"] = P(&d_get_executable_path);
}

}  // namespace ilayer::loader
