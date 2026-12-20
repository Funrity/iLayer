#include "apfs.h"

#include <zlib.h>

#include <strings.h>

#include <cstdio>
#include <algorithm>

// Provided by the vendored LZFSE sources (plain C).
extern "C" size_t lzvn_decode_buffer(void* dst, size_t dst_size, const void* src, size_t src_size);
extern "C" size_t lzfse_decode_buffer(uint8_t* dst, size_t dst_size, const uint8_t* src, size_t src_size, void* scratch);

namespace ilayer::analysis {

namespace {

constexpr uint64_t kObjIdMask = 0x0FFFFFFFFFFFFFFFull;
constexpr uint8_t kTypeInode = 3;
constexpr uint8_t kTypeXattr = 4;
constexpr uint8_t kTypeFileExtent = 8;
constexpr uint8_t kTypeDirRec = 9;
constexpr uint64_t kRootDirId = 2;

constexpr uint16_t kNodeRoot = 0x1;
constexpr uint16_t kNodeLeaf = 0x2;
constexpr uint16_t kNodeFixed = 0x4;
constexpr size_t kBtreeInfoSize = 40;
constexpr size_t kNodeHeader = 56;

constexpr size_t kMaxCachedNodes = 1024;
constexpr int kMaxTreeDepth = 16;
constexpr uint64_t kMaxExtentList = 1u << 20;

void setError(std::string* e, std::string m) {
    if (e) *e = std::move(m);
}

// Fletcher-64 as used by APFS object checksums (covers bytes 8..end).
uint64_t fletcher64(const uint8_t* block, size_t size) {
    uint64_t sum1 = 0, sum2 = 0;
    for (size_t i = 8; i + 4 <= size; i += 4) {
        sum1 = (sum1 + le32(block + i)) % 0xFFFFFFFFull;
        sum2 = (sum2 + sum1) % 0xFFFFFFFFull;
    }
    const uint64_t c1 = 0xFFFFFFFFull - ((sum1 + sum2) % 0xFFFFFFFFull);
    const uint64_t c2 = 0xFFFFFFFFull - ((sum1 + c1) % 0xFFFFFFFFull);
    return (c2 << 32) | c1;
}

bool checksumOk(const std::vector<uint8_t>& block) {
    return block.size() >= 16 && le64(block.data()) == fletcher64(block.data(), block.size());
}

std::string cString(const uint8_t* p, size_t maxLen) {
    size_t n = 0;
    while (n < maxLen && p[n] != 0) ++n;
    return std::string(reinterpret_cast<const char*>(p), n);
}

struct FileExtent {
    uint64_t logical, length, phys;
};

// Lazily reads a file's data from its extents.
class ExtentSource final : public ByteSource {
public:
    ExtentSource(SourcePtr part, uint32_t blockSize, std::vector<FileExtent> extents, uint64_t size)
        : part_(std::move(part)), blockSize_(blockSize), extents_(std::move(extents)), size_(size) {}

    uint64_t size() const override { return size_; }

    bool read(uint64_t offset, void* dst, size_t len) const override {
        if (offset > size_ || len > size_ - offset) return false;
        auto* out = static_cast<uint8_t*>(dst);
        while (len > 0) {
            // Last extent starting at or before `offset`.
            size_t lo = 0, hi = extents_.size();
            while (lo < hi) {
                const size_t mid = (lo + hi) / 2;
                if (extents_[mid].logical <= offset) lo = mid + 1;
                else hi = mid;
            }
            size_t take;
            const FileExtent* ext = lo > 0 ? &extents_[lo - 1] : nullptr;
            if (ext && offset < ext->logical + ext->length) {
                const uint64_t within = offset - ext->logical;
                take = static_cast<size_t>(std::min<uint64_t>(len, ext->length - within));
                if (ext->phys == 0) {
                    std::memset(out, 0, take);
                } else if (!part_->read(ext->phys * blockSize_ + within, out, take)) {
                    return false;
                }
            } else {
                // Hole: zeros until the next extent (or the end of the request).
                const uint64_t next = lo < extents_.size() ? extents_[lo].logical : offset + len;
                take = static_cast<size_t>(std::min<uint64_t>(len, next - offset));
                std::memset(out, 0, take);
            }
            out += take;
            offset += take;
            len -= take;
        }
        return true;
    }

private:
    SourcePtr part_;
    uint32_t blockSize_;
    std::vector<FileExtent> extents_;
    uint64_t size_;
};

}  // namespace

// --------------------------------------------------------------- nodes -----

struct ApfsVolume::Node {
    std::vector<uint8_t> data;
    uint16_t flags = 0;
    uint16_t level = 0;
    uint32_t nkeys = 0;
    size_t tocStart = 0;
    size_t keyBase = 0;
    size_t valEnd = 0;

