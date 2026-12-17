// Kernel UDP transport (multicast market data + unicast order entry).
//
// This uses plain BSD sockets on purpose: Solarflare/AMD OpenOnload accelerates *unmodified*
// socket code by intercepting these calls (LD_PRELOAD), moving the network stack into user space:
//     onload --profile=latency ./build/engine ...
// so the same binary runs kernel-bypassed on a Solarflare/X2/X3 NIC. For DPDK, see
// engine/dpdk_rx.cpp (optional, -DWITH_DPDK=ON), which hands raw UDP payloads to the same handlers.
#pragma once
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace hft::net {

inline void set_nonblocking(int fd) {
    int fl = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

inline void set_buffers(int fd, int bytes) {
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof(bytes));
}

inline void try_busy_poll(int fd, int usec) {
#ifdef SO_BUSY_POLL
    // Ask the kernel driver to busy-poll the NIC queue for `usec` on blocking reads (needs CAP_NET_ADMIN).
    ::setsockopt(fd, SOL_SOCKET, SO_BUSY_POLL, &usec, sizeof(usec));
#else
    (void)fd; (void)usec;
#endif
}

inline sockaddr_in make_addr(const std::string& ip, uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (::inet_pton(AF_INET, ip.c_str(), &a.sin_addr) != 1) throw std::runtime_error("bad ip " + ip);
    return a;
}

// Multicast publisher (used by the exchange).
inline int mcast_sender(const std::string& iface_ip, int ttl = 1, bool loopback = true) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) throw std::runtime_error("socket");
    in_addr ifa{};
    ::inet_pton(AF_INET, iface_ip.c_str(), &ifa);
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &ifa, sizeof(ifa));
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    unsigned char loop = loopback ? 1 : 0;
    ::setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
    set_buffers(fd, 4 << 20);
    set_nonblocking(fd);
    return fd;
}

// Multicast subscriber (used by the engine's feed handler).
inline int mcast_receiver(const std::string& group, uint16_t port, const std::string& iface_ip) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) throw std::runtime_error("socket");
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    ::inet_pton(AF_INET, group.c_str(), &a.sin_addr);       // bind to group: only this group's traffic
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0)
        throw std::runtime_error("bind mcast " + group + ": " + std::strerror(errno));
    ip_mreq mreq{};
    ::inet_pton(AF_INET, group.c_str(), &mreq.imr_multiaddr);
    ::inet_pton(AF_INET, iface_ip.c_str(), &mreq.imr_interface);
    if (::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) != 0)
        throw std::runtime_error("IP_ADD_MEMBERSHIP " + group + ": " + std::strerror(errno));
    set_buffers(fd, 8 << 20);
    try_busy_poll(fd, 50);
    set_nonblocking(fd);
    return fd;
}

// Unicast UDP socket bound to a port (port 0 = ephemeral).
inline int udp_bound(const std::string& ip, uint16_t port) {
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) throw std::runtime_error("socket");
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in a = make_addr(ip, port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0)
        throw std::runtime_error("bind udp port " + std::to_string(port) + ": " + std::strerror(errno));
    set_buffers(fd, 4 << 20);
    try_busy_poll(fd, 50);
    set_nonblocking(fd);
    return fd;
}

} // namespace hft::net
