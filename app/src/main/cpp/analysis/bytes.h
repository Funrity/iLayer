// Byte-level helpers shared by the analysis code: endian readers and the
// ByteSource abstraction (random-access, read-only data).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <vector>

namespace ilayer::analysis {

inline uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
inline uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(le16(p)) | (static_cast<uint32_t>(le16(p + 2)) << 16);
}
inline uint64_t le64(const uint8_t* p) {
    return static_cast<uint64_t>(le32(p)) | (static_cast<uint64_t>(le32(p + 4)) << 32);
}
inline uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
inline uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(be16(p)) << 16) | be16(p + 2);
}
inline uint64_t be64(const uint8_t* p) {
    return (static_cast<uint64_t>(be32(p)) << 32) | be32(p + 4);
}

// Random-access, read-only byte provider (a file, a slice of a file, a
// decompressed disk image, ...). Implementations must be thread-compatible:
// concurrent const calls are not required to be safe.
class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual uint64_t size() const = 0;
    // Reads exactly `len` bytes at `offset`. Returns false on any error or if
    // the range is outside the source.
    virtual bool read(uint64_t offset, void* dst, size_t len) const = 0;
};

using SourcePtr = std::shared_ptr<const ByteSource>;

// Reads a range into a vector; nullopt on failure. `len` is bounded by the
// caller (never pass an untrusted length without a cap).
std::optional<std::vector<uint8_t>> readVector(const ByteSource& src, uint64_t offset, size_t len);

// A file descriptor opened for reading. Takes ownership of the descriptor.
// Uses pread(), so the descriptor must refer to a seekable file.
class FdSource final : public ByteSource {
public:
    // Returns nullptr (and sets *error) if the descriptor is not a seekable file.
    static std::shared_ptr<FdSource> adopt(int fd, std::string* error);
    ~FdSource() override;
    FdSource(const FdSource&) = delete;
    FdSource& operator=(const FdSource&) = delete;

    uint64_t size() const override { return size_; }
    bool read(uint64_t offset, void* dst, size_t len) const override;

private:
    FdSource(int fd, uint64_t size) : fd_(fd), size_(size) {}
    int fd_;
    uint64_t size_;
};

class MemorySource final : public ByteSource {
public:
    explicit MemorySource(std::vector<uint8_t> data) : data_(std::move(data)) {}
    uint64_t size() const override { return data_.size(); }
    bool read(uint64_t offset, void* dst, size_t len) const override;

private:
    std::vector<uint8_t> data_;
};

// Reports `fullSize` but can only read the first bytes of the real content
// (used for headers of files too large to decompress entirely).
class PrefixSource final : public ByteSource {
public:
    PrefixSource(std::vector<uint8_t> head, uint64_t fullSize)
        : head_(std::move(head)), fullSize_(fullSize) {}
    uint64_t size() const override { return fullSize_; }
    bool read(uint64_t offset, void* dst, size_t len) const override {
        if (offset > head_.size() || len > head_.size() - offset) return false;
        if (len != 0) std::memcpy(dst, head_.data() + offset, len);
        return true;
    }

private:
    std::vector<uint8_t> head_;
    uint64_t fullSize_;
};

// A window [offset, offset+length) into another source.
class SliceSource final : public ByteSource {
public:
    SliceSource(SourcePtr parent, uint64_t offset, uint64_t length)
        : parent_(std::move(parent)), offset_(offset), length_(length) {}
    uint64_t size() const override { return length_; }
    bool read(uint64_t offset, void* dst, size_t len) const override;

private:
    SourcePtr parent_;
    uint64_t offset_;
    uint64_t length_;
};

}  // namespace ilayer::analysis