    bool leaf() const { return (flags & kNodeLeaf) != 0; }
    bool fixed() const { return (flags & kNodeFixed) != 0; }
    bool root() const { return (flags & kNodeRoot) != 0; }

    // Locates entry i. fixedKey/fixedVal give the sizes for fixed-size trees.
    bool entry(uint32_t i, const Tree& tree, const uint8_t*& k, size_t& klen, const uint8_t*& v,
               size_t& vlen) const {
        if (i >= nkeys) return false;
        size_t koff, voff;
        if (fixed()) {
            const uint8_t* t = data.data() + tocStart + static_cast<size_t>(i) * 4;
            koff = le16(t);
            voff = le16(t + 2);
            klen = tree.fixedKey;
            vlen = leaf() ? tree.fixedVal : 8;
        } else {
            const uint8_t* t = data.data() + tocStart + static_cast<size_t>(i) * 8;
            koff = le16(t);
            klen = le16(t + 2);
            voff = le16(t + 4);
            vlen = le16(t + 6);
        }
        if (keyBase + koff + klen > data.size()) return false;
        k = data.data() + keyBase + koff;
        if (voff == 0xFFFF) {
            v = nullptr;
            vlen = 0;
            return true;
        }
        if (voff > valEnd || valEnd - voff + vlen > data.size()) return false;
        v = data.data() + (valEnd - voff);
        return true;
    }
};

std::shared_ptr<ApfsVolume::Node> ApfsVolume::readNode(uint64_t paddr) {
    auto it = nodes_.find(paddr);
    if (it != nodes_.end()) return it->second;

    auto block = readVector(*part_, paddr * blockSize_, blockSize_);
    if (!block) {
        ++readErrors_;
        return nullptr;
    }
    const uint16_t objType = static_cast<uint16_t>(le32(block->data() + 24) & 0xFFFF);
    if (objType != 2 && objType != 3) {  // BTREE_ROOT / BTREE_NODE
        ++readErrors_;
        return nullptr;
    }
    auto node = std::make_shared<Node>();
    node->data = std::move(*block);
    const uint8_t* d = node->data.data();
    node->flags = le16(d + 32);
    node->level = le16(d + 34);
    node->nkeys = le32(d + 36);
    const size_t tocOff = le16(d + 40);
    const size_t tocLen = le16(d + 42);
    node->tocStart = kNodeHeader + tocOff;
    node->keyBase = node->tocStart + tocLen;
    node->valEnd = node->data.size() - (node->root() ? kBtreeInfoSize : 0);
    const size_t entrySize = node->fixed() ? 4 : 8;
    if (node->nkeys > node->data.size() / entrySize ||
        node->tocStart + static_cast<size_t>(node->nkeys) * entrySize > node->data.size() ||
        node->keyBase > node->valEnd) {
        ++readErrors_;
        return nullptr;
    }
    if (nodes_.size() >= kMaxCachedNodes) nodes_.clear();
    nodes_[paddr] = node;
    return node;
}

std::optional<ApfsVolume::Tree> ApfsVolume::openTree(uint64_t rootPaddr) {
    auto node = readNode(rootPaddr);
    if (!node || !node->root()) return std::nullopt;
    Tree t;
    t.rootPaddr = rootPaddr;
    const uint8_t* info = node->data.data() + node->data.size() - kBtreeInfoSize;
    t.fixedKey = le32(info + 8);
    t.fixedVal = le32(info + 12);
    return t;
}

// Object map lookup: newest mapping for `oid` with xid <= the container xid.
std::optional<uint64_t> ApfsVolume::omapLookup(const Tree& omap, uint64_t oid) {
    uint64_t paddr = omap.rootPaddr;
    for (int depth = 0; depth < kMaxTreeDepth; ++depth) {
        auto node = readNode(paddr);
        if (!node) return std::nullopt;
        int best = -1;
        for (uint32_t i = 0; i < node->nkeys; ++i) {
            const uint8_t *k, *v;
            size_t kl, vl;
            if (!node->entry(i, omap, k, kl, v, vl) || kl < 16) return std::nullopt;
            const uint64_t ko = le64(k), kx = le64(k + 8);
            if (ko < oid || (ko == oid && kx <= xid_)) best = static_cast<int>(i);
            else break;
        }
        if (best < 0) return std::nullopt;
        const uint8_t *k, *v;
        size_t kl, vl;
        if (!node->entry(static_cast<uint32_t>(best), omap, k, kl, v, vl) || !v) return std::nullopt;
        if (node->leaf()) {
            if (le64(k) != oid || vl < 16) return std::nullopt;
            if (le32(v) & 1) return std::nullopt;  // OMAP_VAL_DELETED
            return le64(v + 8);
        }
        if (vl < 8) return std::nullopt;
        paddr = le64(v);
    }
    return std::nullopt;
}

std::optional<uint64_t> ApfsVolume::volumeOmapLookup(uint64_t oid) {
    auto it = omapCache_.find(oid);
    if (it != omapCache_.end()) return it->second;
    const auto p = omapLookup(volumeOmap_, oid);
    if (p) omapCache_[oid] = *p;
    return p;
}

// ------------------------------------------------------------ fs-tree scan --

namespace {
struct KeyPair {
    uint64_t oid;
    uint8_t type;
};
KeyPair pairOf(const uint8_t* key) {
    const uint64_t hdr = le64(key);
    return {hdr & kObjIdMask, static_cast<uint8_t>(hdr >> 60)};
}
int comparePair(const KeyPair& a, const KeyPair& b) {
    if (a.oid != b.oid) return a.oid < b.oid ? -1 : 1;
    if (a.type != b.type) return a.type < b.type ? -1 : 1;
    return 0;
}
}  // namespace

bool ApfsVolume::scanNode(const Node& node, uint64_t oid, uint8_t type, int depth, const ScanFn& fn,
                          bool& stop) {
    if (depth > kMaxTreeDepth) return false;
    const KeyPair target{oid, type};
    for (uint32_t i = 0; i < node.nkeys && !stop; ++i) {
        const uint8_t *k, *v;
        size_t kl, vl;
        if (!node.entry(i, fsTree_, k, kl, v, vl) || kl < 8) return false;
        const int c = comparePair(pairOf(k), target);
        if (node.leaf()) {
            if (c > 0) return true;  // sorted: nothing further can match
            if (c == 0 && !fn(k, kl, v, vl)) stop = true;
            continue;
        }
        // Interior entry: its key is the minimum of its child's range.
        if (c > 0) return true;
        bool mayContain = true;
        if (i + 1 < node.nkeys) {
            const uint8_t *k2, *v2;
            size_t kl2, vl2;
            if (!node.entry(i + 1, fsTree_, k2, kl2, v2, vl2) || kl2 < 8) return false;
            mayContain = comparePair(pairOf(k2), target) >= 0;
        }
        if (!mayContain) continue;
        if (!v || vl < 8) return false;
        const auto childPaddr = volumeOmapLookup(le64(v));
        if (!childPaddr) return false;
        const auto child = readNode(*childPaddr);
        if (!child) return false;
        if (!scanNode(*child, oid, type, depth + 1, fn, stop)) return false;
    }
    return true;
}

bool ApfsVolume::scan(uint64_t oid, uint8_t type, const ScanFn& fn) {
    const auto root = readNode(fsTree_.rootPaddr);
    if (!root) return false;
    bool stop = false;
    return scanNode(*root, oid, type, 0, fn, stop);
}

// ------------------------------------------------------------------ open ---

std::shared_ptr<ApfsVolume> ApfsVolume::open(SourcePtr partition, std::string* error) {
    std::shared_ptr<ApfsVolume> vol(new ApfsVolume());
    vol->part_ = partition;

    auto probe = readVector(*partition, 0, 4096);
    if (!probe || std::memcmp(probe->data() + 32, "NXSB", 4) != 0) {
        setError(error, "no APFS container signature (NXSB) at the start of the partition; the image may be "
                        "encrypted or use another filesystem");
        return nullptr;
    }
    const uint32_t blockSize = le32(probe->data() + 36);
    if (blockSize < 4096 || blockSize > 65536 || (blockSize & (blockSize - 1)) != 0) {
        setError(error, "unsupported APFS block size " + std::to_string(blockSize));
        return nullptr;
    }
    vol->blockSize_ = blockSize;
    vol->info_.blockSize = blockSize;

    auto block0 = readVector(*partition, 0, blockSize);
    if (!block0) {
        setError(error, "cannot read the APFS superblock");
        return nullptr;
    }

    // Choose the newest valid checkpoint superblock; fall back to block 0.
    std::vector<uint8_t> best = *block0;
    bool bestVerified = checksumOk(best);
    const int64_t descBase = static_cast<int64_t>(le64(block0->data() + 112));
    const uint32_t descBlocks = le32(block0->data() + 104) & 0x7FFFFFFF;
    if (descBase >= 0 && descBlocks > 0 && descBlocks <= 8192) {
        for (uint32_t i = 0; i < descBlocks; ++i) {
            auto b = readVector(*partition, (static_cast<uint64_t>(descBase) + i) * blockSize, blockSize);
            if (!b) break;
            if ((le32(b->data() + 24) & 0xFFFF) != 1 || std::memcmp(b->data() + 32, "NXSB", 4) != 0) continue;
            if (!checksumOk(*b)) continue;
            if (!bestVerified || le64(b->data() + 16) > le64(best.data() + 16)) {
                best = std::move(*b);
                bestVerified = true;
            }
        }
    }
    vol->info_.superblockChecksumOk = bestVerified;
    vol->xid_ = le64(best.data() + 16);
    vol->info_.xid = vol->xid_;

    const uint64_t omapOid = le64(best.data() + 160);
    const uint32_t maxFs = std::min<uint32_t>(le32(best.data() + 180), 100);
    uint64_t firstFsOid = 0;
    for (uint32_t i = 0; i < maxFs; ++i) {
        const uint64_t oid = le64(best.data() + 184 + 8ull * i);
        if (oid == 0) continue;
        ++vol->info_.volumeCount;
        if (firstFsOid == 0) firstFsOid = oid;
    }
    if (firstFsOid == 0) {
        setError(error, "the APFS container holds no volumes");
        return nullptr;
    }

    auto omapBlock = readVector(*partition, omapOid * blockSize, blockSize);
    if (!omapBlock) {
        setError(error, "cannot read the container object map");
        return nullptr;
    }
    auto cTree = vol->openTree(le64(omapBlock->data() + 48));
    if (!cTree) {
        setError(error, "cannot open the container object map tree");
        return nullptr;
    }
    vol->containerOmap_ = *cTree;

    const auto volPaddr = vol->omapLookup(vol->containerOmap_, firstFsOid);
    if (!volPaddr) {
        setError(error, "the first volume is not present in the container object map");
        return nullptr;
    }
    auto sb = readVector(*partition, *volPaddr * blockSize, blockSize);
    if (!sb || std::memcmp(sb->data() + 32, "APSB", 4) != 0) {
        setError(error, "the volume superblock (APSB) is missing or unreadable");
        return nullptr;
    }
    const uint8_t* s = sb->data();
    Info& info = vol->info_;
    info.incompatFeatures = le64(s + 56);
    info.flags = le64(s + 264);
    info.numFiles = le64(s + 184);
    info.numDirs = le64(s + 192);
    info.numSymlinks = le64(s + 200);
    info.role = le16(s + 964);
    info.name = cString(s + 704, 256);
    info.caseInsensitive = (info.incompatFeatures & 0x1) != 0;
    info.hashedNames = (info.incompatFeatures & (0x1 | 0x8)) != 0;
    info.flaggedUnencrypted = (info.flags & 0x1) != 0;

    auto vomapBlock = readVector(*partition, le64(s + 128) * blockSize, blockSize);
    if (!vomapBlock) {
        setError(error, "cannot read the volume object map");
        return nullptr;
    }
    auto vTree = vol->openTree(le64(vomapBlock->data() + 48));
    if (!vTree) {
        setError(error, "cannot open the volume object map tree");
        return nullptr;
    }
    vol->volumeOmap_ = *vTree;

    const auto rootPaddr = vol->volumeOmapLookup(le64(s + 136));
    if (!rootPaddr) {
        setError(error, "the filesystem tree root is not in the volume object map");
        return nullptr;
    }
    auto fsTree = vol->openTree(*rootPaddr);
    if (!fsTree) {
        setError(error, "cannot open the filesystem tree");
        return nullptr;
    }
    vol->fsTree_ = *fsTree;
    return vol;
}

// -------------------------------------------------------- inodes and files --

std::optional<ApfsStat> ApfsVolume::stat(uint64_t id) {
    std::optional<ApfsStat> result;
    scan(id, kTypeInode, [&](const uint8_t*, size_t, const uint8_t* v, size_t vl) {
        if (!v || vl < 92) return false;
        ApfsStat st;
        st.id = id;
        st.parent = le64(v);
        st.dataId = le64(v + 8);
        st.bsdFlags = le32(v + 68);
        st.mode = le16(v + 80);
        st.size = le64(v + 84);  // uncompressed_size (valid for compressed files)
        bool haveDstream = false;
        // Extended fields: blob header, then x_field_t[], then 8-byte aligned data.
        if (vl >= 96) {
            const unsigned num = le16(v + 92);
            size_t hdr = 96;
            size_t data = hdr + 4ull * num;
            for (unsigned i = 0; i < num && hdr + 4 <= vl; ++i, hdr += 4) {
                const uint8_t xType = v[hdr];
                const size_t xSize = le16(v + hdr + 2);
                if (data + xSize > vl) break;
                if (xType == 8 && xSize >= 8 && !st.compressed()) {  // INO_EXT_TYPE_DSTREAM
                    st.size = le64(v + data);
                    haveDstream = true;
                }
                data += (xSize + 7) & ~static_cast<size_t>(7);
            }
        }
        if (!st.compressed() && !haveDstream && !st.isRegular()) st.size = 0;
        result = st;
        return false;
    });
    return result;
}

bool ApfsVolume::listDir(uint64_t dirId, std::vector<ApfsDirEntry>& out, size_t maxEntries) {
    auto cached = dirCache_.find(dirId);
    if (cached != dirCache_.end()) {
        out = cached->second;
        return true;
    }
    out.clear();
    const bool ok = scan(dirId, kTypeDirRec, [&](const uint8_t* k, size_t kl, const uint8_t* v, size_t vl) {
        if (!v || vl < 18 || kl < 11) return true;
        // Hashed key: hdr, u32 (len:10 | hash:22), name. Plain key: hdr, u16 len, name.
        size_t nameOff = 0, nameLen = 0;
        if (kl >= 12) {
            const size_t len = le32(k + 8) & 0x3FF;
            if (12 + len == kl) {
                nameOff = 12;
                nameLen = len;
            }
        }
        if (nameOff == 0) {
            const size_t len = le16(k + 8);
            if (10 + len == kl) {
                nameOff = 10;
                nameLen = len;
            } else {
                return true;  // unrecognized layout
            }
        }
        ApfsDirEntry e;
        e.name = cString(k + nameOff, nameLen);
        e.id = le64(v);
        e.type = static_cast<uint8_t>(le16(v + 16) & 0xF);
        out.push_back(std::move(e));
        return out.size() < maxEntries;
    });
    if (ok && dirCache_.size() < 64) dirCache_[dirId] = out;
    return ok;
}

bool ApfsVolume::readExtents(uint64_t dataId, std::vector<Extent>& list) {
    list.clear();
    bool tooMany = false;
    const bool ok = scan(dataId, kTypeFileExtent, [&](const uint8_t* k, size_t kl, const uint8_t* v, size_t vl) {
        if (kl < 16 || !v || vl < 16) return true;
        if (list.size() >= kMaxExtentList) {
            tooMany = true;
            return false;
        }
        Extent e;
        e.logical = le64(k + 8);
        e.length = le64(v) & 0x00FFFFFFFFFFFFFFull;
        e.phys = le64(v + 8);
        list.push_back(e);
        return true;
    });
    return ok && !tooMany;
}

bool ApfsVolume::getXattr(uint64_t id, std::string_view name, std::vector<uint8_t>& out, uint64_t maxBytes) {
    bool found = false, ok = true;
    scan(id, kTypeXattr, [&](const uint8_t* k, size_t kl, const uint8_t* v, size_t vl) {
        if (kl < 10 || !v || vl < 4) return true;
        const size_t nameLen = le16(k + 8);
        if (10 + nameLen > kl) return true;
        if (cString(k + 10, nameLen) != name) return true;
        found = true;
        const uint16_t flags = le16(v);
        const size_t xlen = le16(v + 2);
        if (4 + xlen > vl) {
            ok = false;
        } else if (flags & 0x2) {  // embedded
            if (xlen > maxBytes) ok = false;
            else out.assign(v + 4, v + 4 + xlen);
        } else if ((flags & 0x1) && xlen >= 16) {  // stored in its own data stream
            const uint64_t objId = le64(v + 4);
            const uint64_t size = le64(v + 12);
            std::vector<Extent> ex;
            if (size > maxBytes || !readExtents(objId, ex)) {
                ok = false;
            } else {
                std::vector<FileExtent> fe;
                for (const auto& e : ex) fe.push_back({e.logical, e.length, e.phys});
                ExtentSource src(part_, blockSize_, std::move(fe), size);
                auto data = readVector(src, 0, static_cast<size_t>(size));
                if (data) out = std::move(*data);
                else ok = false;
            }
        } else {
            ok = false;
        }
        return false;
    });
    return found && ok;
}

bool ApfsVolume::readSymlink(uint64_t id, std::string& target) {
    std::vector<uint8_t> data;
    if (!getXattr(id, "com.apple.fs.symlink", data, 4096)) return false;
    target = cString(data.data(), data.size());
    return !target.empty();
}

std::optional<uint64_t> ApfsVolume::resolve(std::string_view path, bool followFinal) {
    auto split = [](std::string_view p, std::vector<std::string>& stack) {
        // Push components in reverse so back() is the next one.
        std::vector<std::string> parts;
        size_t i = 0;
        while (i <= p.size()) {
            size_t j = p.find('/', i);
            if (j == std::string_view::npos) j = p.size();
            if (j > i) parts.emplace_back(p.substr(i, j - i));
            i = j + 1;
        }
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) stack.push_back(*it);
    };

