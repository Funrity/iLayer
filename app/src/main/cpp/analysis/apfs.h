// Read-only APFS reader (first volume of a container).
//
// Written from the public "Apple File System Reference". It has NOT been
// validated against a real iOS rootfs image yet (none was available when it
// was written); the analyzer reports every failure instead of guessing.
//
// Not thread-safe: caches are mutated on reads. Use one instance per thread.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "bytes.h"

namespace ilayer::analysis {

struct ApfsDirEntry {
    std::string name;
    uint64_t id = 0;
    uint8_t type = 0;  // DT_DIR 4, DT_REG 8, DT_LNK 10
};

struct ApfsStat {
    uint64_t id = 0;
    uint64_t parent = 0;
    uint64_t dataId = 0;     // id that owns the file extents (private_id)
    uint16_t mode = 0;
    uint64_t size = 0;       // logical size (uncompressed size for compressed files)
    uint32_t bsdFlags = 0;
    bool isDir() const { return (mode & 0170000) == 0040000; }
    bool isRegular() const { return (mode & 0170000) == 0100000; }
    bool isSymlink() const { return (mode & 0170000) == 0120000; }
    bool compressed() const { return (bsdFlags & 0x20) != 0; }  // UF_COMPRESSED
};

class ApfsVolume {
public:
    struct Info {
        std::string name;
        uint16_t role = 0;
        uint32_t blockSize = 0;
        uint64_t xid = 0;
        uint64_t incompatFeatures = 0;
        uint64_t flags = 0;
        uint64_t numFiles = 0, numDirs = 0, numSymlinks = 0;
        uint32_t volumeCount = 0;
        bool caseInsensitive = false;
        bool hashedNames = false;
        bool superblockChecksumOk = false;  // checkpoint superblock verified by Fletcher-64
        bool flaggedUnencrypted = false;    // APFS_FS_UNENCRYPTED set
    };

    // `partition` is the APFS container (starting at its block 0).
    static std::shared_ptr<ApfsVolume> open(SourcePtr partition, std::string* error);

    const Info& info() const { return info_; }

    std::optional<ApfsStat> stat(uint64_t id);
    // Resolves an absolute path ('/'-separated) to an inode id, following
    // symbolic links (including the final component when followFinal).
    std::optional<uint64_t> resolve(std::string_view path, bool followFinal = true);
    bool listDir(uint64_t dirId, std::vector<ApfsDirEntry>& out, size_t maxEntries = 200000);
    // Opens a regular file. Plain files are read lazily from disk; files
    // compressed with decmpfs are decoded into memory when the codec is
    // supported (inline zlib / lzvn / raw). Returns nullptr and sets *error
    // otherwise.
    SourcePtr openFile(uint64_t id, std::string* error);
    bool readFile(uint64_t id, std::vector<uint8_t>& out, uint64_t maxBytes, std::string* error);

    // One-line technical description of an inode (mode, size, extents, first
    // bytes) used in diagnostic reports.
    std::string debugDescribe(uint64_t id);

    // Count of unreadable B-tree nodes / blocks met so far (corruption signal).
    size_t readErrors() const { return readErrors_; }

private:
    struct Node;
    struct Extent {
        uint64_t logical = 0;
        uint64_t length = 0;
        uint64_t phys = 0;  // physical block number; 0 = hole
    };
    struct Tree {
        uint64_t rootPaddr = 0;
        uint32_t fixedKey = 0;
        uint32_t fixedVal = 0;
    };
    using ScanFn = std::function<bool(const uint8_t* key, size_t klen, const uint8_t* val, size_t vlen)>;

    ApfsVolume() = default;

    std::shared_ptr<Node> readNode(uint64_t paddr);
    std::optional<Tree> openTree(uint64_t rootPaddr);
    std::optional<uint64_t> omapLookup(const Tree& omap, uint64_t oid);
    std::optional<uint64_t> volumeOmapLookup(uint64_t oid);
    bool scan(uint64_t oid, uint8_t type, const ScanFn& fn);
    bool scanNode(const Node& node, uint64_t oid, uint8_t type, int depth, const ScanFn& fn, bool& stop);
    bool readExtents(uint64_t dataId, std::vector<Extent>& list);
    bool getXattr(uint64_t id, std::string_view name, std::vector<uint8_t>& out, uint64_t maxBytes);
    bool readSymlink(uint64_t id, std::string& target);

    SourcePtr part_;
    Info info_;
    uint32_t blockSize_ = 0;
    uint64_t xid_ = 0;
    Tree containerOmap_;
    Tree volumeOmap_;
    Tree fsTree_;
    std::map<uint64_t, std::shared_ptr<Node>> nodes_;
    std::unordered_map<uint64_t, uint64_t> omapCache_;
    std::map<uint64_t, std::vector<ApfsDirEntry>> dirCache_;
    size_t readErrors_ = 0;
};

}  // namespace ilayer::analysis
