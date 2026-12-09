#!/usr/bin/env python3
"""Render the README figures from the synchronized Xavier NX transcode sweep."""
import csv
from pathlib import Path
from statistics import median

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

root = Path(__file__).resolve().parent
with (root / "xavier-stream-sweep.csv").open() as f:
    rows = [r for r in csv.DictReader(f) if r["driver"] == "generic"]

panels = [
    ("720p input", [("avc-hevc", "AVC → HEVC"), ("vp9-avc", "VP9 → AVC"),
                    ("mpeg2-vp9", "MPEG-2 → VP9"), ("vp9-hevc", "VP9 → HEVC"),
                    ("avc-mjpeg", "AVC → MJPEG")]),
    ("4K HEVC Main10 input", [("hevc-avc", "→ AVC"), ("hevc-vp9", "→ VP9"),
                              ("hevc-hevc", "→ HEVC")]),
]
styles = [("#155b82", "o"), ("#ad4d15", "s"), ("#19745c", "^"),
          ("#77539b", "D"), ("#685a15", "v")]
plt.rcParams.update({"font.size": 10, "svg.fonttype": "none", "svg.hashsalt": "tegra-vaapi"})
for metric, ylabel, filename in [
    ("aggregate_fps", "Aggregate frames per second", "transcode-fps.svg"),
    ("median_first_packet_ms", "Milliseconds to first packet", "transcode-latency.svg"),
]:
    fig, axes = plt.subplots(1, 2, figsize=(10.5, 4.5), sharey=True)
    for ax, (title, pairs) in zip(axes, panels):
        for (pair, label), (color, marker) in zip(pairs, styles):
            values = []
            for n in range(1, 7):
                samples = [float(r[metric]) for r in rows if r["pair"] == pair and int(r["streams"]) == n]
                if len(samples) != 2:
                    raise ValueError((pair, n, samples))
                values.append(median(samples))
            ax.plot(range(1, 7), values, color=color, marker=marker, lw=2, ms=5, label=label)
        ax.set(title=title, xlabel="Concurrent streams", xticks=range(1, 7))
        ax.grid(axis="y", color="#d9dee2", lw=0.7)
        ax.spines[["top", "right"]].set_visible(False)
        ax.legend(loc="upper center", bbox_to_anchor=(0.5, -0.22), ncol=2, frameon=False)
    axes[0].set_ylim(bottom=0)
    axes[0].set_ylabel(ylabel)
    fig.subplots_adjust(left=.08, right=.98, top=.91, bottom=.32, wspace=.12)
    fig.savefig(root / filename, metadata={"Date": None, "Title": ylabel + " on Xavier NX"})
    plt.close(fig)
