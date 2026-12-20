import csv, os, sys
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

R = sys.argv[1] if len(sys.argv) > 1 else "results"
WORKLOADS = ["steady", "bursty"]
MODES = [("nobp", "No backpressure", "tab:red"), ("bp", "Static backpressure", "tab:blue"), ("adapt", "Adaptive backpressure", "tab:green")]

def read(path):
    with open(path) as f:
        return list(csv.DictReader(f))

# 1) queue depth over time
fig, axes = plt.subplots(1, 2, figsize=(11, 4), sharey=True)
for ax, wl in zip(axes, WORKLOADS):
    for m, label, color in MODES:
        p = f"{R}/{m}_{wl}_queue.csv"
        if os.path.exists(p):
            rows = read(p)
            ax.plot([float(r["t_s"]) for r in rows], [int(r["q1_depth"]) for r in rows], label=label, color=color)
    ax.set_title(f"Queue depth - {wl} load"); ax.set_xlabel("time (s)"); ax.grid(alpha=.3)
axes[0].set_ylabel("items waiting in q1"); axes[0].legend()
plt.tight_layout(); plt.savefig(f"{R}/queue_depth.png", dpi=150); plt.close()

# 2) latency CDF
fig, axes = plt.subplots(1, 2, figsize=(11, 4), sharey=True)
for ax, wl in zip(axes, WORKLOADS):
    for m, label, color in MODES:
        p = f"{R}/{m}_{wl}_latency.csv"
        if os.path.exists(p):
            lat = sorted(float(r["latency_ms"]) for r in read(p))
            ax.plot(lat, [(i + 1) / len(lat) for i in range(len(lat))], label=label, color=color)
    ax.set_xscale("log"); ax.set_title(f"Latency CDF - {wl} load"); ax.set_xlabel("end-to-end latency (ms, log)"); ax.grid(alpha=.3)
axes[0].set_ylabel("fraction of items"); axes[0].legend()
plt.tight_layout(); plt.savefig(f"{R}/latency_cdf.png", dpi=150); plt.close()

# 3) summary table
if os.path.exists(f"{R}/summary.csv"):
    rows = read(f"{R}/summary.csv")
    print(f"{'mode':<6}{'load':<8}{'thru/s':>8}{'p50':>9}{'p95':>9}{'p99':>9}{'max':>9}{'peak_q':>8}{'avg_hi':>8}")
    for r in rows:
        print(f"{r['mode']:<6}{r['workload']:<8}{float(r['throughput_per_s']):>8.0f}{float(r['p50_ms']):>9.1f}"
              f"{float(r['p95_ms']):>9.1f}{float(r['p99_ms']):>9.1f}{float(r['max_ms']):>9.1f}{r['peak_q1']:>8}{float(r['avg_high']):>8.0f}")

# 4) trade-off: static watermark sweep vs adaptive (bursty load)
if os.path.exists(f"{R}/sweep/summary.csv"):
    sw = read(f"{R}/sweep/summary.csv")
    fig, ax = plt.subplots(figsize=(6, 4.2))
    xs = [float(r["p99_ms"]) for r in sw]; ys = [float(r["throughput_per_s"]) for r in sw]
    ax.plot(xs, ys, "o-", color="tab:blue", label="Static backpressure (different high marks)")
    for r in sw:
        ax.annotate(f"high={float(r['avg_high']):.0f}", (float(r["p99_ms"]), float(r["throughput_per_s"])),
                    textcoords="offset points", xytext=(6, -10), fontsize=8)
    for r in read(f"{R}/summary.csv"):
        if r["workload"] == "bursty" and r["mode"] in ("adapt", "nobp"):
            ax.plot([float(r["p99_ms"])], [float(r["throughput_per_s"])], "s", ms=9,
                    color="tab:green" if r["mode"] == "adapt" else "tab:red",
                    label="Adaptive" if r["mode"] == "adapt" else "No backpressure")
    ax.set_xlabel("p99 latency (ms)  <- lower is better"); ax.set_ylabel("throughput (items/s)  higher is better ->")
    ax.set_title("Latency vs throughput trade-off (bursty load)"); ax.grid(alpha=.3); ax.legend(fontsize=8)
    plt.tight_layout(); plt.savefig(f"{R}/tradeoff.png", dpi=150); plt.close()

# 5) how the adaptive controller moved the high watermark
p = f"{R}/adapt_bursty_queue.csv"
if os.path.exists(p):
    rows = read(p)
    fig, ax = plt.subplots(figsize=(7, 3.5))
    ax.plot([float(r["t_s"]) for r in rows], [int(r["q1_depth"]) for r in rows], color="tab:green", label="queue depth")
    ax.plot([float(r["t_s"]) for r in rows], [int(r["high_mark"]) for r in rows], "--", color="black", label="high watermark")
    ax.set_xlabel("time (s)"); ax.set_ylabel("items"); ax.set_title("Adaptive controller (bursty load)")
    ax.grid(alpha=.3); ax.legend(); plt.tight_layout(); plt.savefig(f"{R}/adaptive_watermark.png", dpi=150); plt.close()

print(f"\nSaved graphs in {R}/: queue_depth.png, latency_cdf.png, tradeoff.png, adaptive_watermark.png")
