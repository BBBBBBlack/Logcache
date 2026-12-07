#!/usr/bin/env python3
"""Plot per-trace anonymous RSS from measure_cache_memory.py results."""

import argparse
import csv
from collections import defaultdict
from math import ceil
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.ticker import MaxNLocator


METHODS = ("mlog", "segcache", "slab", "LHD")
PROFILES = ("wss", "largemem", "smallmem")
COLORS = {
    "mlog": "#d4593e",
    "segcache": "#365e81",
    "slab": "#d3a447",
    "LHD": "#608b72",
}
GIB = 1024 ** 3


def trace_order(trace):
    return (0, int(trace)) if trace.isdigit() else (1, trace)


def read_results(path):
    grouped = defaultdict(list)
    with path.open(newline="") as stream:
        reader = csv.DictReader(stream)
        required = {"method", "trace", "mem_profile", "status",
                    "anon_rss_time_avg_bytes", "anon_rss_sampled_max_bytes"}
        if not required.issubset(reader.fieldnames or ()):
            raise ValueError(f"missing required columns in {path}")
        for row in reader:
            if row["status"] != "ok":
                raise ValueError(f"incomplete result: {row['method']}/{row['trace']}/{row['mem_profile']}")
            key = (row["trace"], row["mem_profile"], row["method"])
            grouped[key].append((int(row["anon_rss_time_avg_bytes"]),
                                 int(row["anon_rss_sampled_max_bytes"])))

    traces = sorted({key[0] for key in grouped}, key=trace_order)
    if not traces:
        raise ValueError(f"no results in {path}")
    missing = [(trace, profile, method) for trace in traces
               for profile in PROFILES for method in METHODS
               if (trace, profile, method) not in grouped]
    if missing:
        raise ValueError(f"missing results: {missing}")
    return traces, grouped


def metric_value(grouped, trace, profile, method, column):
    samples = [run[column] for run in grouped[(trace, profile, method)]]
    return (sum(samples) / len(samples) if column == 0 else max(samples)) / GIB


def plot_metric(traces, grouped, column, output, source):
    rows = ceil((len(traces) + 1) / 4)
    fig, axes = plt.subplots(rows, 4, figsize=(17, 4.6 * rows), layout="constrained")
    axes = list(axes.flat) if rows > 1 else list(axes)
    width = 0.19
    for index, trace in enumerate(traces):
        ax = axes[index]
        for method_index, method in enumerate(METHODS):
            values = []
            for profile in PROFILES:
                values.append(metric_value(grouped, trace, profile, method, column))
            positions = [i + (method_index - 1.5) * width for i in range(3)]
            ax.bar(positions, values, width=width, color=COLORS[method],
                   label=method, zorder=3)
        ax.set_title(f"Trace {trace}", loc="left", fontsize=12, weight="bold")
        ax.set_xticks(range(3), PROFILES)
        ax.set_ylabel("Anonymous RSS (GiB)")
        ax.yaxis.set_major_locator(MaxNLocator(nbins=5))
        ax.grid(axis="y", color="#e6e2da", linewidth=0.8, zorder=0)
        ax.spines[["top", "right"]].set_visible(False)
        ax.tick_params(axis="x", labelsize=9)
    for ax in axes[len(traces) + 1:]:
        ax.set_visible(False)

    title = ("Time-averaged anonymous RSS" if column == 0
             else "Peak sampled anonymous RSS")
    fig.suptitle(title, fontsize=17, weight="bold")
    handles, labels = axes[0].get_legend_handles_labels()
    legend_ax = axes[len(traces)]
    legend_ax.axis("off")
    legend_ax.legend(handles, labels, ncol=2, loc="upper left",
                     bbox_to_anchor=(0.02, 0.9), frameon=False, fontsize=11)
    legend_ax.text(0.02, 0.54,
                   "Anonymous RSS includes cached objects\nand runtime allocations.\n"
                   "It is not metadata-only.",
                   transform=legend_ax.transAxes, va="top", fontsize=10,
                   color="#555555")
    legend_ax.text(0.02, 0.22, f"Source: {source.name}",
                   transform=legend_ax.transAxes, fontsize=9, color="#555555")
    fig.savefig(output.with_suffix(".png"), dpi=220, bbox_inches="tight")
    fig.savefig(output.with_suffix(".svg"), bbox_inches="tight")
    plt.close(fig)


