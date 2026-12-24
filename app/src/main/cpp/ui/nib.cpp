#include "nib.h"

#include <cstring>
#include <mutex>

namespace ilayer::ui::nib {
namespace {

struct Reader {
    const uint8_t* p;
    size_t size;
    size_t pos = 0;
    bool bad = false;
    uint8_t u8() {
        if (pos + 1 > size) { bad = true; return 0; }
        return p[pos++];
    }
    uint32_t u32() {
        if (pos + 4 > size) { bad = true; return 0; }
        uint32_t v;
        std::memcpy(&v, p + pos, 4);
        pos += 4;
        return v;
    }
    uint64_t varint() {  // 7 bits per byte, little-endian; the last byte has the high bit set
        uint64_t v = 0;
        for (int shift = 0; shift < 63; shift += 7) {
            const uint8_t b = u8();
            if (bad) return 0;
            v |= static_cast<uint64_t>(b & 0x7f) << shift;
            if (b & 0x80) return v;
        }
        bad = true;
        return 0;
    }
};

std::mutex gMu;
std::map<std::string, std::vector<uint8_t>> gFiles;
std::string gLog;

}  // namespace

bool parse(const uint8_t* data, size_t size, Archive& out, std::string* error) {
    auto fail = [&](const char* m) {
        if (error) *error = m;
        return false;
    };
    if (size < 50 || std::memcmp(data, "NIBArchive", 10) != 0) return fail("not a NIBArchive file");
    Reader h{data, size, 10};
    h.u32();
    h.u32();
    const uint32_t objCount = h.u32(), objOff = h.u32(), keyCount = h.u32(), keyOff = h.u32(), valCount = h.u32(), valOff = h.u32(),
                   clsCount = h.u32(), clsOff = h.u32();
    if (h.bad || objOff > size || keyOff > size || valOff > size || clsOff > size) return fail("bad NIBArchive header");
    if (objCount > (1u << 22) || keyCount > (1u << 22) || valCount > (1u << 24) || clsCount > (1u << 20)) return fail("NIBArchive is too large");

    std::vector<std::string> keys, classes;
    {
        Reader r{data, size, keyOff};
        for (uint32_t i = 0; i < keyCount; ++i) {
            const uint64_t n = r.varint();
            if (r.bad || r.pos + n > size) return fail("bad NIBArchive key table");
            keys.emplace_back(reinterpret_cast<const char*>(data + r.pos), n);
            r.pos += n;
        }
    }
    {
        Reader r{data, size, clsOff};
        for (uint32_t i = 0; i < clsCount; ++i) {
            const uint64_t n = r.varint();
            const uint64_t extras = r.varint();
            if (r.bad || extras > 64) return fail("bad NIBArchive class table");
            r.pos += extras * 4;
            if (r.pos + n > size) return fail("bad NIBArchive class table");
            std::string name(reinterpret_cast<const char*>(data + r.pos), n);
            while (!name.empty() && name.back() == 0) name.pop_back();
            classes.push_back(std::move(name));
            r.pos += n;
        }
    }
    std::vector<Value> values;
    values.reserve(valCount);
    {
        Reader r{data, size, valOff};
        for (uint32_t i = 0; i < valCount; ++i) {
            Value v;
            const uint64_t k = r.varint();
            v.key = k < keys.size() ? keys[k] : std::string();
            v.type = r.u8();
            switch (v.type) {
                case 0: v.i = static_cast<int8_t>(r.u8()); break;
                case 1: { uint16_t x = r.u8(); x |= static_cast<uint16_t>(r.u8()) << 8; v.i = static_cast<int16_t>(x); break; }
                case 2: v.i = static_cast<int32_t>(r.u32()); break;
                case 3: { uint64_t lo = r.u32(), hi = r.u32(); v.i = static_cast<int64_t>(lo | (hi << 32)); break; }
                case 4: v.i = 1; break;
                case 5: v.i = 0; break;
                case 6: { uint32_t x = r.u32(); float f; std::memcpy(&f, &x, 4); v.d = f; break; }
                case 7: { uint64_t lo = r.u32(), hi = r.u32(); uint64_t x = lo | (hi << 32); std::memcpy(&v.d, &x, 8); break; }
                case 8: {
                    const uint64_t n = r.varint();
                    if (r.bad || r.pos + n > size) return fail("bad NIBArchive value");
                    v.data.assign(reinterpret_cast<const char*>(data + r.pos), n);
                    r.pos += n;
                    break;
                }
                case 9: break;
                case 10: v.ref = r.u32(); break;
                default: return fail("unknown NIBArchive value type");
            }
            if (r.bad) return fail("truncated NIBArchive values");
            values.push_back(std::move(v));
        }
    }
    {
        Reader r{data, size, objOff};
        for (uint32_t i = 0; i < objCount; ++i) {
            const uint64_t ci = r.varint(), first = r.varint(), n = r.varint();
            if (r.bad || first + n > values.size()) return fail("bad NIBArchive object table");
            Object o;
            o.cls = ci < classes.size() ? classes[ci] : std::string();
            o.values.assign(values.begin() + first, values.begin() + first + n);
            out.objects.push_back(std::move(o));
        }
    }
    return true;
}

void setBundle(std::map<std::string, std::vector<uint8_t>> files) {
    std::lock_guard<std::mutex> lk(gMu);
    gFiles = std::move(files);
}
void clearBundle() {
    std::lock_guard<std::mutex> lk(gMu);
    gFiles.clear();
}
const std::vector<uint8_t>* bundleFile(const std::string& path) {
    std::lock_guard<std::mutex> lk(gMu);
    auto it = gFiles.find(path);
    return it == gFiles.end() ? nullptr : &it->second;  // the map is not modified while the app runs
}
std::vector<std::string> bundleList(const std::string& prefix) {
    std::lock_guard<std::mutex> lk(gMu);
    std::vector<std::string> out;
    for (const auto& kv : gFiles)
        if (kv.first.compare(0, prefix.size(), prefix) == 0) out.push_back(kv.first);
    return out;
}
void log(const std::string& line) {
    std::lock_guard<std::mutex> lk(gMu);
    if (gLog.size() < 24000) gLog += line + "\n";
}
std::string takeLog() {
    std::lock_guard<std::mutex> lk(gMu);
    std::string s;
    s.swap(gLog);
    return s;
}

}  // namespace ilayer::ui::nib
