#include "zip.h"

#include <zlib.h>

#include <algorithm>

namespace ilayer::analysis {

namespace {

constexpr uint32_t kEocdSig = 0x06054b50;
constexpr uint32_t kZip64LocatorSig = 0x07064b50;
constexpr uint32_t kZip64EocdSig = 0x06064b50;
constexpr uint32_t kCentralSig = 0x02014b50;
constexpr uint32_t kLocalSig = 0x04034b50;
constexpr uint64_t kMaxCentralDirectory = 256ull << 20;

void setError(std::string* error, std::string message) {
    if (error) *error = std::move(message);
}

}  // namespace

std::optional<ZipArchive> ZipArchive::open(SourcePtr source, std::string* error) {
    const uint64_t total = source->size();
    if (total < 22) {
        setError(error, "file is too small to be a ZIP archive");
        return std::nullopt;
    }

    // The end-of-central-directory record is within the last 22 + 65535 bytes.
    const size_t tailLen = static_cast<size_t>(std::min<uint64_t>(total, 22 + 65535));
    const uint64_t tailOff = total - tailLen;
    auto tail = readVector(*source, tailOff, tailLen);
    if (!tail) {
        setError(error, "cannot read the end of the file");
        return std::nullopt;
    }
    std::optional<size_t> eocd;
    for (size_t i = tailLen - 22 + 1; i-- > 0;) {
        if (le32(tail->data() + i) == kEocdSig) {
            eocd = i;
            break;
        }
    }
    if (!eocd) {
        setError(error, "not a ZIP archive (end-of-central-directory record not found)");
        return std::nullopt;
    }

    const uint8_t* e = tail->data() + *eocd;
    uint64_t count = le16(e + 10);
    uint64_t cdSize = le32(e + 12);
    uint64_t cdOffset = le32(e + 16);

    const bool needs64 = count == 0xFFFF || cdSize == 0xFFFFFFFFull || cdOffset == 0xFFFFFFFFull;
    if (needs64 && *eocd >= 20 && le32(tail->data() + *eocd - 20) == kZip64LocatorSig) {
        const uint64_t z64Off = le64(tail->data() + *eocd - 20 + 8);
        auto rec = readVector(*source, z64Off, 56);
        if (rec && le32(rec->data()) == kZip64EocdSig) {
            count = le64(rec->data() + 32);
            cdSize = le64(rec->data() + 40);
            cdOffset = le64(rec->data() + 48);
        } else {
            setError(error, "damaged ZIP64 end-of-central-directory record");
            return std::nullopt;
        }
    }
    if (cdSize > kMaxCentralDirectory || cdOffset > total || cdSize > total - cdOffset) {
        setError(error, "central directory is out of range");
        return std::nullopt;
    }
    auto cd = readVector(*source, cdOffset, static_cast<size_t>(cdSize));
    if (!cd) {
        setError(error, "cannot read the central directory");
        return std::nullopt;
    }

    ZipArchive zip;
    zip.source_ = std::move(source);
    size_t pos = 0;
    while (pos + 46 <= cd->size() && zip.entries_.size() < count) {
        const uint8_t* h = cd->data() + pos;
        if (le32(h) != kCentralSig) break;
        const uint16_t nameLen = le16(h + 28);
        const uint16_t extraLen = le16(h + 30);
        const uint16_t commentLen = le16(h + 32);
        if (pos + 46 + nameLen + extraLen + commentLen > cd->size()) break;

        ZipEntry entry;
        entry.method = le16(h + 10);
        entry.compressedSize = le32(h + 20);
        entry.uncompressedSize = le32(h + 24);
        entry.localHeaderOffset = le32(h + 42);
        entry.name.assign(reinterpret_cast<const char*>(h + 46), nameLen);

        // ZIP64 extra field: holds, in this order, only those fields whose
        // 32-bit value was 0xFFFFFFFF.
        const uint8_t* x = h + 46 + nameLen;
        const uint8_t* xEnd = x + extraLen;
        while (x + 4 <= xEnd) {
            const uint16_t id = le16(x);
            const uint16_t sz = le16(x + 2);
            const uint8_t* v = x + 4;
            if (v + sz > xEnd) break;
            if (id == 1) {
                const uint8_t* vEnd = v + sz;
                if (entry.uncompressedSize == 0xFFFFFFFFull && v + 8 <= vEnd) {
                    entry.uncompressedSize = le64(v);
                    v += 8;
                }
                if (entry.compressedSize == 0xFFFFFFFFull && v + 8 <= vEnd) {
                    entry.compressedSize = le64(v);
                    v += 8;
                }
                if (entry.localHeaderOffset == 0xFFFFFFFFull && v + 8 <= vEnd) {
                    entry.localHeaderOffset = le64(v);
                }
            }
            x += 4 + sz;
        }
        zip.entries_.push_back(std::move(entry));
        pos += 46 + nameLen + extraLen + commentLen;
    }
    if (zip.entries_.empty()) {
        setError(error, "the ZIP archive has no readable entries");
        return std::nullopt;
    }
    return zip;
}

const ZipEntry* ZipArchive::find(std::string_view name) const {
    for (const auto& e : entries_) {
        if (e.name == name) return &e;
    }
    return nullptr;
}

std::optional<uint64_t> ZipArchive::dataOffset(const ZipEntry& entry, std::string* error) const {
    auto lh = readVector(*source_, entry.localHeaderOffset, 30);
    if (!lh || le32(lh->data()) != kLocalSig) {
        setError(error, "damaged local header for '" + entry.name + "'");
        return std::nullopt;
    }
    const uint64_t off = entry.localHeaderOffset + 30 + le16(lh->data() + 26) + le16(lh->data() + 28);
    if (off > source_->size() || entry.compressedSize > source_->size() - off) {
        setError(error, "entry '" + entry.name + "' extends past the end of the file");
        return std::nullopt;
    }
    return off;
}

SourcePtr ZipArchive::storedData(const ZipEntry& entry, std::string* error) const {
    if (entry.method != 0) {
        setError(error, "entry '" + entry.name + "' is compressed; random access needs a stored entry");
        return nullptr;
    }
    const auto off = dataOffset(entry, error);
    if (!off) return nullptr;
    return std::make_shared<SliceSource>(source_, *off, entry.uncompressedSize);
}

bool ZipArchive::readAll(const ZipEntry& entry, std::vector<uint8_t>& out, uint64_t maxBytes,
                         std::string* error) const {
    return inflateEntry(entry, out, maxBytes, false, error);
}

bool ZipArchive::readPrefix(const ZipEntry& entry, std::vector<uint8_t>& out, uint64_t maxBytes,
                            std::string* error) const {
    return inflateEntry(entry, out, maxBytes, true, error);
}

SourcePtr ZipArchive::prefixSource(const ZipEntry& entry, uint64_t maxBytes, std::string* error) const {
    if (entry.method == 0) return storedData(entry, error);
    std::vector<uint8_t> head;
    if (!readPrefix(entry, head, maxBytes, error)) return nullptr;
    return std::make_shared<PrefixSource>(std::move(head), entry.uncompressedSize);
}

bool ZipArchive::inflateEntry(const ZipEntry& entry, std::vector<uint8_t>& out, uint64_t limit,
                              bool truncate, std::string* error) const {
    const uint64_t maxBytes = limit;
    if (!truncate && entry.uncompressedSize > maxBytes) {
        setError(error, "entry '" + entry.name + "' is larger than the allowed limit");
        return false;
    }
    if (entry.method != 0 && entry.method != 8) {
        setError(error, "entry '" + entry.name + "' uses unsupported compression method " +
                            std::to_string(entry.method));
        return false;
    }
    const auto off = dataOffset(entry, error);
    if (!off) return false;

    if (entry.method == 0) {
        const uint64_t want = truncate ? std::min(entry.uncompressedSize, maxBytes) : entry.uncompressedSize;
        auto data = readVector(*source_, *off, static_cast<size_t>(want));
        if (!data) {
            setError(error, "cannot read entry '" + entry.name + "'");
            return false;
        }
        out = std::move(*data);
        return true;
    }

    // Deflate: stream the compressed bytes through zlib in 64 KiB pieces.
    z_stream zs{};
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
        setError(error, "zlib initialization failed");
        return false;
    }
    out.clear();
    out.reserve(static_cast<size_t>(entry.uncompressedSize));
    std::vector<uint8_t> inBuf(64 * 1024);
    std::vector<uint8_t> outBuf(64 * 1024);
    uint64_t consumed = 0;
    int rc = Z_OK;
    bool ok = true;
    bool stoppedEarly = false;
    while (rc != Z_STREAM_END) {
        if (zs.avail_in == 0) {
            const size_t chunk = static_cast<size_t>(
                std::min<uint64_t>(inBuf.size(), entry.compressedSize - consumed));
            if (chunk == 0 || !source_->read(*off + consumed, inBuf.data(), chunk)) {
                ok = false;
                break;
            }
            consumed += chunk;
            zs.next_in = inBuf.data();
            zs.avail_in = static_cast<uInt>(chunk);
        }
        zs.next_out = outBuf.data();
        zs.avail_out = static_cast<uInt>(outBuf.size());
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END) {
            ok = false;
            break;
        }
        size_t produced = outBuf.size() - zs.avail_out;
        if (out.size() + produced > maxBytes) {
            if (!truncate) {
                ok = false;
                break;
            }
            produced = static_cast<size_t>(maxBytes - out.size());
            out.insert(out.end(), outBuf.begin(), outBuf.begin() + static_cast<std::ptrdiff_t>(produced));
            stoppedEarly = true;
            break;
        }
        out.insert(out.end(), outBuf.begin(), outBuf.begin() + static_cast<std::ptrdiff_t>(produced));
    }
    inflateEnd(&zs);
    if (!ok || (!stoppedEarly && out.size() != entry.uncompressedSize)) {
        setError(error, "cannot decompress entry '" + entry.name + "'");
        out.clear();
        return false;
    }
    return true;
}

}  // namespace ilayer::analysis