    std::vector<std::string> pending;
    split(path, pending);
    uint64_t cur = kRootDirId;
    int hops = 0;
    std::vector<ApfsDirEntry> entries;
    while (!pending.empty()) {
        const std::string comp = std::move(pending.back());
        pending.pop_back();
        if (comp == ".") continue;
        if (comp == "..") {
            if (cur != kRootDirId) {
                const auto st = stat(cur);
                if (!st) return std::nullopt;
                cur = st->parent;
            }
            continue;
        }
        if (!listDir(cur, entries)) return std::nullopt;
        const ApfsDirEntry* hit = nullptr;
        for (const auto& e : entries) {
            if (info_.caseInsensitive ? strcasecmp(e.name.c_str(), comp.c_str()) == 0 : e.name == comp) {
                hit = &e;
                break;
            }
        }
        if (!hit) return std::nullopt;
        if (hit->type == 10 && (followFinal || !pending.empty())) {  // DT_LNK
            std::string target;
            if (++hops > 16 || !readSymlink(hit->id, target)) return std::nullopt;
            if (target[0] == '/') cur = kRootDirId;
            split(target, pending);
            continue;
        }
        cur = hit->id;
    }
    return cur;
}

namespace {

uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }

// Decodes one 64 KiB decmpfs block. `kind`: 4 = zlib, 8 = lzvn, 12 = lzfse.
bool decodeBlock(uint32_t kind, const uint8_t* src, size_t n, uint8_t* dst, size_t want) {
    if (n == 0) return false;
    if (kind == 4) {
        if ((src[0] & 0x0F) == 0x0F) return n - 1 >= want && (std::memcpy(dst, src + 1, want), true);
        uLongf dl = static_cast<uLongf>(want);
        return uncompress(dst, &dl, src, static_cast<uLong>(n)) == Z_OK && dl == want;
    }
    if (src[0] == 0x06) return n - 1 >= want && (std::memcpy(dst, src + 1, want), true);
    if (kind == 8) return lzvn_decode_buffer(dst, want, src, n) == want;
    return lzfse_decode_buffer(dst, want, src, n, nullptr) == want;
}

