"""Render the inline scaling figures from the paired and extended Xavier runs."""
import json
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

root = Path(__file__).resolve().parent
paired = json.loads((root / "media-summary.json").read_text())
sweep = json.loads((root / "knee-summary.json").read_text())
backends = [("vaapi", "VA-API", "#155b82", "o"), ("nvmpi", "nvmpi", "#ad4d15", "s")]
plt.rcParams.update({"svg.fonttype": "none", "svg.hashsalt": "tegra-vaapi", "font.size": 11})


def save(fig, name):
    fig.savefig(root / name, bbox_inches="tight", metadata={"Date": None})
    path = root / name
    path.write_text("\n".join(line.rstrip() for line in path.read_text().splitlines()) + "\n")
    plt.close(fig)


fig, axes = plt.subplots(1, 3, figsize=(11.4, 3.3), sharey=True)
for ax, operation in zip(axes, ["Decode", "Encode", "Transcode"]):
    workloads = [r for r in paired if r["workload"].startswith(operation + " · ")]
    for backend, label, color, marker in backends:
        gains = [r["runs"]["2"][backend]["aggregate_fps"] /
                 r["runs"]["1"][backend]["aggregate_fps"] for r in workloads]
        offset = -0.18 if backend == "vaapi" else 0.18
        bars = ax.bar([i + offset for i in range(len(gains))], gains, 0.34, color=color, label=label)
        ax.bar_label(bars, fmt="%.2f×", fontsize=9, padding=3)
    names = [r["workload"].split(" · ")[1].replace(" → ", "\n→ ") for r in workloads]
    ax.set(title=operation, xticks=range(len(names)), xticklabels=names, ylim=(0, 2.3))
    ax.axhline(1, color="#555", linestyle=":", linewidth=1)
    ax.spines[["top", "right"]].set_visible(False)
axes[0].set_ylabel("2-stream fps / 1-stream fps")
fig.suptitle("Throughput gain from adding a second stream")
fig.legend(*axes[0].get_legend_handles_labels(), loc="lower center", ncol=2, frameon=False)
fig.subplots_adjust(bottom=.29, top=.80)
save(fig, "backend-scaling.svg")

fig, ax = plt.subplots(figsize=(9, 3.5), layout="constrained")
for backend, label, color, marker in backends:
    data = sweep["vaapi"]["medians"] if backend == "vaapi" else sweep["nvmpi"]
    key = "fps" if backend == "vaapi" else "aggregate_fps"
    counts = sorted(map(int, data))
    ax.plot(counts, [data[str(n)][key] for n in counts], marker=marker, color=color,
            label=label, linestyle="-" if backend == "vaapi" else "--")
ax.set(title="720p AVC → 480p AVC throughput on Xavier NX",
       xlabel="Concurrent streams", ylabel="Aggregate fps", xticks=[1, 2, 4, 6, 7, 8, 10, 12, 14, 16], ylim=(0, 425))
ax.spines[["top", "right"]].set_visible(False)
ax.grid(axis="y", alpha=.25)
ax.legend(frameon=False)
save(fig, "backend-avc-sweep.svg")
