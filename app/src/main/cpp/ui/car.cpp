#include "car.h"

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>

extern "C" size_t lzvn_decode_buffer(void* dst, size_t dst_size, const void* src, size_t src_size);
extern "C" size_t lzfse_decode_buffer(uint8_t* dst, size_t dst_size, const uint8_t* src, size_t src_size, void* scratch);

namespace ilayer::ui {

namespace {
uint32_t be32(const uint8_t* p) { return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3]; }
uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t le32(const uint8_t* p) { return p[0] | (uint32_t{p[1]} << 8) | (uint32_t{p[2]} << 16) | (uint32_t{p[3]} << 24); }
uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

struct Bom {
    const uint8_t* d;
    size_t n;
    std::vector<std::pair<uint32_t, uint32_t>> blocks;
    std::map<std::string, uint32_t> vars;

    bool block(uint32_t i, const uint8_t*& p, size_t& len) const {
        if (i >= blocks.size()) return false;
        const auto [o, l] = blocks[i];
        if (o > n || l > n - o) return false;
        p = d + o; len = l;
        return true;
    }
    bool parse() {
        if (n < 32 || std::memcmp(d, "BOMStore", 8) != 0) return false;
        const uint32_t idxOff = be32(d + 16), idxLen = be32(d + 20), varOff = be32(d + 24), varLen = be32(d + 28);
        if (idxOff > n || idxLen > n - idxOff || idxLen < 4 || varOff > n || varLen > n - varOff || varLen < 4) return false;
        const uint32_t count = be32(d + idxOff);
        if (count > (idxLen - 4) / 8) return false;
        for (uint32_t i = 0; i < count; ++i) blocks.push_back({be32(d + idxOff + 4 + 8 * i), be32(d + idxOff + 8 + 8 * i)});
        const uint32_t vc = be32(d + varOff);
        size_t p = varOff + 4;
        for (uint32_t i = 0; i < vc; ++i) {
            if (p + 5 > varOff + varLen) return false;
            const uint32_t idx = be32(d + p);
            const uint8_t ln = d[p + 4];
            if (p + 5 + ln > varOff + varLen) return false;
            vars[std::string(reinterpret_cast<const char*>(d + p + 5), ln)] = idx;
            p += 5 + ln;
        }
        return true;
    }
    // Calls fn(key, keyLen, value, valueLen) for each leaf entry of the tree stored in block `treeIdx`.
    template <class F>
    void forEach(uint32_t treeIdx, F fn) const {
        const uint8_t* t; size_t tl;
        if (!block(treeIdx, t, tl) || tl < 21 || std::memcmp(t, "tree", 4) != 0) return;
        uint32_t node = be32(t + 8);
        for (int guard = 0; guard < 64; ++guard) {  // descend to the first leaf
            const uint8_t* b; size_t bl;
            if (!block(node, b, bl) || bl < 12) return;
            if (be16(b)) break;
            if (bl < 16) return;
            node = be32(b + 12);
        }
        for (int guard = 0; guard < 100000 && node; ++guard) {
            const uint8_t* b; size_t bl;
            if (!block(node, b, bl) || bl < 12) return;
            const uint16_t cnt = be16(b + 2);
            if (bl < 12 + 8u * cnt) return;
            for (uint16_t i = 0; i < cnt; ++i) {
                const uint8_t *k, *v; size_t kl, vl;
                if (block(be32(b + 16 + 8 * i), k, kl) && block(be32(b + 12 + 8 * i), v, vl)) fn(k, kl, v, vl);
            }
            node = be32(b + 4);  // forward link
        }
    }
};
}  // namespace

bool CarCatalog::load(const uint8_t* data, size_t size) {
    data_.assign(data, data + size);
    renditions_.clear();
    Bom bom{data_.data(), data_.size(), {}, {}};
    if (!bom.parse()) return false;
    auto var = [&](const char* name) -> int64_t { auto it = bom.vars.find(name); return it == bom.vars.end() ? -1 : it->second; };
    if (var("KEYFORMAT") < 0 || var("FACETKEYS") < 0 || var("RENDITIONS") < 0) return false;
    const uint8_t* kf; size_t kfl;
    if (!bom.block(static_cast<uint32_t>(var("KEYFORMAT")), kf, kfl) || kfl < 12) return false;
    const uint32_t nattr = le32(kf + 8);
    if (kfl < 12 + 4ull * nattr) return false;
    int identPos = -1;
    for (uint32_t i = 0; i < nattr; ++i)
        if (le32(kf + 12 + 4 * i) == 17) identPos = static_cast<int>(i);  // kCoreThemeIdentifierName
    if (identPos < 0) return false;
    std::map<uint16_t, std::string> facets;  // identifier -> asset name
    bom.forEach(static_cast<uint32_t>(var("FACETKEYS")), [&](const uint8_t* k, size_t kl, const uint8_t* v, size_t vl) {
        if (vl < 6) return;
        const uint16_t na = le16(v + 4);
        if (vl < 6 + 4u * na) return;
        for (uint16_t i = 0; i < na; ++i)
            if (le16(v + 6 + 4 * i) == 17) facets[le16(v + 8 + 4 * i)] = std::string(reinterpret_cast<const char*>(k), kl);
    });
    bom.forEach(static_cast<uint32_t>(var("RENDITIONS")), [&](const uint8_t* k, size_t kl, const uint8_t* v, size_t vl) {
        if (kl < 2u * (identPos + 1) || vl < 184 || std::memcmp(v, "ISTC", 4) != 0) return;
        auto f = facets.find(le16(k + 2 * identPos));
        if (f == facets.end()) return;
        if (le32(v + 36) != 10) return;  // plain image layout only (no slices / pdf / colours)
        const double scale = le32(v + 20) / 100.0;
        renditions_[f->second].push_back({scale > 0 ? scale : 1.0, static_cast<size_t>(v - data_.data()), vl});
    });
    return !renditions_.empty();
}

