#include "bytes.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <string>

namespace ilayer::analysis {

namespace {
bool rangeOk(uint64_t size, uint64_t offset, size_t len) {
    return offset <= size && len <= size - offset;
}
}  // namespace

std::optional<std::vector<uint8_t>> readVector(const ByteSource& src, uint64_t offset, size_t len) {
    if (!rangeOk(src.size(), offset, len)) return std::nullopt;
    std::vector<uint8_t> out(len);
    if (len != 0 && !src.read(offset, out.data(), len)) return std::nullopt;
    return out;
}

std::shared_ptr<FdSource> FdSource::adopt(int fd, std::string* error) {
    struct stat st{};
    if (fd < 0 || fstat(fd, &st) != 0) {
        if (error) *error = "invalid file descriptor";
        if (fd >= 0) close(fd);
        return nullptr;
    }
    // pread on a pipe/socket fails with ESPIPE; detect it up front.
    char probe;
    if (st.st_size > 0 && pread(fd, &probe, 1, 0) != 1) {
        if (error) {
            *error = "the file is not seekable (pick a file stored on the device, not a stream)";
        }
        close(fd);
        return nullptr;
    }
    return std::shared_ptr<FdSource>(new FdSource(fd, static_cast<uint64_t>(st.st_size)));
}

FdSource::~FdSource() {
    if (fd_ >= 0) close(fd_);
}

bool FdSource::read(uint64_t offset, void* dst, size_t len) const {
    if (!rangeOk(size_, offset, len)) return false;
    auto* out = static_cast<uint8_t*>(dst);
    while (len > 0) {
        const ssize_t n = pread(fd_, out, len, static_cast<off_t>(offset));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        out += n;
        offset += static_cast<uint64_t>(n);
        len -= static_cast<size_t>(n);
    }
    return true;
}

bool MemorySource::read(uint64_t offset, void* dst, size_t len) const {
    if (!rangeOk(data_.size(), offset, len)) return false;
    if (len != 0) std::memcpy(dst, data_.data() + offset, len);
    return true;
}

bool SliceSource::read(uint64_t offset, void* dst, size_t len) const {
    if (!rangeOk(length_, offset, len)) return false;
    return parent_->read(offset_ + offset, dst, len);
}

}  // namespace ilayer::analysis
