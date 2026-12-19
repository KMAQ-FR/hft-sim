"""Chart for the historical replay (build/replay writes research/replay/<SYM>_replay.csv).

Usage:  python3 research/replay_plot.py [SYMBOL]      -> research/replay/replay_report.png
"""
import os
import sys
import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

sym = sys.argv[1] if len(sys.argv) > 1 else "MSFT"
here = os.path.dirname(os.path.abspath(__file__))
df = pd.read_csv(os.path.join(here, "replay", f"{sym}_replay.csv"))

BLUE, ORANGE = "#257de0", "#f47230"          # categorical slots 1-2 (validated default palette)
INK, INK2, GRID = "#191919", "#666666", "#e6e6e6"
SIM_IC = 0.32                                 # simulator, 60 s maker run, 50 ms horizon (README)

def val(h, kind, key):
    r = df[(df.horizon_ms == h) & (df.kind == kind) & (df.key.astype(str) == str(key))]
    return float(r.value.iloc[0])

plt.rcParams.update({"font.family": "DejaVu Sans", "font.size": 10, "axes.edgecolor": INK2,
                     "axes.labelcolor": INK2, "xtick.color": INK2, "ytick.color": INK2})
fig, ax = plt.subplots(1, 3, figsize=(15, 4.8), gridspec_kw={"width_ratios": [1.1, 1.4, 1.1]})
fig.patch.set_facecolor("white")

def tidy(a):
    for s in ("top", "right"):
        a.spines[s].set_visible(False)
    a.grid(axis="y", color=GRID, linewidth=0.8)
    a.set_axisbelow(True)

# 1. Information: walk-forward IC, simulator vs real data
labels = ["Simulator\n50 ms", f"{sym} real\n50 ms", f"{sym} real\n1 s", f"{sym} real\n10 s"]
vals = [SIM_IC, val(50, "summary", "ic"), val(1000, "summary", "ic"), val(10000, "summary", "ic")]
cols = [ORANGE, BLUE, BLUE, BLUE]
bars = ax[0].bar(labels, vals, color=cols, width=0.6, edgecolor="white", linewidth=2)
for b, v in zip(bars, vals):
    ax[0].text(b.get_x() + b.get_width() / 2, v + 0.008, f"{v:.2f}", ha="center", color=INK, fontsize=10)
ax[0].set_ylim(0, 0.4)
ax[0].set_ylabel("IC: corr(forecast, realised mid move)")
ax[0].set_title("1. The forecast predicts on real data", loc="left", color=INK, fontsize=11, fontweight="bold")
tidy(ax[0])

# 2. Application: deciles of |forecast| at 10 s, gain vs cost of crossing the spread
H = 10000
d = list(range(1, 11))
gain = [val(H, "decile_gain", k) for k in d]
spread = [val(H, "decile_spread", k) for k in d]
ax[1].bar(d, gain, color=BLUE, width=0.7, edgecolor="white", linewidth=2, label="Avg move in forecast direction")
ax[1].plot(d, spread, color=INK2, linewidth=2, linestyle="--", label="Cost of a round trip (one spread)")
ax[1].text(10.4, spread[-1], f"spread ≈ {spread[-1]:.2f}", va="center", color=INK2, fontsize=9)
ax[1].text(10, gain[-1] + 0.03, f"{gain[-1]:.2f}", ha="center", color=INK, fontsize=10)
ax[1].set_xticks(d)
ax[1].set_xlabel("Forecast strength decile (10 = strongest)")
ax[1].set_ylabel("ticks per share")
ax[1].set_xlim(0.4, 11.4)
ax[1].set_ylim(-0.1, 1.25)
ax[1].legend(frameon=False, loc="upper left", fontsize=9)
ax[1].set_title("2. ...but the edge is smaller than the spread (10 s)", loc="left", color=INK, fontsize=11, fontweight="bold")
tidy(ax[1])

# 3. Which features carry it (1 s horizon)
names = {"microprice": "Micro-price", "queue_imbalance": "Queue imbalance", "ofi": "Order-flow imbalance", "trade_flow": "Trade flow"}
fi = [(names[k], val(1000, "feature_ic", k)) for k in names]
fi.sort(key=lambda t: t[1])
y = range(len(fi))
ax[2].barh(list(y), [v for _, v in fi], color=BLUE, height=0.55, edgecolor="white", linewidth=2)
for i, (_, v) in enumerate(fi):
    ax[2].text(v + 0.005, i, f"{v:.2f}", va="center", color=INK, fontsize=10)
ax[2].set_yticks(list(y))
ax[2].set_yticklabels([n for n, _ in fi])
ax[2].set_xlim(0, 0.3)
ax[2].set_xlabel("single-feature IC, 1 s horizon")
ax[2].set_title("3. Book-shape signals carry it", loc="left", color=INK, fontsize=11, fontweight="bold")
for s in ("top", "right"):
    ax[2].spines[s].set_visible(False)
ax[2].grid(axis="x", color=GRID, linewidth=0.8)
ax[2].set_axisbelow(True)

n = int(val(1000, "summary", "n"))
fig.suptitle(f"HFT Sim on real Nasdaq data: {sym}, 21 June 2012 (LOBSTER), same C++ feed handler, signals and forecaster",
             x=0.01, ha="left", color=INK, fontsize=13, fontweight="bold")
fig.text(0.01, 0.005, "Walk-forward: every prediction is scored before the model learns from it. "
         f"{n:,} predictions at 1 s. Spread and moves in ticks ($0.01).", color=INK2, fontsize=9)
fig.tight_layout(rect=(0, 0.03, 1, 0.94))
out = os.path.join(here, "replay", "replay_report.png")
fig.savefig(out, dpi=110)
print("saved", out)
