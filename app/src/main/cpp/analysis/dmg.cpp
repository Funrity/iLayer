#include "dmg.h"

#include <zlib.h>

#include <algorithm>

#include "plist.h"
#include "third_party/lzfse/lzfse.h"

namespace ilayer::analysis {

namespace {

constexpr uint32_t kChunkZero = 0x00000000;
constexpr uint32_t kChunkRaw = 0x00000001;
constexpr uint32_t kChunkIgnore = 0x00000002;
constexpr uint32_t kChunkAdc = 0x80000004;
constexpr uint32_t kChunkZlib = 0x80000005;
constexpr uint32_t kChunkBzip2 = 0x80000006;
constexpr uint32_t kChunkLzfse = 0x80000007;
constexpr uint32_t kChunkComment = 0x7FFFFFFE;
constexpr uint32_t kChunkTerminator = 0xFFFFFFFF;

constexpr uint64_t kMaxChunkBytes = 64ull << 20;   // sanity limit per chunk
constexpr uint64_t kMaxPlistBytes = 64ull << 20;

void setError(std::string* e, std::string m) {
    if (e) *e = std::move(m);
}

}  // namespace

std::shared_ptr<DmgImage> DmgImage::open(SourcePtr image, std::string* error) {
    const uint64_t total = image->size();
    uint8_t koly[512];
    if (total < 512 || !image->read(total - 512, koly, 512) || std::memcmp(koly, "koly", 4) != 0) {
        setError(error, "not a UDIF disk image (no 'koly' trailer)");
        return nullptr;
    }
    const uint64_t dataFork = be64(koly + 24);
    const uint64_t xmlOffset = be64(koly + 216);
    const uint64_t xmlLength = be64(koly + 224);
    const uint64_t sectorCount = be64(koly + 492);
    if (xmlLength == 0 || xmlLength > kMaxPlistBytes || xmlOffset > total || xmlLength > total - xmlOffset) {
        setError(error, "disk image has a missing or invalid resource plist");
        return nullptr;
    }
    auto xml = readVector(*image, xmlOffset, static_cast<size_t>(xmlLength));
    if (!xml) {
        setError(error, "cannot read the disk image resource plist");
        return nullptr;
    }
    Plist root;
    std::string perr;
    if (!parsePlist(xml->data(), xml->size(), root, &perr)) {
        setError(error, "cannot parse the disk image resource plist: " + perr);
        return nullptr;
    }
    const Plist* fork = root.get("resource-fork");
    const Plist* blkx = fork ? fork->get("blkx") : nullptr;
    if (!blkx || !blkx->isArray()) {
        setError(error, "disk image has no 'blkx' block map");
        return nullptr;
    }

    std::shared_ptr<DmgImage> dmg(new DmgImage());
    dmg->image_ = image;
    dmg->stats_.sectors = sectorCount;

    for (const Plist& table : blkx->items) {
        const Plist* data = table.get("Data");
        if (!data || data->type != Plist::Type::Data || data->text.size() < 204) continue;
        const auto* b = reinterpret_cast<const uint8_t*>(data->text.data());
        if (std::memcmp(b, "mish", 4) != 0) continue;
        const uint64_t firstSector = be64(b + 8);
        const uint64_t dataOffset = be64(b + 24);
        const uint32_t count = be32(b + 200);
        for (uint32_t i = 0; i < count && 204 + (static_cast<size_t>(i) + 1) * 40 <= data->text.size(); ++i) {
            const uint8_t* e = b + 204 + static_cast<size_t>(i) * 40;
            Chunk c;
            c.type = be32(e);
            if (c.type == kChunkTerminator || c.type == kChunkComment) continue;
            c.sector = firstSector + be64(e + 8);
            c.sectorCount = be64(e + 16);
            c.dataOffset = dataFork + dataOffset + be64(e + 24);
            c.dataLength = be64(e + 32);
            if (c.sectorCount == 0 || c.sectorCount * 512 > kMaxChunkBytes) continue;
            Stats& s = dmg->stats_;
            switch (c.type) {
                case kChunkZero:
                case kChunkIgnore: ++s.zero; break;
                case kChunkRaw: ++s.raw; break;
                case kChunkZlib: ++s.zlib; break;
                case kChunkLzfse: ++s.lzfse; break;
                case kChunkBzip2: ++s.bzip2; break;
                case kChunkAdc: ++s.adc; break;
                default: ++s.other; break;
            }
            dmg->chunks_.push_back(c);
        }
    }
    if (dmg->chunks_.empty()) {
        setError(error, "disk image contains no data chunks");
        return nullptr;
    }
    std::sort(dmg->chunks_.begin(), dmg->chunks_.end(),
              [](const Chunk& a, const Chunk& b) { return a.sector < b.sector; });
    dmg->stats_.chunks = dmg->chunks_.size();
    return dmg;
}

const std::vector<uint8_t>* DmgImage::loadChunk(size_t index) const {
    for (auto& entry : cache_) {
        if (entry.chunk == index) {
            entry.stamp = ++clock_;
            return &entry.data;
        }
    }
    const Chunk& c = chunks_[index];
    const size_t outLen = static_cast<size_t>(c.sectorCount * 512);
    std::vector<uint8_t> out(outLen);

    bool ok = true;
    switch (c.type) {
        case kChunkZero:
        case kChunkIgnore:
            break;  // already zero
        case kChunkRaw:
            ok = c.dataLength >= outLen && image_->read(c.dataOffset, out.data(), outLen);
            break;
        case kChunkZlib:
        case kChunkLzfse: {
            if (c.dataLength == 0 || c.dataLength > kMaxChunkBytes) {
                ok = false;
                break;
            }
            auto packed = readVector(*image_, c.dataOffset, static_cast<size_t>(c.dataLength));
            if (!packed) {
                ok = false;
                break;
            }
            if (c.type == kChunkZlib) {
                uLongf destLen = static_cast<uLongf>(outLen);
                ok = uncompress(out.data(), &destLen, packed->data(), static_cast<uLong>(packed->size())) == Z_OK &&
                     destLen == outLen;
            } else {
                ok = lzfse_decode_buffer(out.data(), outLen, packed->data(), packed->size(), nullptr) == outLen;
            }
            break;
        }
        default:
            ok = false;  // bzip2 / ADC / unknown
            break;
    }
    if (!ok) {
        ++failedReads_;
        return nullptr;
    }

    CacheEntry* victim = &cache_[0];
    for (auto& entry : cache_) {
        if (entry.chunk == SIZE_MAX) {
            victim = &entry;
            break;
        }
        if (entry.stamp < victim->stamp) victim = &entry;
    }
    victim->chunk = index;
    victim->stamp = ++clock_;
    victim->data = std::move(out);
    return &victim->data;
}

bool DmgImage::read(uint64_t offset, void* dst, size_t len) const {
    if (offset > size() || len > size() - offset) return false;
    auto* out = static_cast<uint8_t*>(dst);
    while (len > 0) {
        const uint64_t sector = offset / 512;
        // Last chunk whose first sector is <= sector.
        size_t lo = 0, hi = chunks_.size();
        while (hi - lo > 1) {
            const size_t mid = (lo + hi) / 2;
            if (chunks_[mid].sector <= sector) lo = mid;
            else hi = mid;
        }
        const Chunk& c = chunks_[lo];
        size_t take;
        if (sector < c.sector || sector >= c.sector + c.sectorCount) {
            // Not covered by any chunk: a hole, reads as zeros.
            take = std::min<size_t>(len, 512 - static_cast<size_t>(offset % 512));
            std::memset(out, 0, take);
        } else {
            const std::vector<uint8_t>* data = loadChunk(lo);
            if (!data) return false;
            const uint64_t within = offset - c.sector * 512;
            take = static_cast<size_t>(std::min<uint64_t>(len, data->size() - within));
            std::memcpy(out, data->data() + within, take);
        }
        out += take;
        offset += take;
        len -= take;
    }
    return true;
}

// ---------------------------------------------------------------- GPT ------

namespace {

bool guidEquals(const uint8_t* g, std::initializer_list<uint8_t> expected) {
    size_t i = 0;
    for (uint8_t b : expected) {
        if (g[i++] != b) return false;
    }
    return true;
}

// On-disk (mixed-endian) bytes of 7C3457EF-0000-11AA-AA11-00306543ECAC
bool isApfsGuid(const uint8_t* g) {
    return guidEquals(g, {0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11, 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC});
}
// 48465300-0000-11AA-AA11-00306543ECAC (HFS+)
bool isHfsGuid(const uint8_t* g) {
    return guidEquals(g, {0x00, 0x53, 0x46, 0x48, 0x00, 0x00, 0xAA, 0x11, 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC});
}

std::string utf16leToAscii(const uint8_t* p, size_t units) {
    std::string s;
    for (size_t i = 0; i < units; ++i) {
        const uint16_t u = le16(p + i * 2);
        if (u == 0) break;
        s.push_back(u < 0x80 ? static_cast<char>(u) : '?');
    }
    return s;
}

}  // namespace

std::vector<Partition> findPartitions(const ByteSource& disk, std::string* error) {
    std::vector<Partition> result;
    uint8_t hdr[512];
    if (disk.size() >= 1024 && disk.read(512, hdr, 512) && std::memcmp(hdr, "EFI PART", 8) == 0) {
        const uint64_t entriesLba = le64(hdr + 72);
        const uint32_t count = le32(hdr + 80);
        const uint32_t entrySize = le32(hdr + 84);
        if (entrySize < 128 || entrySize > 4096 || count == 0 || count > 256) {
            setError(error, "invalid GPT header");
            return result;
        }
        auto table = readVector(disk, entriesLba * 512, static_cast<size_t>(count) * entrySize);
        if (!table) {
            setError(error, "cannot read the GPT partition entries");
            return result;
        }
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* e = table->data() + static_cast<size_t>(i) * entrySize;
            bool empty = true;
            for (int k = 0; k < 16; ++k) empty = empty && e[k] == 0;
            if (empty) continue;
            const uint64_t first = le64(e + 32);
            const uint64_t last = le64(e + 40);
            if (last < first) continue;
            Partition p;
            p.kind = isApfsGuid(e) ? PartitionKind::Apfs : isHfsGuid(e) ? PartitionKind::HfsPlus : PartitionKind::Other;
            p.firstByte = first * 512;
            p.byteLength = (last - first + 1) * 512;
            p.name = utf16leToAscii(e + 56, 36);
            result.push_back(std::move(p));
        }
        return result;
    }

    // No GPT: maybe a bare filesystem.
    uint8_t block0[2048];
    if (disk.size() >= sizeof(block0) && disk.read(0, block0, sizeof(block0))) {
        Partition p;
        p.byteLength = disk.size();
        if (std::memcmp(block0 + 32, "NXSB", 4) == 0) {
            p.kind = PartitionKind::Apfs;
            result.push_back(p);
        } else if (block0[1024] == 'H' && (block0[1025] == '+' || block0[1025] == 'X')) {
            p.kind = PartitionKind::HfsPlus;
            result.push_back(p);
        }
    }
    if (result.empty()) setError(error, "no partition table or recognizable filesystem");
    return result;
}

}  // namespace ilayer::analysis
