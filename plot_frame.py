import csv, os, sys
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

R = sys.argv[1] if len(sys.argv) > 1 else "results/frame"
DUR = float(sys.argv[2]) if len(sys.argv) > 2 else 10.0   # run length (s) the intensive phases are scaled to
SCN = [("smooth", "Smooth GPU"), ("spikes", "GPU spikes"), ("overload", "Overloaded"), ("intensive", "Intensive GFX")]
MODES = [("nobp", "No backpressure", "tab:red"), ("bp", "Backpressure", "tab:blue")]

def read(p):
    with open(p) as f:
        return list(csv.DictReader(f))

# 1) latency of every displayed frame over time
fig, axes = plt.subplots(1, len(SCN), figsize=(18, 3.8), sharey=True)
for ax, (s, title) in zip(axes, SCN):
    for m, label, color in MODES:
        p = f"{R}/{m}_{s}_frames.csv"
        if os.path.exists(p):
            rows = read(p)
            ax.plot([float(r["t_s"]) for r in rows], [float(r["latency_ms"]) for r in rows], color=color, label=label, lw=1.3)
    if s == "intensive":                       # shade the scripted phases (fractions of the run)
        tmax = DUR
        for a, b, name, col in ((0, .15, "calm", "green"), (.15, .30, "ramp", "gold"), (.30, .60, "heavy", "red"),
                                (.60, .70, "stream", "purple"), (.70, .85, "recover", "gold"), (.85, 1, "calm", "green")):
            ax.axvspan(a * tmax, b * tmax, color=col, alpha=.07)
            ax.text((a + b) / 2 * tmax, 0.97, name, transform=ax.get_xaxis_transform(), ha="center", va="top", fontsize=7, color="gray")
    ax.set_title(title); ax.set_xlabel("time (s)"); ax.grid(alpha=.3)
axes[0].set_ylabel("input-to-screen latency (ms)"); axes[0].legend()
plt.tight_layout(); plt.savefig(f"{R}/frame_latency.png", dpi=150); plt.close()

# 2) summary: p99 latency and missed refreshes
if os.path.exists(f"{R}/summary.csv"):
    rows = read(f"{R}/summary.csv")
    last = {}
    for r in rows: last[(r["mode"], r["scenario"])] = r         # newest run wins
    fig, (a1, a2) = plt.subplots(1, 2, figsize=(11, 3.8))
    w = 0.38
    for j, (m, label, color) in enumerate(MODES):
        xs = [i + (j - 0.5) * w for i in range(len(SCN))]
        a1.bar(xs, [float(last[(m, s)]["lat_p99_ms"]) if (m, s) in last else 0 for s, _ in SCN], w, color=color, label=label)
        a2.bar(xs, [float(last[(m, s)]["missed_refresh_pct"]) if (m, s) in last else 0 for s, _ in SCN], w, color=color, label=label)
    for a, t, yl in ((a1, "p99 latency (lower is better)", "ms"), (a2, "Missed refreshes (lower is smoother)", "% of refresh ticks")):
        a.set_xticks(range(len(SCN))); a.set_xticklabels([t2 for _, t2 in SCN]); a.set_title(t); a.set_ylabel(yl); a.grid(alpha=.3, axis="y")
    a1.legend(); plt.tight_layout(); plt.savefig(f"{R}/frame_smoothness.png", dpi=150); plt.close()

    print(f"{'mode':<6}{'scenario':<10}{'p99 ms':>8}{'shown':>7}{'game':>6}{'missed%':>9}{'hitch':>6}{'jitter':>8}{'1%low':>7}")
    for (m, s), r in sorted(last.items(), key=lambda kv: ([x for x, _ in SCN].index(kv[0][1]), kv[0][0])):
        print(f"{m:<6}{s:<10}{float(r['lat_p99_ms']):>8.0f}{float(r['displayed_fps']):>7.0f}{float(r['game_fps']):>6.0f}"
              f"{float(r['missed_refresh_pct']):>9.1f}{r['hitches']:>6}{float(r['frame_time_jitter_ms']):>8.2f}{float(r['one_pct_low_fps']):>7.0f}")
print(f"\nSaved: {R}/frame_latency.png, {R}/frame_smoothness.png")
