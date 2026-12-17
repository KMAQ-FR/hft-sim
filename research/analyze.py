"""Research report for a run: does the forecast actually predict, and did the strategy make money?

Usage:  python3 research/analyze.py [logs_dir] [horizon_ms]

Reads logs/signals.csv and logs/orders.csv written by oms_logger and prints:
  - information coefficient (IC) of each feature and of the combined forecast vs the realised
    mid move over the horizon (Pearson and rank/Spearman)
  - a decile table: mean realised move per forecast decile, compared with the cost of trading
  - P&L / fills summary by venue, risk rejections
and saves research/report.png.
"""
import sys
import os
import numpy as np
import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

logs = sys.argv[1] if len(sys.argv) > 1 else "logs"
horizon_ms = float(sys.argv[2]) if len(sys.argv) > 2 else 50.0
out_png = os.path.join(os.path.dirname(os.path.abspath(__file__)), "report.png")

sig = pd.read_csv(os.path.join(logs, "signals.csv")).sort_values("ts_ns").reset_index(drop=True)
orders = pd.read_csv(os.path.join(logs, "orders.csv"))

# Realised future move: mid at the first sample at or after t + horizon, minus mid at t (ticks).
fut = sig[["ts_ns", "mid"]].rename(columns={"ts_ns": "ts_fut", "mid": "mid_fut"})
sig["ts_target"] = sig["ts_ns"] + int(horizon_ms * 1e6)
sig = pd.merge_asof(sig, fut, left_on="ts_target", right_on="ts_fut", direction="forward")
sig["realised"] = sig["mid_fut"] - sig["mid"]
live = sig.dropna(subset=["realised"])
live = live[live["forecast"] != 0.0]          # after forecaster warm-up

features = ["f_microprice", "f_imbalance", "f_ofi", "f_tradeflow", "forecast"]
print(f"\n=== Predictive power over {horizon_ms:.0f} ms ({len(live):,} samples) ===")
print(f"{'signal':<14}{'IC (Pearson)':>14}{'IC (rank)':>12}")
ics = {}
for f in features:
    p = live[f].corr(live["realised"])
    s = live[f].rank().corr(live["realised"].rank())
    ics[f] = p
    print(f"{f:<14}{p:>14.3f}{s:>12.3f}")

live = live.copy()
live["decile"] = pd.qcut(live["forecast"], 10, labels=False, duplicates="drop")
dec = live.groupby("decile").agg(forecast=("forecast", "mean"), realised=("realised", "mean"), n=("realised", "size"))
print("\n=== Forecast deciles (ticks) ===")
print(dec.round(3).to_string())
print("A taker round trip costs roughly one spread (~1-2 ticks) plus two fees (~0.2 ticks).")
print("Only the extreme deciles can clear that; the entry threshold in the engine encodes this.")

fills = orders[orders["event"] == "F"]
sent = orders[orders["event"] == "N"]
print("\n=== Trading ===")
print(f"child orders sent: {len(sent)}   fills: {len(fills)}   risk rejects: {(orders['event'] == 'K').sum()}")
if len(fills):
    print(fills.groupby("venue").agg(fills=("qty", "size"), qty=("qty", "sum")).to_string())
if len(orders):
    print(f"final P&L (incl. fees): {orders['pnl'].iloc[-1]:.2f}")
if len(sent) and "latency_ns" in sent:
    lat = sent["latency_ns"] / 1000
    print(f"tick-to-trade us: p50={lat.median():.1f}  p90={lat.quantile(0.9):.1f}")

fig, ax = plt.subplots(2, 2, figsize=(12, 8))
ax[0, 0].bar(dec.index, dec["realised"], color="#2c7fb8")
ax[0, 0].plot(dec.index, dec["forecast"], "o-", color="#d95f0e", label="mean forecast")
ax[0, 0].axhline(0, color="grey", lw=0.8)
ax[0, 0].set_title(f"Realised {horizon_ms:.0f} ms move by forecast decile")
ax[0, 0].set_xlabel("forecast decile"); ax[0, 0].set_ylabel("ticks"); ax[0, 0].legend()

samp = live.sample(min(len(live), 5000), random_state=0)
ax[0, 1].scatter(samp["forecast"], samp["realised"], s=3, alpha=0.3, color="#2c7fb8")
ax[0, 1].set_title("Forecast vs realised (sample)"); ax[0, 1].set_xlabel("forecast (ticks)"); ax[0, 1].set_ylabel("realised (ticks)")

ax[1, 0].barh(list(ics.keys()), list(ics.values()), color="#41ab5d")
ax[1, 0].axvline(0, color="grey", lw=0.8)
ax[1, 0].set_title("Information coefficient (out-of-sample)")

t0 = sig["ts_ns"].iloc[0]
ax[1, 1].plot((sig["ts_ns"] - t0) / 1e9, sig["pnl"], color="#2c7fb8", label="P&L")
ax2 = ax[1, 1].twinx()
ax2.step((sig["ts_ns"] - t0) / 1e9, sig["position"], color="#d95f0e", alpha=0.5, where="post", label="position")
ax[1, 1].set_title("P&L (incl. fees) and position"); ax[1, 1].set_xlabel("seconds"); ax[1, 1].set_ylabel("P&L"); ax2.set_ylabel("shares")

fig.tight_layout()
fig.savefig(out_png, dpi=110)
print(f"\nsaved {out_png}")
