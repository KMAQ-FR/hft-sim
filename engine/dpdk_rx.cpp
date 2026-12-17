// OPTIONAL kernel-bypass receive path using DPDK (build with -DWITH_DPDK=ON; needs DPDK >= 20.11,
// hugepages, and a NIC bound to vfio-pci). Not compiled by default.
//
// The NIC's RX ring is polled directly from user space with rte_eth_rx_burst(): no interrupts, no
// syscalls, no kernel copies. Ethernet/IPv4/UDP headers are parsed by hand and the UDP payload is handed
// to the *same* FeedHandler the socket path uses, so the strategy code is unchanged.
//
// Example:  sudo ./build/dpdk_feed -l 3 -a 0000:01:00.0 --
//
// This file was written against the standard DPDK ethdev API but could not be tested in the build
// environment (no DPDK-capable NIC). Treat it as a starting point.
#include <rte_eal.h>
#include <rte_ethdev.h>
#include <rte_ether.h>
#include <rte_ip.h>
#include <rte_mbuf.h>
#include <rte_udp.h>
#include <netinet/in.h>
#include <cstdio>
#include "hft/config.hpp"
#include "hft/sys.hpp"
#include "feed_handler.hpp"

using namespace hft;
using namespace hft::engine;

static constexpr uint16_t kPort = 0, kRxDesc = 1024, kBurst = 32;

int main(int argc, char** argv) {
    if (rte_eal_init(argc, argv) < 0) rte_exit(EXIT_FAILURE, "EAL init failed\n");
    rte_mempool* pool = rte_pktmbuf_pool_create("md_pool", 8191, 256, 0, RTE_MBUF_DEFAULT_BUF_SIZE, rte_socket_id());
    if (!pool) rte_exit(EXIT_FAILURE, "mbuf pool\n");

    rte_eth_conf conf{};
    if (rte_eth_dev_configure(kPort, 1, 1, &conf) < 0) rte_exit(EXIT_FAILURE, "configure port\n");
    if (rte_eth_rx_queue_setup(kPort, 0, kRxDesc, rte_eth_dev_socket_id(kPort), nullptr, pool) < 0) rte_exit(EXIT_FAILURE, "rx queue\n");
    if (rte_eth_tx_queue_setup(kPort, 0, kRxDesc, rte_eth_dev_socket_id(kPort), nullptr) < 0) rte_exit(EXIT_FAILURE, "tx queue\n");
    if (rte_eth_dev_start(kPort) < 0) rte_exit(EXIT_FAILURE, "start port\n");
    rte_eth_allmulticast_enable(kPort);   // accept the market-data multicast groups

    FeedHandler feeds[kNumVenues] = {FeedHandler(0), FeedHandler(1)};
    rte_mbuf* bufs[kBurst];
    uint64_t next_print = now_ns() + 1'000'000'000ULL;
    Event ev{};

    for (;;) {
        const uint16_t n = rte_eth_rx_burst(kPort, 0, bufs, kBurst);
        const uint64_t rx = now_ns();
        for (uint16_t i = 0; i < n; ++i) {
            rte_mbuf* m = bufs[i];
            auto* eth = rte_pktmbuf_mtod(m, rte_ether_hdr*);
            if (eth->ether_type == rte_cpu_to_be_16(RTE_ETHER_TYPE_IPV4)) {
                auto* ip = reinterpret_cast<rte_ipv4_hdr*>(eth + 1);
                if (ip->next_proto_id == IPPROTO_UDP) {
                    const size_t ihl = (ip->version_ihl & 0x0f) * 4;
                    auto* udp = reinterpret_cast<rte_udp_hdr*>(reinterpret_cast<uint8_t*>(ip) + ihl);
                    const uint16_t dport = rte_be_to_cpu_16(udp->dst_port);
                    const auto* payload = reinterpret_cast<const uint8_t*>(udp + 1);
                    const size_t len = rte_be_to_cpu_16(udp->dgram_len) - sizeof(rte_udp_hdr);
                    for (int v = 0; v < kNumVenues; ++v)
                        if (dport == kVenues[v].mcast_port && feeds[v].on_packet(payload, len, rx, ev)) {
                            // In a full build, push `ev` into the same SpscRing the strategy thread reads.
                        }
                }
            }
            rte_pktmbuf_free(m);
        }
        if (rx >= next_print) {
            for (int v = 0; v < kNumVenues; ++v)
                std::printf("[dpdk] %s packets=%llu gaps=%llu\n", kVenues[v].name,
                            (unsigned long long)feeds[v].packets(), (unsigned long long)feeds[v].gaps());
            next_print = rx + 1'000'000'000ULL;
        }
    }
}
