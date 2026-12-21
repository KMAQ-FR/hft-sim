# hft-sim: a low-latency trading stack you can run on a laptop

A complete, working model of how a high-frequency trading system is built, from the exchange's
matching engine to the order hitting the wire. It is written in C++20, plus a Verilog FPGA trigger and a Python research report.

**Try it in your browser: https://kmaq-fr.github.io/hft-sim/** — the same market, signals, strategy and risk checks ported to JavaScript, with live order books, latency and tech-stack controls, a kill switch and one-click experiments. No install needed.

Built by Kabeer Danish with some help from Claude, as a learning project in market microstructure and low-latency systems.

```
                    ┌─────────────── simulated exchange (exchange) ───────────────┐
                    │ VENUE_A (co-located, 5 µs)        VENUE_B (remote, 150 µs)  │
                    │ matching engine · background market · wire-latency model    │
                    └──────┬───────────── multicast UDP L2 feed ─────────────▲────┘
                           │                                                 │ UDP order entry
            ┌──────────────▼──────────── trading engine (engine) ────────────┴────────┐
 core 3     │ [net-io thread]  feed handlers (seq gaps, snapshots, L2 book) + exec RX │
            │        │  lock-free SPSC ring, 64-byte events                           │
 core 4     │ [strategy thread] signals → online forecast → maker/taker decision      │
            │        → smart order router → pre-trade risk → send → OMS              │
            └────────┬────────────────────────────────────────────────────────────────┘
                     │ shared-memory SPSC ring (no disk I/O on the hot path)
            ┌────────▼────────┐        ┌──────────────────────┐
            │  oms_logger     │ ─────► │ research/analyze.py  │  IC, deciles, P&L chart
            └─────────────────┘  CSV   └──────────────────────┘
   fpga/tick_to_trade.v : the same feed parsed in hardware, order decision in 25.6 ns
```

## What is real and what is simulated

| Requested piece | What this project does | Real-world equivalent |
|---|---|---|
| Exchange co-location | Every packet between you and a venue waits for that venue's wire latency (5 µs vs 150 µs). You can measure the money that distance costs. | Renting a rack in the exchange data centre |
| Multicast UDP | Real IP multicast sockets, per-venue groups, sequence numbers, gap detection, snapshot recovery | Exchange market-data feeds such as ITCH-style or NSE TBT-style feeds |
| Bypass NICs (OpenOnload, DPDK) | Plain BSD sockets, so `onload ./build/engine` accelerates the binary unchanged. There's also an optional DPDK poll-mode receiver (`engine/dpdk_rx.cpp`). | Solarflare/AMD X2/X3 NICs, ef_vi, DPDK |
| FPGA tick-to-trade | Synthesizable Verilog that parses the feed at 64 bits/cycle and fires an order 4 cycles (25.6 ns) after a packet starts. It comes with a self-checking testbench. | Alveo-class boards sitting in the packet path |
| C++ lock-free ring buffers | Cache-line-padded SPSC ring with cached indices and acquire/release ordering only | Standard practice |
| Shared memory | OMS audit log in POSIX shm, drained by a separate process | Standard practice |
| Thread affinity | `pthread_setaffinity_np`, optional `SCHED_FIFO`, `mlockall`, busy-poll mode | `isolcpus`, `nohz_full`, tuned kernels |
| Pre-trade limits | Max order size, max position (including working orders), notional, price collar, token-bucket rate limit, max open orders, stale-data guard, loss limit, and a manual kill switch that leaves only reduce-only orders | Broker and exchange risk gateways |
| Smart order router | Splits across venues by *effective* price = price + fee + learned latency cost | Multi-venue SOR |
| OMS logging | Full order state machine, P&L, fees, ack round-trip per venue, every event logged | Audit trail / drop copy |
| Forecasting from published science | Micro-price, queue imbalance, order-flow imbalance and trade flow, combined by online recursive least squares. It's scored walk-forward with no look-ahead. | Short-horizon alpha models |

