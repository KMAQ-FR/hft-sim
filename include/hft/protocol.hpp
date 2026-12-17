// Binary wire protocol shared by the simulated exchange, the trading engine and the FPGA model.
// All structs are packed, little-endian, fixed size: no parsing, no allocation, just a cast.
//
// Market data (multicast UDP):  [MdHeader][MdMsg x count]
//   - 'L' level update : absolute total qty resting at (side, price); qty 0 = level removed
//   - 'T' trade        : side = aggressor side
//   - 'C' clear        : start of a snapshot; following 'L' msgs rebuild the book from scratch
// Order entry (unicast UDP): OrderMsg in, ExecReport out.
// (Real venues use TCP-based protocols such as OUCH/FIX/ETI for order entry; UDP keeps this simple.)
#pragma once
#include <cstdint>
#include <cstddef>
#include "hft/types.hpp"

namespace hft::wire {

#pragma pack(push, 1)

struct MdHeader {
    uint32_t seq;        // per-venue packet sequence number (gap detection)
    uint8_t  venue;
    uint8_t  count;      // number of MdMsg that follow
    uint16_t reserved;
    uint64_t send_ns;    // exchange send timestamp (CLOCK_MONOTONIC, same host)
};
static_assert(sizeof(MdHeader) == 16);

struct MdMsg {
    uint8_t  type;       // 'L', 'T', 'C'
    uint8_t  side;       // 0 buy / 1 sell
    uint16_t reserved;
    int32_t  qty;
    int64_t  price;      // ticks
};
static_assert(sizeof(MdMsg) == 16);

inline constexpr size_t kMaxMdMsgs   = 40;
inline constexpr size_t kMaxMdPacket = sizeof(MdHeader) + kMaxMdMsgs * sizeof(MdMsg);

struct OrderMsg {
    uint8_t  type;       // 'N' new, 'C' cancel
    uint8_t  side;
    uint8_t  tif;        // 0 = DAY (rests), 1 = IOC (immediate or cancel)
    uint8_t  reserved;
    int32_t  qty;
    int64_t  price;
    uint64_t cl_ord_id;  // client order id (cancel uses this too)
    uint64_t send_ns;
};
static_assert(sizeof(OrderMsg) == 32);

struct ExecReport {
    uint8_t  type;       // 'A' ack, 'F' fill, 'X' cancelled/expired, 'R' reject
    uint8_t  side;
    uint8_t  venue;
    uint8_t  reserved;
    int32_t  qty;        // fill qty for 'F', otherwise order qty
    int64_t  price;      // fill price for 'F'
    uint64_t cl_ord_id;
    int32_t  leaves;     // remaining open qty
    int32_t  reserved2;
    uint64_t exch_ns;
};
static_assert(sizeof(ExecReport) == 40);

#pragma pack(pop)

enum Tif : uint8_t { DAY = 0, IOC = 1 };

} // namespace hft::wire
