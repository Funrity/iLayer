// PNG decoding for bundle images, including Apple's "CgBI" variant (raw deflate, BGRA, premultiplied) that
// every PNG inside an .ipa uses.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ilayer::ui {

struct DecodedImage {
    int w = 0, h = 0;
    std::vector<uint32_t> argb;  // straight (not premultiplied) 0xAARRGGBB
};

// 8 and 16 bit, all colour types except interlaced files and palettes below 8 bit. False when unsupported.
bool decodePng(const uint8_t* data, size_t size, DecodedImage& out);

}  // namespace ilayer::ui