// Block layouts of Apple's compressed-file resource fork (all offsets validated).
bool decodeResourceFork(uint32_t type, const std::vector<uint8_t>& rf, std::vector<uint8_t>& out) {
    constexpr size_t kBlock = 64 * 1024;
    const size_t usize = out.size();
    if (usize == 0) return true;
    if (type == 10) return rf.size() >= usize && (std::memcpy(out.data(), rf.data(), usize), true);
    const size_t blocks = (usize + kBlock - 1) / kBlock;
    std::vector<std::pair<size_t, size_t>> table;  // absolute offset, size
    if (type == 4) {
        if (rf.size() < 0x110) return false;
        const size_t dataOff = be32(rf.data());
        if (dataOff + 8 > rf.size()) return false;
        const uint8_t* t = rf.data() + dataOff + 4;  // offsets are relative to here
        const size_t avail = rf.size() - (dataOff + 4);
        const size_t n = le32(t);
        if (n != blocks || 4 + n * 8 > avail) return false;
        for (size_t i = 0; i < n; ++i) table.emplace_back(dataOff + 4 + le32(t + 4 + i * 8), le32(t + 8 + i * 8));
    } else {  // 8 and 12: (blocks + 1) little-endian offsets at the start of the fork
        if (rf.size() < (blocks + 1) * 4) return false;
        for (size_t i = 0; i < blocks; ++i) {
            const size_t a = le32(rf.data() + i * 4), b = le32(rf.data() + (i + 1) * 4);
            if (b < a) return false;
            table.emplace_back(a, b - a);
        }
    }
    const uint32_t kind = type == 4 ? 4 : (type == 8 ? 8 : 12);
    for (size_t i = 0; i < blocks; ++i) {
        const size_t off = table[i].first, len = table[i].second;
        if (off > rf.size() || len > rf.size() - off) return false;
        const size_t want = std::min(kBlock, usize - i * kBlock);
        if (!decodeBlock(kind, rf.data() + off, len, out.data() + i * kBlock, want)) return false;
    }
    return true;
}

}  // namespace

