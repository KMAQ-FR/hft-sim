"""Chart for the real-data maker test (build/maker_replay writes research/replay/<SYM>_maker.csv).

Usage:  python3 research/maker_plot.py [SYMBOL]      -> research/replay/maker_report.png
"""
import os
import sys
import pandas as pd
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from PIL import Image

sym = sys.argv[1] if len(sys.argv) > 1 else "MSFT"
here = os.path.dirname(os.path.abspath(__file__))
df = pd.read_csv(os.path.join(here, "replay", f"{sym}_maker.csv"))

BLUE, ORANGE = "#257de0", "#f47230"          # categorical slots 1-2 (validated default palette)
INK, INK2, GRID = "#191919", "#666666", "#e6e6e6"
REBATE_C = 0.20                               # assumed rebate, cents/share

plt.rcParams.update({"font.family": "DejaVu Sans", "font.size": 10, "axes.edgecolor": INK2,
                     "axes.labelcolor": INK2, "xtick.color": INK2, "ytick.color": INK2})
fig, ax = plt.subplots(1, 2, figsize=(15, 5.2), gridspec_kw={"width_ratios": [1.6, 1]})
fig.patch.set_facecolor("white")

def tidy(a):
    for s in ("top", "right"):
        a.spines[s].set_visible(False)
    a.grid(axis="y", color=GRID, linewidth=0.8)
    a.set_axisbelow(True)

# 1. Queue model, 10 us: 10-second markout per share as the forecast filter gets stricter
q = df[(df.strict == 0) & (df.latency_us == 10)].copy()
q["order"] = q.pull.where(q.pull >= 0, 9.0)            # blind first, then loosest -> strictest pull
q = q.sort_values("order", ascending=False)
labels = ["Quote blind" if p < 0 else f"Pull at\n{p:.2f} tick" for p in q.pull]
cols = [ORANGE if p < 0 else BLUE for p in q.pull]
bars = ax[0].bar(labels, q.markout10_cents, color=cols, width=0.62, edgecolor="white", linewidth=2)
for b, v, n in zip(bars, q.markout10_cents, q.fills):
    y = v + (0.025 if v >= 0 else -0.025)
    ax[0].text(b.get_x() + b.get_width() / 2, y, f"{v:+.2f}", ha="center", va="bottom" if v >= 0 else "top", color=INK, fontsize=10,
               bbox=dict(boxstyle="square,pad=0.15", fc="white", ec="none"))
    ax[0].text(b.get_x() + b.get_width() / 2, -0.62, f"{n:,} fills", ha="center", color=INK2, fontsize=9)
ax[0].axhline(0, color=INK2, linewidth=1)
ax[0].axhline(-REBATE_C, color=INK2, linewidth=1.5, linestyle="--", zorder=1)
ax[0].text(len(q) - 0.45, -REBATE_C - 0.03, "break-even with a\n0.2¢ rebate", ha="right", va="top", color=INK2, fontsize=9)
ax[0].set_ylim(-0.68, 0.6)
ax[0].set_ylabel("cents per share, 10 s after the fill")
ax[0].set_title("1. Pulling on the forecast turns bad fills into good ones (queue model, 10 µs)",
                loc="left", color=INK, fontsize=11, fontweight="bold")
tidy(ax[0])

# 2. The strict 'price must trade through' rule: few fills, and only the worst ones
s = df[df.strict == 1].copy()
lab2 = ["Quote blind" if p < 0 else f"Pull at {p:.2f} tick" for p in s.pull]
cols2 = [ORANGE if p < 0 else BLUE for p in s.pull]
bars2 = ax[1].bar(lab2, s.markout10_cents, color=cols2, width=0.5, edgecolor="white", linewidth=2)
for b, v, n in zip(bars2, s.markout10_cents, s.fills):
    ax[1].text(b.get_x() + b.get_width() / 2, v - 0.025, f"{v:+.2f}", ha="center", va="top", color=INK, fontsize=10)
    ax[1].text(b.get_x() + b.get_width() / 2, 0.06, f"{n:,} fills", ha="center", color=INK2, fontsize=9)
ax[1].axhline(0, color=INK2, linewidth=1)
ax[1].set_ylim(-0.68, 0.6)
ax[1].set_title("2. Strict fill rule: only fills when price runs through you", loc="left", color=INK, fontsize=11, fontweight="bold")
tidy(ax[1])

fig.suptitle(f"Quoting on the forecast with real Nasdaq data: {sym}, 21 June 2012, queue position from LOBSTER order IDs",
             x=0.01, ha="left", color=INK, fontsize=13, fontweight="bold")
fig.text(0.01, 0.005, "100-share quotes at the best bid/ask, max position 500. Markout = value of each fill at the mid 10 s later "
         "(negative = adverse selection). One stock, one day; thresholds compared on the same day.", color=INK2, fontsize=9)
fig.tight_layout(rect=(0, 0.03, 1, 0.94))
out = os.path.join(here, "replay", "maker_report.png")
fig.savefig(out, dpi=110)
Image.open(out).convert("RGB").quantize(colors=48, method=Image.Quantize.MEDIANCUT).save(out, optimize=True)
print("saved", out)
