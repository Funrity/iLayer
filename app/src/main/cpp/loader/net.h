// Sockets, pipes and kqueue for guest code. Descriptors are the host's own; this layer translates what differs between
// Darwin and Linux (constants, sockaddr layouts, errno values, flags) and emulates kqueue on top of epoll.
#pragma once

#include <map>
#include <string>

namespace ilayer::loader {

void registerNetShims(std::map<std::string, void*>& m);
bool netIsHostFd(int fd);   // a socket, pipe, kqueue... created by the guest
int netClose(int fd);       // closes it (and frees kqueue state)
long netRead(int fd, void* buf, unsigned long n);
long netWrite(int fd, const void* buf, unsigned long n);
int netErrnoToDarwin(int linuxErrno);

}  // namespace ilayer::loader