def plot_all_traces(traces, grouped, output):
    fig, axes = plt.subplots(2, 1, figsize=(22, 10), sharex=True)
    labels = ("Time-averaged anonymous RSS", "Peak sampled anonymous RSS")
    all_values = [metric_value(grouped, trace, profile, method, column)
                  for column in (0, 1) for trace in traces
                  for profile in PROFILES for method in METHODS]
    for column, ax in enumerate(axes):
        for index, trace in enumerate(traces):
            if index % 2 == 0:
                ax.axvspan(index * 3 - 0.5, index * 3 + 2.5,
                           color="#f3f1eb", zorder=0)
            if index:
                ax.axvline(index * 3 - 0.5, color="#c9c6be", linewidth=0.8)
        for method_index, method in enumerate(METHODS):
            x_values = []
            y_values = []
            for trace_index, trace in enumerate(traces):
                for profile_index, profile in enumerate(PROFILES):
                    x_values.append(trace_index * 3 + profile_index +
                                    (method_index - 1.5) * 0.18)
                    y_values.append(metric_value(grouped, trace, profile, method, column))
            ax.scatter(x_values, y_values, color=COLORS[method], marker="D",
                       s=50, label=method, edgecolors="white", linewidths=0.5,
                       zorder=3)
        ax.set_yscale("log")
        ax.set_ylim(min(all_values) * 0.72, max(all_values) * 1.35)
        ax.set_xlim(-0.65, len(traces) * 3 - 0.35)
        ax.set_ylabel("Anonymous RSS (GiB, log scale)")
        ax.set_title(labels[column], loc="left", fontsize=13, weight="bold")
        ax.grid(axis="y", which="major", color="#dedbd4", linewidth=0.8,
                zorder=1)
        ax.spines[["top", "right"]].set_visible(False)
    axes[0].legend(ncol=4, loc="upper left", frameon=False, fontsize=11)
    axes[1].set_xticks(range(len(traces) * 3),
                       [profile for _ in traces for profile in ("WSS", "Large", "Small")],
                       fontsize=9)
    for index, trace in enumerate(traces):
        axes[1].text(index * 3 + 1, -0.17, f"Trace {trace}",
                     transform=axes[1].get_xaxis_transform(),
                     ha="center", va="top", fontsize=11, weight="bold")
    fig.suptitle("Anonymous RSS across all traces and memory profiles",
                 fontsize=17, weight="bold", y=0.99)
    fig.text(0.5, 0.015,
             "Each point summarizes a full run. Anonymous RSS includes cached objects and runtime allocations; it is not metadata-only.",
             ha="center", fontsize=9, color="#555555")
    fig.subplots_adjust(left=0.065, right=0.99, top=0.92, bottom=0.14, hspace=0.25)
    fig.savefig(output.with_suffix(".png"), dpi=220, bbox_inches="tight")
    fig.savefig(output.with_suffix(".svg"), bbox_inches="tight")
    plt.close(fig)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("summary", type=Path)
    parser.add_argument("--out-dir", type=Path,
                        help="Output directory (default: artifact/results/exp9/charts)")
    args = parser.parse_args()
    traces, grouped = read_results(args.summary)
    out_dir = args.out_dir or Path(__file__).resolve().parents[1] / "results/exp9/charts"
    out_dir.mkdir(parents=True, exist_ok=True)
    for column, filename in ((0, "anon_rss_time_average"), (1, "anon_rss_sampled_peak")):
        plot_metric(traces, grouped, column, out_dir / filename, args.summary)
    plot_all_traces(traces, grouped, out_dir / "anon_rss_all_traces")
    print(f"Wrote PNG and SVG charts to {out_dir}")


if __name__ == "__main__":
    main()