**Simulated:** the market itself (background traders), the network (loopback with injected latency),
and the hardware. The *code* does real work: sockets, threads, atomics and matching are all genuine.

## Quick start (Linux)

```bash
sudo apt install build-essential cmake python3-pandas python3-matplotlib   # iverilog for the FPGA part
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
./build/unit_tests                 # ring, matching, gap recovery, risk, SOR, forecaster
./scripts/run_local.sh             # 60 s run: exchange + engine + logger + research report
make -C fpga sim                   # FPGA testbench (Icarus Verilog)
```

Useful variations:

```bash
./scripts/run_local.sh --mode taker           # cross the spread instead of quoting
./scripts/run_local.sh --maker-venue 1        # force quotes onto the REMOTE venue (co-location experiment)
touch /tmp/hft_kill                           # while running: engage the kill switch
SPIN=1 ./scripts/run_local.sh                 # busy-poll + core pinning (needs ≥ 6 free cores)
ONLOAD=1 ./scripts/run_local.sh               # kernel bypass on a Solarflare/AMD NIC
./build/bench_ring 2 3                        # raw cross-core ring latency, cores 2 → 3
```

Engine flags: `--entry-ticks --pull-ticks --skew-ticks --stop-ticks --clip --horizon-ms --max-hold-ms
--max-position --max-order-qty --max-loss --max-orders-per-s --io-core --strat-core --spin --mlock --realtime --no-trade`.
Exchange flags: `--latency-a-us --latency-b-us --rate-a --rate-b --sigma --alpha --mm-refresh-a-ms --mm-refresh-b-ms --seed`.

## Results from the build machine

These are single runs on a shared **2-vCPU cloud VM** with five busy threads, so the latency *tails* show
OS scheduling, not the code. On an isolated multi-core box with `SPIN=1`, expect single-digit µs.

| Measure | Result |
|---|---|
| Unit tests | 6/6 pass (5M items through the ring in order, gap → snapshot recovery, RLS recovers a known weight) |
| SPSC ring hand-off, core 0 → 1 | p50 0.43 µs |
| Strategy compute per book event | p50 0.21 µs |
| Feed: exchange → engine, VENUE_A / VENUE_B | p50 9 µs / 159 µs (the configured 5 / 150 µs plus stack) |
| Packets processed, sequence gaps, log drops | 287k, 0, 0 |
| Forecast quality, 50 ms horizon, out-of-sample | IC 0.32, hit rate 75 %, calibrated by decile |
| Taker mode, 45 s | P&L −2.65: edge ≈ cost, fees decide it |
| Maker mode, 60 s | P&L +815 (fees 80) |
| Co-location experiment, 40 s each | quotes at the 5 µs venue +1,149 vs the 150 µs venue +834, even though the remote venue has lower fees |
| Kill switch | engaged mid-run: 4,215 new orders blocked, position flattened, stayed flat |
| FPGA trigger | 6/6 testbench cases pass, order 25.6 ns after first beat |

**The two most important lessons the sim reproduces:**
1. **A real forecast is not the same as a profitable taker strategy.** Even the strongest forecast decile
   (~0.5 ticks) is smaller than the round-trip cost of crossing the spread. Firms mostly monetise these signals by
   *providing* liquidity and using the forecast to avoid being run over.
2. **Speed's main payoff here is in cancels.** Quoting at the co-located venue earns more because stale quotes
   get pulled before informed flow arrives.

**Important caveat:** the sim's market was designed to contain a learnable lag (market makers re-quote every 20–60 ms).
Profit here shows that the *machinery* works. It is **not** evidence that this strategy would make money in a real market,
where the same edge is contested by firms spending millions on latency. This project is for learning and is not
financial advice. Trading live needs broker/exchange approval for algorithms and real risk controls.

## Tested on real exchange data

