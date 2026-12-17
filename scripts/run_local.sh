#!/usr/bin/env bash
# Runs the full stack on one machine: exchange -> engine -> oms_logger, then the research report.
#
#   ./scripts/run_local.sh                     # 60 s, maker mode
#   SECONDS_RUN=120 ./scripts/run_local.sh --mode taker
#   SPIN=1 ./scripts/run_local.sh               # busy-poll + pinning (needs >= 6 free cores)
#   ONLOAD=1 ./scripts/run_local.sh             # run the engine under Solarflare OpenOnload (kernel bypass)
#
# Any extra arguments are passed to the engine (e.g. --maker-venue 1 --entry-ticks 0.8).
set -euo pipefail
cd "$(dirname "$0")/.."

RUN=${SECONDS_RUN:-60}
LOGDIR=${LOGDIR:-logs}
mkdir -p "$LOGDIR"
[ -x build/engine ] || { cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j; }

EX_ARGS=(--seconds $((RUN + 5)))
EN_ARGS=(--seconds "$RUN")
if [ "${SPIN:-0}" = "1" ]; then
  # core plan for an 8-core box: 2 exchange, 3 engine net-io, 4 engine strategy (leave 0-1 for the OS)
  EX_ARGS+=(--spin --core 2)
  EN_ARGS+=(--spin --io-core 3 --strat-core 4 --mlock)
fi
PREFIX=()
if [ "${ONLOAD:-0}" = "1" ]; then PREFIX=(onload --profile=latency); fi

echo ">> exchange";  ./build/exchange "${EX_ARGS[@]}" > "$LOGDIR/exchange.out" 2>&1 &
EX_PID=$!
sleep 0.5
echo ">> engine ($RUN s)"; "${PREFIX[@]}" ./build/engine "${EN_ARGS[@]}" "$@" > "$LOGDIR/engine.out" 2>&1 &
EN_PID=$!
sleep 0.3
echo ">> oms_logger"; ./build/oms_logger --dir "$LOGDIR" > "$LOGDIR/logger.out" 2>&1 &
LG_PID=$!

trap 'kill $EN_PID $EX_PID $LG_PID 2>/dev/null || true' INT TERM
wait $EN_PID || true
wait $LG_PID || true
kill $EX_PID 2>/dev/null || true

cat "$LOGDIR/engine.out"
cat "$LOGDIR/logger.out"
python3 research/analyze.py "$LOGDIR" 50 || echo "(research report skipped: needs python3 with pandas + matplotlib)"
