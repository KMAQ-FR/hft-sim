// Messages passed from the network thread to the strategy thread through the lock-free ring.
// Exactly one cache line each, so a push/pop touches one line.
#pragma once
#include <cstdint>
#include "hft/types.hpp"

namespace hft::engine {

enum EventKind : uint8_t { EV_BOOK = 1, EV_EXEC = 2 };

struct alignas(64) Event {
    uint8_t  kind;
    uint8_t  venue;
    uint8_t  stale;        // book: feed has a sequence gap, waiting for snapshot
    uint8_t  exec_type;    // exec: 'A','F','X','R'
    uint8_t  side;         // exec side
    uint8_t  pad[3];
    int32_t  bid_qty;      // exec: qty
    int32_t  ask_qty;      // exec: leaves
    int64_t  bid_px;       // exec: price
    int64_t  ask_px;
    int64_t  trade_flow;   // signed traded qty in this packet (+ buyer-initiated)
    uint64_t id;           // exec: cl_ord_id; book: packet seq
    uint64_t rx_ns;        // when the packet left the NIC/socket (tick-to-trade start)
};
static_assert(sizeof(Event) == 64);

} // namespace hft::engine
