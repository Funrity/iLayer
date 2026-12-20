// Read-only ZIP / ZIP64 archive access on top of a ByteSource. Used for both
// .ipa and .ipsw files (both are ZIP archives).
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "bytes.h"

namespace ilayer::analysis {

struct ZipEntry {
    std::string name;
    uint16_t method = 0;  // 0 = stored, 8 = deflate
    uint64_t compressedSize = 0;
    uint64_t uncompressedSize = 0;
    uint64_t localHeaderOffset = 0;
};

class ZipArchive {
public:
    // Parses the central directory. Returns nullopt and sets *error on failure.
    static std::optional<ZipArchive> open(SourcePtr source, std::string* error);

    const std::vector<ZipEntry>& entries() const { return entries_; }
    const ZipEntry* find(std::string_view name) const;

    // Decompresses a whole entry into memory (stored or deflate). Fails if the
    // uncompressed size exceeds maxBytes.
    bool readAll(const ZipEntry& entry, std::vector<uint8_t>& out, uint64_t maxBytes,
                 std::string* error) const;

    // Like readAll, but stops after `maxBytes` and succeeds with a shorter
    // result when the entry is larger (used to inspect headers of big files).
    bool readPrefix(const ZipEntry& entry, std::vector<uint8_t>& out, uint64_t maxBytes,
                    std::string* error) const;

    // A ByteSource reporting the entry's full size but only able to read its
    // first `maxBytes`. Stored entries are read lazily and fully.
    SourcePtr prefixSource(const ZipEntry& entry, uint64_t maxBytes, std::string* error) const;

    // Random-access view of an entry's data; only possible for stored entries.
    SourcePtr storedData(const ZipEntry& entry, std::string* error) const;

private:
    ZipArchive() = default;
    bool inflateEntry(const ZipEntry& entry, std::vector<uint8_t>& out, uint64_t limit, bool truncate,
                      std::string* error) const;
    std::optional<uint64_t> dataOffset(const ZipEntry& entry, std::string* error) const;

    SourcePtr source_;
    std::vector<ZipEntry> entries_;
};

}  // namespace ilayer::analysis
