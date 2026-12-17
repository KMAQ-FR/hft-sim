// Record format for the OMS audit log. The engine writes these into a shared-memory SPSC ring;
// the separate `oms_logger` process drains them to CSV. Every order lifecycle event is captured,
// plus sampled signal snapshots ('S') for research.
#pragma once
#include <cstdint>
#include "hft/spsc_ring.hpp"
#include "hft/shm.hpp"

namespace hft {

enum LogType : uint8_t {
    LOG_NEW_SENT    = 'N',  // child order sent to a venue
    LOG_ACK         = 'A',
    LOG_FILL        = 'F',
    LOG_CANCELLED   = 'X',  // cancelled / IOC remainder expired
    LOG_EXCH_REJECT = 'R',
    LOG_RISK_REJECT = 'K',  // blocked by pre-trade risk, never left the box
    LOG_SIGNAL      = 'S',  // sampled features + forecast
    LOG_CANCEL_SENT = 'C',  // cancel request sent for a resting order
};

struct LogRecord {
    uint64_t ts_ns;
    uint8_t  type;
    uint8_t  venue;
    uint8_t  side;
    uint8_t  reason;        // risk reject reason code
    int32_t  qty;
    uint64_t cl_ord_id;
    int64_t  price;
    int64_t  position;
    double   pnl;           // realised + unrealised, in ticks*shares
    double   f[4];          // features: microprice dev, queue imbalance, OFI, trade flow
    double   forecast;      // predicted mid change over horizon (ticks)
    double   mid;           // consolidated mid (ticks)
    uint64_t latency_ns;    // tick-to-trade for 'N', ack round trip for 'A'
};

using LogRing = SpscRing<LogRecord, 1 << 16>;
using LogShm  = ShmBlock<LogRing>;
inline constexpr const char* kLogShmName = "/hft_sim_oms_log";

} // namespace hft