SourcePtr ApfsVolume::openFile(uint64_t id, std::string* error) {
    const auto st = stat(id);
    if (!st) {
        setError(error, "inode not found");
        return nullptr;
    }
    if (!st->isRegular()) {
        setError(error, "not a regular file");
        return nullptr;
    }

    if (st->compressed()) {
        std::vector<uint8_t> hdr;
        if (!getXattr(id, "com.apple.decmpfs", hdr, 1u << 20) || hdr.size() < 16 ||
            std::memcmp(hdr.data(), "fpmc", 4) != 0) {
            setError(error, "compressed file without a readable decmpfs header");
            return nullptr;
        }
        const uint32_t type = le32(hdr.data() + 4);
        const uint64_t usize = le64(hdr.data() + 8);
        if (usize > (256ull << 20)) {
            setError(error, "compressed file is too large");
            return nullptr;
        }
        const uint8_t* payload = hdr.data() + 16;
        const size_t plen = hdr.size() - 16;
        std::vector<uint8_t> out(static_cast<size_t>(usize));
        bool ok = false;
        if (type == 3 && plen > 0) {  // inline zlib
            if ((payload[0] & 0x0F) == 0x0F) {
                ok = plen - 1 >= usize && (std::memcpy(out.data(), payload + 1, out.size()), true);
            } else {
                uLongf dl = static_cast<uLongf>(usize);
                ok = uncompress(out.data(), &dl, payload, static_cast<uLong>(plen)) == Z_OK && dl == usize;
            }
        } else if (type == 7 && plen > 0) {  // inline lzvn
            if (payload[0] == 0x06) {
                ok = plen - 1 >= usize && (std::memcpy(out.data(), payload + 1, out.size()), true);
            } else {
                ok = lzvn_decode_buffer(out.data(), out.size(), payload, plen) == usize;
            }
        } else if (type == 9) {  // inline raw
            ok = plen >= usize && (std::memcpy(out.data(), payload, out.size()), true);
        } else if (type == 4 || type == 8 || type == 10 || type == 12) {  // data in the resource fork
            std::vector<uint8_t> rf;
            if (!getXattr(id, "com.apple.ResourceFork", rf, 512ull << 20)) {
                setError(error, "compressed file without a readable resource fork");
                return nullptr;
            }
            ok = decodeResourceFork(type, rf, out);
        } else {
            setError(error, "unsupported decmpfs compression type " + std::to_string(type));
            return nullptr;
        }
        if (!ok) {
            setError(error, "cannot decompress the file (decmpfs type " + std::to_string(type) + ")");
            return nullptr;
        }
        return std::make_shared<MemorySource>(std::move(out));
    }

    std::vector<Extent> ex;
    if (!readExtents(st->dataId, ex)) {
        setError(error, "cannot read the file's extents");
        return nullptr;
    }
    std::vector<FileExtent> fe;
    fe.reserve(ex.size());
    for (const auto& e : ex) fe.push_back({e.logical, e.length, e.phys});
    std::sort(fe.begin(), fe.end(), [](const FileExtent& a, const FileExtent& b) { return a.logical < b.logical; });
    uint64_t size = st->size;
    if (size == 0 && !fe.empty()) {
        // No (or unparsable) data-stream size: fall back to the end of the last extent.
        size = fe.back().logical + fe.back().length;
    }
    return std::make_shared<ExtentSource>(part_, blockSize_, std::move(fe), size);
}

