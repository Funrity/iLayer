#include "png.h"
#include <algorithm>

#include <zlib.h>

#include <cstring>

namespace ilayer::ui {

namespace {
uint32_t be32(const uint8_t* p) { return (uint32_t{p[0]} << 24) | (uint32_t{p[1]} << 16) | (uint32_t{p[2]} << 8) | p[3]; }
int paeth(int a, int b, int c) {
    const int p = a + b - c, pa = p > a ? p - a : a - p, pb = p > b ? p - b : b - p, pc = p > c ? p - c : c - p;
    return (pa <= pb && pa <= pc) ? a : (pb <= pc ? b : c);
}
}  // namespace

bool decodePng(const uint8_t* d, size_t n, DecodedImage& out) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (n < 33 || std::memcmp(d, sig, 8) != 0) return false;
    uint32_t w = 0, h = 0;
    int depth = 0, ctype = 0, interlace = 0;
    bool cgbi = false;
    std::vector<uint8_t> idat, plte, trns;
    size_t pos = 8;
    while (pos + 12 <= n) {
        const uint32_t len = be32(d + pos);
        const char* type = reinterpret_cast<const char*>(d + pos + 4);
        if (pos + 12 + len > n) return false;
        const uint8_t* body = d + pos + 8;
        if (!std::memcmp(type, "CgBI", 4)) cgbi = true;
        else if (!std::memcmp(type, "IHDR", 4) && len >= 13) {
            w = be32(body); h = be32(body + 4);
            depth = body[8]; ctype = body[9]; interlace = body[12];
        } else if (!std::memcmp(type, "PLTE", 4)) plte.assign(body, body + len);
        else if (!std::memcmp(type, "tRNS", 4)) trns.assign(body, body + len);
        else if (!std::memcmp(type, "IDAT", 4)) idat.insert(idat.end(), body, body + len);
        else if (!std::memcmp(type, "IEND", 4)) break;
        pos += 12 + len;
    }
    if (!w || !h || w > 2048 || h > 2048 || interlace != 0 || idat.empty()) return false;
    if (depth != 8 && depth != 16) return false;
    int channels;
    switch (ctype) {
        case 0: channels = 1; break;
        case 2: channels = 3; break;
        case 3: channels = 1; if (depth != 8) return false; break;
        case 4: channels = 2; break;
        case 6: channels = 4; break;
        default: return false;
    }
    const size_t bpp = static_cast<size_t>(channels * depth / 8);
    const size_t row = static_cast<size_t>(w) * bpp;
    std::vector<uint8_t> raw((row + 1) * h);
    z_stream zs{};
    if ((cgbi ? inflateInit2(&zs, -15) : inflateInit(&zs)) != Z_OK) return false;
    zs.next_in = idat.data();
    zs.avail_in = static_cast<uInt>(idat.size());
    zs.next_out = raw.data();
    zs.avail_out = static_cast<uInt>(raw.size());
    const int zr = inflate(&zs, Z_FINISH);
    const bool full = zs.avail_out == 0;
    inflateEnd(&zs);
    if ((zr != Z_STREAM_END && zr != Z_OK && zr != Z_BUF_ERROR) || !full) return false;
    // undo the scanline filters in place
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* cur = raw.data() + y * (row + 1);
        const uint8_t f = cur[0];
        uint8_t* px = cur + 1;
        const uint8_t* up = y ? raw.data() + (y - 1) * (row + 1) + 1 : nullptr;
        for (size_t i = 0; i < row; ++i) {
            const int a = i >= bpp ? px[i - bpp] : 0, b = up ? up[i] : 0, c = (up && i >= bpp) ? up[i - bpp] : 0;
            switch (f) {
                case 0: break;
                case 1: px[i] = static_cast<uint8_t>(px[i] + a); break;
                case 2: px[i] = static_cast<uint8_t>(px[i] + b); break;
                case 3: px[i] = static_cast<uint8_t>(px[i] + ((a + b) >> 1)); break;
                case 4: px[i] = static_cast<uint8_t>(px[i] + paeth(a, b, c)); break;
                default: return false;
            }
        }
    }
    out.w = static_cast<int>(w);
    out.h = static_cast<int>(h);
    out.argb.assign(static_cast<size_t>(w) * h, 0);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* px = raw.data() + y * (row + 1) + 1;
        for (uint32_t x = 0; x < w; ++x) {
            const uint8_t* p = px + x * bpp;
            const int step = depth / 8;  // 16 bit samples: keep the high byte
            auto ch = [&](int i) { return p[i * step]; };
            int r, g, b, a = 255;
            switch (ctype) {
                case 0: r = g = b = ch(0); break;
                case 2: r = ch(0); g = ch(1); b = ch(2); break;
                case 3: {
                    const size_t idx = ch(0);
                    if (idx * 3 + 2 >= plte.size()) { r = g = b = 0; }
                    else { r = plte[idx * 3]; g = plte[idx * 3 + 1]; b = plte[idx * 3 + 2]; }
                    if (idx < trns.size()) a = trns[idx];
                    break;
                }
                case 4: r = g = b = ch(0); a = ch(1); break;
                default: r = ch(0); g = ch(1); b = ch(2); a = ch(3); break;
            }
            if (cgbi && (ctype == 6 || ctype == 2)) {
                std::swap(r, b);  // stored as BGRA
                if (ctype == 6 && a > 0 && a < 255) {  // premultiplied
                    r = std::min(255, r * 255 / a); g = std::min(255, g * 255 / a); b = std::min(255, b * 255 / a);
                }
            }
            out.argb[static_cast<size_t>(y) * w + x] = (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
        }
    }
    return true;
}

}  // namespace ilayer::ui
