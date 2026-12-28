// A small in-memory file system for guest programs: they get /var/mobile (Documents, Library, ...) and /tmp.
// Nothing touches the real disk, so a guest can neither read nor damage anything outside this process.
#pragma once

#include <string>
#include <vector>

namespace ilayer::loader::vfs {

constexpr int kFdBase = 1000;
inline bool isFd(int fd) { return fd >= kFdBase; }

void reset();  // back to the initial empty sandbox
int lastError();  // Darwin errno of the last failed call

int open(const char* path, int darwinFlags);
long read(int fd, void* buf, unsigned long n);
long write(int fd, const void* buf, unsigned long n);
long pread(int fd, void* buf, unsigned long n, long off);
long pwrite(int fd, const void* buf, unsigned long n, long off);
long lseek(int fd, long off, int whence);
int close(int fd);
int fstat(int fd, void* darwinStat);
int stat(const char* path, void* darwinStat);
int mkdir(const char* path);
int mkdirs(const char* path);  // like mkdir -p
int unlink(const char* path);
int rmdir(const char* path);
int removeAll(const char* path);  // rm -rf
int rename(const char* from, const char* to);
int access(const char* path);
int ftruncate(int fd, long len);
bool exists(const char* path, bool* isDir = nullptr);
std::vector<std::string> list(const char* path);

}  // namespace ilayer::loader::vfs