std::string ApfsVolume::debugDescribe(uint64_t id) {
    char buf[256];
    const auto st = stat(id);
    if (!st) return "inode " + std::to_string(id) + ": no inode record";
    std::snprintf(buf, sizeof(buf), "inode %llu: mode=0%o size=%llu bsdflags=0x%x dataId=%llu",
                  static_cast<unsigned long long>(id), st->mode, static_cast<unsigned long long>(st->size), st->bsdFlags,
                  static_cast<unsigned long long>(st->dataId));
    std::string out = buf;
    std::vector<Extent> ex;
    const bool extOk = readExtents(st->dataId, ex);
    out += " extents=" + std::to_string(ex.size()) + (extOk ? "" : "(scan failed)");
    if (!ex.empty()) {
        std::snprintf(buf, sizeof(buf), " first=[logical %llu len %llu phys %llu]", static_cast<unsigned long long>(ex[0].logical),
                      static_cast<unsigned long long>(ex[0].length), static_cast<unsigned long long>(ex[0].phys));
        out += buf;
    }
    std::vector<uint8_t> dm;
    if (getXattr(id, "com.apple.decmpfs", dm, 1u << 16) && dm.size() >= 8) {
        out += " decmpfs-type=" + std::to_string(le32(dm.data() + 4));
    }
    std::string err;
    if (auto src = openFile(id, &err)) {
        uint8_t head[16] = {0};
        const size_t n = static_cast<size_t>(std::min<uint64_t>(16, src->size()));
        if (n > 0 && src->read(0, head, n)) {
            out += " head=";
            for (size_t i = 0; i < n; ++i) {
                std::snprintf(buf, sizeof(buf), "%02x", head[i]);
                out += buf;
            }
        } else {
            out += " head=<unreadable>";
        }
        out += " openedSize=" + std::to_string(src->size());
    } else {
        out += " open-failed: " + err;
    }
    return out;
}

bool ApfsVolume::readFile(uint64_t id, std::vector<uint8_t>& out, uint64_t maxBytes, std::string* error) {
    auto src = openFile(id, error);
    if (!src) return false;
    if (src->size() > maxBytes) {
        setError(error, "file is larger than the allowed limit");
        return false;
    }
    auto data = readVector(*src, 0, static_cast<size_t>(src->size()));
    if (!data) {
        setError(error, "cannot read the file's data");
        return false;
    }
    out = std::move(*data);
    return true;
}

}  // namespace ilayer::analysis
