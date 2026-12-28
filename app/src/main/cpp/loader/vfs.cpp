#include "vfs.h"

#include <cstdint>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <set>

namespace ilayer::loader::vfs {
namespace {

constexpr int kENOENT = 2, kEBADF = 9, kEACCES = 13, kEEXIST = 17, kENOTDIR = 20, kEISDIR = 21, kEINVAL = 22, kEFBIG = 27, kENOTEMPTY = 66;
constexpr size_t kMaxFile = 64u << 20;
constexpr size_t kMaxTotal = 256u << 20;
// Darwin open() flags
constexpr int kWRONLY = 1, kRDWR = 2, kAPPEND = 8, kCREAT = 0x200, kTRUNC = 0x400, kEXCL = 0x800;

struct Node {
    bool dir = false;
    std::string data;
    int64_t mtime = 0;
};
struct OpenFile {
    std::string path;
    long off = 0;
    int flags = 0;
};

std::mutex g_mu;
std::map<std::string, Node> g_nodes;
std::map<int, OpenFile> g_fds;
int g_nextFd = kFdBase;
int g_err = 0;
size_t g_total = 0;

int64_t now() { return static_cast<int64_t>(std::time(nullptr)); }

void seed() {
    if (!g_nodes.empty()) return;
    for (const char* d : {"/", "/var", "/var/mobile", "/var/mobile/Documents", "/var/mobile/Library", "/var/mobile/Library/Caches",
                          "/var/mobile/Library/Application Support", "/var/mobile/tmp", "/tmp", "/var/tmp"}) {
        Node n;
        n.dir = true;
        n.mtime = now();
        g_nodes[d] = n;
    }
}

// Absolute, normalised path inside the sandbox, or "" when the path is outside it.
std::string norm(const char* p) {
    if (!p || !*p) return "";
    std::string in = p[0] == '/' ? std::string(p) : "/var/mobile/" + std::string(p);
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < in.size()) {
        size_t j = in.find('/', i);
        if (j == std::string::npos) j = in.size();
        std::string seg = in.substr(i, j - i);
        if (seg == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (!seg.empty() && seg != ".") parts.push_back(seg);
        i = j + 1;
    }
    std::string out;
    for (const auto& s : parts) out += "/" + s;
    if (out.empty()) out = "/";
    if (out.rfind("/private/", 0) == 0) out = out.substr(8);  // /private/var -> /var
    const auto under = [&](const char* root) {
        const size_t n = std::strlen(root);
        return out.compare(0, n, root) == 0 && (out.size() == n || out[n] == '/');
    };
    if (out == "/" || out == "/var" || under("/var/mobile") || under("/tmp") || under("/var/tmp")) return out;
    return "";
}
std::string parentOf(const std::string& p) {
    const size_t k = p.rfind('/');
    return k == 0 || k == std::string::npos ? "/" : p.substr(0, k);
}
int fail(int e) { g_err = e; return -1; }

void fillStat(void* st, const Node& n) {
    uint8_t* b = static_cast<uint8_t*>(st);
    std::memset(b, 0, 144);
    const uint16_t mode = n.dir ? 0x41ED : 0x81A4;
    std::memcpy(b + 4, &mode, 2);
    const uint16_t nl = 1;
    std::memcpy(b + 6, &nl, 2);
    const uint32_t id = 501;
    std::memcpy(b + 16, &id, 4);
    std::memcpy(b + 20, &id, 4);
    for (int off : {32, 48, 64, 80}) { const int64_t t = n.mtime; std::memcpy(b + off, &t, 8); }
    const int64_t size = n.dir ? 64 : static_cast<int64_t>(n.data.size());
    std::memcpy(b + 96, &size, 8);
    const int64_t blocks = (size + 511) / 512;
    std::memcpy(b + 104, &blocks, 8);
    const int32_t bs = 4096;
    std::memcpy(b + 112, &bs, 4);
}

}  // namespace

void reset() {
    std::lock_guard<std::mutex> lk(g_mu);
    g_nodes.clear();
    g_fds.clear();
    g_nextFd = kFdBase;
    g_total = 0;
    g_err = 0;
    seed();
}
int lastError() { return g_err; }

int open(const char* path, int flags) {
    std::lock_guard<std::mutex> lk(g_mu);
    seed();
    const std::string p = norm(path);
    if (p.empty()) return fail(kEACCES);
    auto it = g_nodes.find(p);
    if (it == g_nodes.end()) {
        if (!(flags & kCREAT)) return fail(kENOENT);
        auto par = g_nodes.find(parentOf(p));
        if (par == g_nodes.end()) return fail(kENOENT);
        if (!par->second.dir) return fail(kENOTDIR);
        Node n;
        n.mtime = now();
        it = g_nodes.emplace(p, n).first;
    } else {
        if ((flags & kCREAT) && (flags & kEXCL)) return fail(kEEXIST);
        if (it->second.dir && (flags & (kWRONLY | kRDWR))) return fail(kEISDIR);
        if ((flags & kTRUNC) && !it->second.dir) {
            g_total -= it->second.data.size();
            it->second.data.clear();
        }
    }
    const int fd = g_nextFd++;
    g_fds[fd] = {p, 0, flags};
    return fd;
}

long pread(int fd, void* buf, unsigned long n, long off) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto f = g_fds.find(fd);
    if (f == g_fds.end()) return fail(kEBADF);
    const Node& nd = g_nodes[f->second.path];
    if (nd.dir) return fail(kEISDIR);
    if (off < 0) return fail(kEINVAL);
    if (static_cast<size_t>(off) >= nd.data.size()) return 0;
    const size_t k = std::min<size_t>(n, nd.data.size() - static_cast<size_t>(off));
    std::memcpy(buf, nd.data.data() + off, k);
    return static_cast<long>(k);
}
long read(int fd, void* buf, unsigned long n) {
    long off;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto f = g_fds.find(fd);
        if (f == g_fds.end()) return fail(kEBADF);
        off = f->second.off;
    }
    const long r = pread(fd, buf, n, off);
    if (r > 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_fds[fd].off += r;
    }
    return r;
}
long pwrite(int fd, const void* buf, unsigned long n, long off) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto f = g_fds.find(fd);
    if (f == g_fds.end()) return fail(kEBADF);
    if (!(f->second.flags & (kWRONLY | kRDWR))) return fail(kEBADF);
    Node& nd = g_nodes[f->second.path];
    if (nd.dir) return fail(kEISDIR);
    if (off < 0) return fail(kEINVAL);
    const size_t end = static_cast<size_t>(off) + n;
    if (end > kMaxFile) return fail(kEFBIG);
    if (end > nd.data.size()) {
        if (g_total + (end - nd.data.size()) > kMaxTotal) return fail(kEFBIG);
        g_total += end - nd.data.size();
        nd.data.resize(end, '\0');
    }
    if (n) std::memcpy(&nd.data[static_cast<size_t>(off)], buf, n);
    nd.mtime = now();
    return static_cast<long>(n);
}
long write(int fd, const void* buf, unsigned long n) {
    long off;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto f = g_fds.find(fd);
        if (f == g_fds.end()) return fail(kEBADF);
        off = (f->second.flags & kAPPEND) ? static_cast<long>(g_nodes[f->second.path].data.size()) : f->second.off;
    }
    const long r = pwrite(fd, buf, n, off);
    if (r > 0) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_fds[fd].off = off + r;
    }
    return r;
}
long lseek(int fd, long off, int whence) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto f = g_fds.find(fd);
    if (f == g_fds.end()) return fail(kEBADF);
    long base = whence == 1 ? f->second.off : whence == 2 ? static_cast<long>(g_nodes[f->second.path].data.size()) : 0;
    if (base + off < 0) return fail(kEINVAL);
    f->second.off = base + off;
    return f->second.off;
}
int close(int fd) {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_fds.erase(fd) ? 0 : fail(kEBADF);
}
int fstat(int fd, void* st) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto f = g_fds.find(fd);
    if (f == g_fds.end()) return fail(kEBADF);
    fillStat(st, g_nodes[f->second.path]);
    return 0;
}
int stat(const char* path, void* st) {
    std::lock_guard<std::mutex> lk(g_mu);
    seed();
    const std::string p = norm(path);
    auto it = p.empty() ? g_nodes.end() : g_nodes.find(p);
    if (it == g_nodes.end()) return fail(kENOENT);
    fillStat(st, it->second);
    return 0;
}
int mkdir(const char* path) {
    std::lock_guard<std::mutex> lk(g_mu);
    seed();
    const std::string p = norm(path);
    if (p.empty()) return fail(kEACCES);
    if (g_nodes.count(p)) return fail(kEEXIST);
    auto par = g_nodes.find(parentOf(p));
    if (par == g_nodes.end()) return fail(kENOENT);
    Node n;
    n.dir = true;
    n.mtime = now();
    g_nodes[p] = n;
    return 0;
}
int mkdirs(const char* path) {
    const std::string p = norm(path);
    if (p.empty()) { g_err = kEACCES; return -1; }
    std::string cur;
    size_t i = 1;
    while (i <= p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        cur = p.substr(0, j);
        if (!exists(cur.c_str()) && mkdir(cur.c_str()) != 0) return -1;
        i = j + 1;
    }
    return 0;
}
int unlink(const char* path) {
    std::lock_guard<std::mutex> lk(g_mu);
    const std::string p = norm(path);
    auto it = p.empty() ? g_nodes.end() : g_nodes.find(p);
    if (it == g_nodes.end()) return fail(kENOENT);
    if (it->second.dir) return fail(kEISDIR);
    g_total -= it->second.data.size();
    g_nodes.erase(it);
    return 0;
}
int rmdir(const char* path) {
    std::lock_guard<std::mutex> lk(g_mu);
    const std::string p = norm(path);
    auto it = p.empty() ? g_nodes.end() : g_nodes.find(p);
    if (it == g_nodes.end()) return fail(kENOENT);
    if (!it->second.dir) return fail(kENOTDIR);
    const std::string pre = p + "/";
    auto nx = g_nodes.lower_bound(pre);
    if (nx != g_nodes.end() && nx->first.compare(0, pre.size(), pre) == 0) return fail(kENOTEMPTY);
    g_nodes.erase(it);
    return 0;
}
int removeAll(const char* path) {
    std::lock_guard<std::mutex> lk(g_mu);
    const std::string p = norm(path);
    if (p.empty() || p == "/" || p == "/var" || p == "/var/mobile" || p == "/tmp") return fail(kEACCES);
    if (!g_nodes.count(p)) return fail(kENOENT);
    const std::string pre = p + "/";
    for (auto it = g_nodes.lower_bound(p); it != g_nodes.end();) {
        if (it->first == p || it->first.compare(0, pre.size(), pre) == 0) {
            g_total -= it->second.data.size();
            it = g_nodes.erase(it);
        } else if (it->first < pre) {
            ++it;
        } else {
            break;
        }
    }
    return 0;
}
int rename(const char* from, const char* to) {
    std::lock_guard<std::mutex> lk(g_mu);
    const std::string a = norm(from), b = norm(to);
    if (a.empty() || b.empty()) return fail(kEACCES);
    auto it = g_nodes.find(a);
    if (it == g_nodes.end()) return fail(kENOENT);
    if (!g_nodes.count(parentOf(b))) return fail(kENOENT);
    std::map<std::string, Node> moved;
    const std::string pre = a + "/";
    for (auto i = g_nodes.lower_bound(a); i != g_nodes.end();) {
        if (i->first == a || i->first.compare(0, pre.size(), pre) == 0) {
            moved[b + i->first.substr(a.size())] = std::move(i->second);
            i = g_nodes.erase(i);
        } else if (i->first < pre) {
            ++i;
        } else {
            break;
        }
    }
    if (auto old = g_nodes.find(b); old != g_nodes.end()) { g_total -= old->second.data.size(); g_nodes.erase(old); }
    for (auto& m : moved) g_nodes[m.first] = std::move(m.second);
    for (auto& f : g_fds) if (f.second.path == a) f.second.path = b;
    return 0;
}
bool exists(const char* path, bool* isDir) {
    std::lock_guard<std::mutex> lk(g_mu);
    seed();
    const std::string p = norm(path);
    auto it = p.empty() ? g_nodes.end() : g_nodes.find(p);
    if (it == g_nodes.end()) return false;
    if (isDir) *isDir = it->second.dir;
    return true;
}
int access(const char* path) { return exists(path) ? 0 : (g_err = kENOENT, -1); }
int ftruncate(int fd, long len) {
    std::lock_guard<std::mutex> lk(g_mu);
    auto f = g_fds.find(fd);
    if (f == g_fds.end()) return fail(kEBADF);
    if (len < 0 || static_cast<size_t>(len) > kMaxFile) return fail(kEINVAL);
    Node& nd = g_nodes[f->second.path];
    g_total += static_cast<size_t>(len);
    g_total -= nd.data.size();
    nd.data.resize(static_cast<size_t>(len), '\0');
    return 0;
}
std::vector<std::string> list(const char* path) {
    std::lock_guard<std::mutex> lk(g_mu);
    seed();
    std::vector<std::string> out;
    const std::string p = norm(path);
    if (p.empty()) return out;
    const std::string pre = p == "/" ? "/" : p + "/";
    for (auto it = g_nodes.lower_bound(pre); it != g_nodes.end() && it->first.compare(0, pre.size(), pre) == 0; ++it) {
        const std::string rest = it->first.substr(pre.size());
        if (!rest.empty() && rest.find('/') == std::string::npos) out.push_back(rest);
    }
    return out;
}

}  // namespace ilayer::loader::vfs