`build/replay` runs a real trading day through the **same C++ feed handler, signal engine and forecaster**,
with the same parameters as the live engine. The data is LOBSTER's free sample of Nasdaq order-book messages
for **MSFT on 21 June 2012** (668,765 messages, 6.5 hours, 10 levels). Every add, cancel and execution is turned
into the engine's own wire packets and fed to `FeedHandler::on_packet`, exactly as the multicast thread would.

| Check | Result |
|---|---|
| Replay speed | whole day in ~65 ms (~100 ns per message, incl. three forecasters) |
| Sequence gaps | 0 |
| Rebuilt book vs LOBSTER's own order-book file | best bid/ask prices match at 15/15 checkpoints; sizes at 11/15 (some resting orders were placed while their level was outside the 10 visible levels) |

| Horizon | Walk-forward IC | Direction right when the mid moved | Strongest decile's move | Round-trip cost (one spread) |
|---|---|---|---|---|
| 50 ms | 0.32 | 84 % (7,864 moves) | 0.22 ticks | 1.27 ticks |
| 1 s | 0.23 | 75 % (6,120 moves) | 0.19 ticks | 1.05 ticks |
| 10 s | 0.21 | 65 % (11,419 moves) | 0.32 ticks | 1.01 ticks |

What it shows:
1. **The information is real, not an artefact of the simulator.** On real Nasdaq data the forecast's
   out-of-sample IC (0.21–0.32) is in the same range as in the sim (0.32). Queue imbalance and micro-price carry most
   of it (single-feature IC ≈ 0.23 at 1 s), as Gould & Bonart and Stoikov report.
2. **The application conclusion also holds.** Even the strongest decile moves about a fifth to a third of a tick,
   while crossing the spread and back costs about one tick. A taker strategy on this signal loses money on real
   data too, so the signal is only useful for passive quoting: deciding when to pull or skew quotes.
3. **Quoting with the signal** is tested in the next section, with queue position tracked from order IDs.

Mid moves are rare at short horizons (the mid is unchanged in 92 % of 50 ms windows), so "direction right"
counts only windows where the mid moved. A second sample (GOOG, level 5) is wired up but excluded: with only
5 visible levels the message-only rebuild matched the best prices at just 28/45 checkpoints, which is too
unreliable to report.

![Replay results](research/replay/replay_report.png)

```bash
./build/replay --messages MSFT_2012-06-21_34200000_57600000_message_10.csv \
               --checkpoints research/replay/MSFT_checkpoints.csv --name MSFT --out research/replay
python3 research/replay_plot.py MSFT
```
The message file (27.6 MB) is not in the repo. Get the LOBSTER sample from lobsterdata.com or a public mirror and
check its SHA-256: `669e5c35b1eab0f7336fa9ed919002e65b08d2aabd96bb4ae88d647184e7a18d`.

## Final test: does quoting on the signal work on real data?

The signal test above showed that taking liquidity on the forecast loses. `build/maker_replay` tests the other use, the
one the engine's maker mode is built on: quote 100 shares at the best bid and ask, earn the spread, and pull the quote
the forecast says is about to be run over. Same MSFT day, same feed handler, signals and 50 ms forecaster.

**Queue position comes from LOBSTER's order IDs.** A simulated quote joins the back of the queue, so every order
already resting at that price is ahead of it. Each later event at that level is then exact: an execution or cancel of
an order that was ahead moves us up; an execution of an order that joined *after* us means the aggressor already went
past our place, so we are filled; a trade through our price fills us too. A stricter rule (filled only when the price
trades through us) is reported alongside, so the result is a range. Orders take 10 µs to reach the exchange (1 ms in
one run), our small orders are assumed not to change the real data, and quoting stops 5 minutes before the close.

