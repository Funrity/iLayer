// Apple UDIF (.dmg) disk image reader and GPT partition lookup.
//
// DmgImage exposes the *decompressed* disk (including its partition table) as
// a ByteSource, decompressing chunks lazily with a small cache. Supported chunk
// types: zero/ignore, raw, zlib and LZFSE. bzip2 and ADC chunks are reported as
// unsupported (reads touching them fail).
#pragma once

#include <array>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "bytes.h"

namespace ilayer::analysis {

class DmgImage final : public ByteSource {
public:
    struct Stats {
        uint64_t sectors = 0;
        size_t chunks = 0;
        size_t zero = 0, raw = 0, zlib = 0, lzfse = 0, bzip2 = 0, adc = 0, other = 0;
        size_t unsupportedChunks() const { return bzip2 + adc + other; }
    };

    // `image` is the container holding the .dmg (e.g. a stored ZIP entry).
    static std::shared_ptr<DmgImage> open(SourcePtr image, std::string* error);

    uint64_t size() const override { return stats_.sectors * 512; }
    bool read(uint64_t offset, void* dst, size_t len) const override;
    const Stats& stats() const { return stats_; }
    // Number of chunk reads that failed so far (corrupt or unsupported data).
    size_t failedReads() const { return failedReads_; }

private:
    struct Chunk {
        uint32_t type;
        uint64_t sector;        // first sector (512 B) in the decompressed disk
        uint64_t sectorCount;
        uint64_t dataOffset;    // offset inside the image file
        uint64_t dataLength;
    };

    DmgImage() = default;
    const std::vector<uint8_t>* loadChunk(size_t index) const;

    SourcePtr image_;
    std::vector<Chunk> chunks_;
    Stats stats_;

    struct CacheEntry {
        size_t chunk = SIZE_MAX;
        uint64_t stamp = 0;
        std::vector<uint8_t> data;
    };
    mutable std::array<CacheEntry, 16> cache_;
    mutable uint64_t clock_ = 0;
    mutable size_t failedReads_ = 0;
};

enum class PartitionKind { Apfs, HfsPlus, Other };

struct Partition {
    PartitionKind kind = PartitionKind::Other;
    uint64_t firstByte = 0;
    uint64_t byteLength = 0;
    std::string name;
};

// Reads a GUID partition table from `disk`. If there is none, looks for a bare
// APFS container (block 0) or HFS+ volume header and returns one partition.
std::vector<Partition> findPartitions(const ByteSource& disk, std::string* error);

}  // namespace ilayer::analysis