std::vector<std::string> CarCatalog::names() const {
    std::vector<std::string> out;
    for (const auto& [k, v] : renditions_) out.push_back(k);
    return out;
}

bool CarCatalog::image(const std::string& name0, double want, DecodedImage& out, double& scale) const {
    std::string name = name0;
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".png") == 0) name.resize(name.size() - 4);
    auto it = renditions_.find(name);
    if (it == renditions_.end()) return false;
    std::vector<Rendition> list = it->second;
    std::stable_sort(list.begin(), list.end(), [&](const Rendition& a, const Rendition& b) {
        return std::fabs(a.scale - want) < std::fabs(b.scale - want);
    });
    for (const auto& r : list)
        if (decode(r, out)) { scale = r.scale; return true; }
    return false;
}

bool CarCatalog::decode(const Rendition& r, DecodedImage& out) const {
    const uint8_t* v = data_.data() + r.off;
    const uint32_t w = le32(v + 12), h = le32(v + 16);
    if (!w || !h || w > 4096 || h > 4096) return false;
    if (std::memcmp(v + 24, "BGRA", 4) != 0 && std::memcmp(v + 24, "ARGB", 4) != 0) return false;
    const uint32_t infoLen = le32(v + 168), payloadSize = le32(v + 180);
    if (184ull + infoLen + payloadSize > r.len || payloadSize < 16) return false;
    const uint8_t* p = v + 184 + infoLen;
    if (std::memcmp(p, "MLEC", 4) != 0) return false;
    const uint32_t comp = le32(p + 8);
    std::vector<uint8_t> raw;  // decoded rows, bottom stride unknown until the first chunk is done
    auto inflateChunk = [&](const uint8_t* src, size_t n, size_t want, std::vector<uint8_t>& dst) -> bool {
        dst.assign(want, 0);
        switch (comp) {
            case 0: if (n < want) return false; std::memcpy(dst.data(), src, want); return true;
            case 2: {
                uLongf dl = static_cast<uLongf>(want);
                return uncompress(dst.data(), &dl, src, static_cast<uLong>(n)) == Z_OK && dl == want;
            }
            case 3: return lzvn_decode_buffer(dst.data(), want, src, n) == want;
            case 4: return lzfse_decode_buffer(dst.data(), want, src, n, nullptr) == want;
            default: return false;
        }
    };
    const size_t stride = static_cast<size_t>(w) * 4;
    std::vector<uint8_t> pix;
    const uint8_t* q = p + 16;
    const size_t left = payloadSize - 16;
    if (left >= 4 && std::memcmp(q, "KCBC", 4) == 0) {
        // chunked: [KCBC, version, flags, rows, length, data]... repeated
        size_t pos = 0, rowsDone = 0;
        while (rowsDone < h && pos + 20 <= left) {
            if (std::memcmp(q + pos, "KCBC", 4) != 0) return false;
            const uint32_t rows = le32(q + pos + 12), clen = le32(q + pos + 16);
            pos += 20;
            if (!rows || rowsDone + rows > h || pos + clen > left) return false;
            std::vector<uint8_t> part;
            if (!inflateChunk(q + pos, clen, stride * rows, part)) return false;
            pix.insert(pix.end(), part.begin(), part.end());
            pos += clen;
            rowsDone += rows;
        }
        if (rowsDone != h) return false;
    } else {
        const uint32_t clen = le32(p + 12);
        if (clen > left) return false;
        if (!inflateChunk(q, clen, stride * h, pix)) return false;
    }
    out.w = static_cast<int>(w);
    out.h = static_cast<int>(h);
    out.argb.assign(static_cast<size_t>(w) * h, 0);
    for (size_t i = 0; i < out.argb.size(); ++i) {  // BGRA, premultiplied -> straight ARGB
        const uint8_t* s = &pix[i * 4];
        int b = s[0], g = s[1], rr = s[2];
        const int a = s[3];
        if (a > 0 && a < 255) { b = std::min(255, b * 255 / a); g = std::min(255, g * 255 / a); rr = std::min(255, rr * 255 / a); }
        out.argb[i] = (uint32_t(a) << 24) | (uint32_t(rr) << 16) | (uint32_t(g) << 8) | uint32_t(b);
    }
    return true;
}

}  // namespace ilayer::ui