| Scenario (queue fill rule unless noted) | Fills | Value 10 s later, ¢/share | P&L, $ | P&L with rebate*, $ |
|---|---|---|---|---|
| Quote blind | 1,934 | −0.20 | −338 | +49 |
| Pull at 0.25 tick | 1,780 | −0.20 | −406 | −50 |
| Pull at 0.15 tick | 1,468 | −0.15 | −415 | −121 |
| Pull at 0.10 tick | 1,079 | −0.08 | −158 | +58 |
| Pull at 0.05 tick | 573 | +0.14 | −19 | +96 |
| Pull at 0.02 tick | 372 | +0.46 | +54 | +128 |
| Pull at 0.05 tick, 1 ms latency | 556 | +0.04 | +23 | +134 |
| Quote blind, strict fill rule | 94 | −0.56 | +278 | +297 |
| Pull at 0.05 tick, strict fill rule | 37 | −0.39 | −28 | −21 |

\* Assumed exchange rebate of $0.0020 per share for adding liquidity.

What it shows:
1. **Quoting blind loses to adverse selection on real data.** Fills are worth −0.20¢ a share ten seconds later. Only
   the rebate brings it to about break-even.
2. **Using the forecast to pull quotes turns that around**, and the effect grows steadily as the filter gets stricter:
   from −0.20¢ to +0.14¢ and +0.46¢ a share. That steady pattern is what you'd expect if the signal is real.
   With 1 ms latency instead of 10 µs, most of the gain disappears (+0.04¢), which is the co-location lesson again.
3. **It is small and not proven.** Day P&L is tens of dollars to about $130. Dollar P&L at this size is dominated
   by inventory moves (the strict-blind +$278 comes from ending short into a falling market, not from good fills),
   which is why the per-share value 10 s after each fill is the better measure. It is one stock on one day, the
   thresholds were compared on that same day, and the strict rule gives too few fills (37–94) to say more than that
   the fills it does give are the worst ones.

**The project's answer.** In both the simulator and real Nasdaq data, the order-book forecast is real but too small to
trade on directly. Its value is in market making: deciding when *not* to be in the queue. Testing that properly would
need many days and stocks, and thresholds chosen on one period and tested on another.

![Maker results](research/replay/maker_report.png)

```bash
./build/maker_replay --messages MSFT_2012-06-21_34200000_57600000_message_10.csv \
                     --checkpoints research/replay/MSFT_checkpoints.csv --name MSFT --out research/replay
python3 research/maker_plot.py MSFT
```

## Project status

Complete. The simulator, the C++ engine, the FPGA trigger, the browser app and both real-data tests are done.
If I picked it up again, the next steps would be more trading days and stocks, an out-of-sample threshold, and a
queue model that also handles orders already resting when the data starts (here they all count as ahead of us).

## Project layout

```
include/hft/        types, wire protocol, SPSC ring, shm, sys (pinning/clock/backoff), latency histogram, UDP, config
exchange/           order_book.hpp (price-time matching), exchange_main.cpp (venues, background market, colo delay)
engine/             feed_handler, signals, forecaster (RLS), risk, sor, oms, strategy, engine_main, dpdk_rx (optional)
logger/             oms_logger: shared memory → CSV
fpga/               tick_to_trade.v + self-checking testbench, Makefile
research/           analyze.py → report.png (IC, deciles, P&L); replay_plot.py, maker_plot.py and replay/ (real-data results)
replay/             replay_main.cpp (signal test) and maker_replay.cpp (quoting test with queue position) on real LOBSTER data; lobster.hpp
tests/              unit_tests.cpp, bench_ring.cpp
scripts/            run_local.sh
docs/               ARCHITECTURE.md (design notes, going to real hardware, next steps), index.html (browser app)
```

## The science behind the signals

- Cont, Kukanov & Stoikov (2014), *The price impact of order book events*, Journal of Financial Econometrics:
  short-horizon price changes are approximately linear in order-flow imbalance (OFI).
- Stoikov (2018), *The micro-price: a high-frequency estimator of future prices*, Quantitative Finance.
- Gould & Bonart (2016), *Queue imbalance as a one-tick-ahead price predictor in a limit order book*,
  Market Microstructure and Liquidity.
- Budish, Cramton & Shim (2015), *The high-frequency trading arms race*, Quarterly Journal of Economics.
  This explains why latency races exist at all, and it motivates the co-location experiment.
