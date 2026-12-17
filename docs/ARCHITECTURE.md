# Architecture and design notes

## 1. Hot path, step by step

1. **Packet arrives** on a multicast socket (`net/udp.hpp`). The network thread busy-polls non-blocking
   sockets, or spins and then sleeps when `--spin` is off. `rx_ns` is stamped immediately after `recv()`.
   That is where tick-to-trade starts.
2. **Feed handler** (`engine/feed_handler.hpp`) checks the sequence number. On a gap it marks the venue
   *stale* and tells the strategy once. It ignores incremental updates until the next snapshot (`'C'` message)
   rebuilds the book, and the strategy will not quote off a stale venue. The book is a flat array indexed
   by price: O(1) updates and no allocation.
3. **Top-of-book event** (64 bytes, one cache line) goes into the SPSC ring. Execution reports use the same
   ring, so the strategy sees market data and fills in arrival order.
4. **Strategy thread** (`engine/strategy.hpp`):
   - consolidates both venues into one best bid and offer
   - updates the four features (`signals.hpp`) and the online forecaster (`forecaster.hpp`)
   - **maker mode**: quotes at the touch, pulls a side when the forecast turns against it, skews by inventory,
     and flattens with an IOC on a strong adverse forecast or a stale position
   - **taker mode**: crosses when forecast > threshold + half spread + fee
5. **Smart order router** (`sor.hpp`) ranks venues by price + fee + latency × cost, where latency is learned
   from ack round trips. It splits size by displayed quantity.
6. **Pre-trade risk** (`risk.hpp`) runs on every child order. A failure never reaches the socket and is logged with a reason code.
7. **Send**: `sendto()`, then `t2t.record(now - rx_ns)`.
8. **OMS** (`oms.hpp`) moves the order through `SENT → WORKING → PARTIAL → FILLED / CANCELLED / REJECTED`,
   updates position, cash, fees and P&L, and writes an audit record into shared memory. If that ring is full,
   the record is counted as dropped instead of blocking.

## 2. Why each design choice

| Choice | Reason |
|---|---|
| Integer tick prices | Exact comparisons, no floating-point rounding on order prices |
| Packed fixed-size wire structs | Decode = `memcpy`. The same layout is parsed by the FPGA at fixed byte offsets |
| SPSC, not MPMC | One producer and one consumer per ring means no CAS, only two atomics, predictable latency |
| Cached head/tail indices | The producer rarely reads the consumer's cache line (and the reverse), which cuts coherence traffic |
| Direct-indexed OMS slots (`cl_ord_id & 4095`) | Sequential IDs: lookup without hashing |
| Logger in another process | Disk stalls, `fprintf`, page cache and the rest can never delay an order |
| Walk-forward RLS with forgetting | Adapts to regime change, can't look ahead, and the IC printed is honest |
| RLS covariance symmetrisation and reseed | Classic RLS goes numerically unstable after millions of updates. The unit test caught this |

## 3. Reading the forecaster weights

In the shipped run, `microprice` gets a *negative* weight while `imbalance` is strongly positive. That doesn't
mean micro-price predicts the wrong way: by itself its IC is +0.20. At the top of the book, micro-price deviation is
almost exactly (spread / 2) × imbalance, so the two are collinear and the regression shares their credit
arbitrarily. Look at single-feature ICs (from `research/analyze.py`) before reading meaning into combined weights.
Next steps: ridge regularisation, or dropping one of the pair.

## 4. Going to real hardware

1. **BIOS / kernel:** turn off C-states and turbo jitter, boot with `isolcpus=3-5 nohz_full=3-5 rcu_nocbs=3-5`,
   set the IRQ affinity of the NIC queues away from the trading cores, and use the `performance` governor.
2. **Run:** `SPIN=1 ./scripts/run_local.sh` pins the net thread to core 3 and the strategy to core 4, and turns on
   `mlockall`. Add `--realtime` for `SCHED_FIFO`.
3. **Kernel bypass:** on a Solarflare/AMD NIC, `ONLOAD=1` uses `onload --profile=latency` with no code changes.
   For DPDK, bind the NIC to `vfio-pci`, set up hugepages, build with `-DWITH_DPDK=ON` and run `dpdk_feed`.
   It was written against the DPDK ethdev API but couldn't be hardware-tested here.
4. **Timestamps:** swap `now_ns()` for NIC hardware timestamps (`SO_TIMESTAMPING`) to measure wire-to-wire.
5. **FPGA:** `fpga/tick_to_trade.v` is the decision core. A real board adds the 10G MAC/PCS IP, a UDP/IP
   parser in front, an order-packet serialiser behind, and AXI-Lite registers so the software strategy can set
   `buy_below / sell_above / max_qty / enable`. The typical split: software computes the forecast and thresholds,
   hardware reacts to the next tick.

## 5. Suggested next steps

- Replace the UDP order gateway with TCP (`TCP_NODELAY`) and a FIX- or OUCH-like session layer with sequence resend
- Add a gap-fill retransmission request channel next to the snapshot
- Model queue position for passive orders, which drives maker P&L in real markets
- Add a historical replay mode that feeds recorded packets back through the same feed handler, for deterministic backtests
- Turn the FPGA thresholds into a live AXI-Lite register file driven from the strategy thread
- Try a nonlinear model (gradient-boosted trees) offline in `research/` and compare its walk-forward IC with RLS
