// Reader for compiled asset catalogs (Assets.car, a BOM store of CoreUI renditions).
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "png.h"

namespace ilayer::ui {

class CarCatalog {
public:
    // Parses the catalog; the bytes are copied. False when it is not a readable BOM store.
    bool load(const uint8_t* data, size_t size);
    // Image `name` (an asset name, with or without ".png"), preferring `wantScale` and then the nearest one.
    // `scale` receives the scale of the rendition that was used.
    bool image(const std::string& name, double wantScale, DecodedImage& out, double& scale) const;
    size_t imageCount() const { return renditions_.size(); }
    std::vector<std::string> names() const;

private:
    struct Rendition {
        double scale;
        size_t off, len;  // CSI block inside data_
    };
    bool decode(const Rendition& r, DecodedImage& out) const;
    std::vector<uint8_t> data_;
    std::map<std::string, std::vector<Rendition>> renditions_;
};

}  // namespace ilayer::ui
