#!/usr/bin/env python3
"""Matplotlib figures for docs/PERF_ANALYSIS.md from a battery results directory.

Reads what collect_analysis.py and the battery wrote and renders PNGs into
<results>/plots:

  throughput_and_fix.png            GB/s per transfer size: NIXL, omnikv-transfer,
                                    and omnikv-transfer with the send-gathering
                                    shim (experiments) against the sweep's medians
  sendmsg_gathering.png             the A/B as a dose-response: GB/s and the
                                    sender's kernel CPU time against the sendmsg
                                    batch size, for each transfer size
  microbench_chunk_sweep.png        plain sockets: GB/s and CPU-s per GiB
                                    against the send chunk size
  cpu_per_thread.png                CPU-seconds per GiB per thread and role
  latency_distribution.png          per-iteration latency, both engines

Units as in the sweep: GB/s = 1e9 B/s, times in microseconds.

  plot_analysis.py <results_dir> [--sweep <sweep results dir>]
"""

import argparse
import csv
import json
import os
import sys

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402
import numpy as np  # noqa: E402

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import collect_results as nixlbench  # noqa: E402  (the sweep's samples loader)

LABEL = {"nixl": "NIXL (UCX plugin, TCP)", "omnikv": "omnikv-transfer (TCP backend)"}
COLOR = {"nixl": "tab:orange", "omnikv": "tab:blue", "shim": "tab:green",
         "micro": "tab:purple"}
SWEEP = "20261204T152811Z_nixlbench_tcp"


def load(results, name):
    path = os.path.join(results, name)
    if not os.path.exists(path):
        return []
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def fmt_size(n):
    n = int(n)
    for factor, unit in ((1 << 20, "M"), (1 << 10, "K")):
        if n >= factor and n % factor == 0:
            return f"{n // factor}{unit}"
    return f"{n // 1024}K" if n >= 1024 else str(n)


def median(values):
    return float(np.median(values)) if values else float("nan")


def runs(results, phase):
    """[{...summary.json}] of a phase, first repeat per (engine, size, variant)."""
    base = os.path.join(results, phase)
    out = []
    if os.path.isdir(base):
        for name in sorted(os.listdir(base)):
            path = os.path.join(base, name, "summary.json")
            if os.path.exists(path):
                with open(path) as f:
                    out.append(json.load(f))
    return out


def save(fig, results, name):
    os.makedirs(os.path.join(results, "plots"), exist_ok=True)
    fig.tight_layout()
    fig.savefig(os.path.join(results, "plots", name), dpi=150)
    plt.close(fig)
    print("wrote", name)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("results")
    parser.add_argument("--sweep", help="results directory of the recorded sweep (for the 16-point medians)")
    args = parser.parse_args()
    results = args.results
    sweep = args.sweep or os.path.join(os.path.dirname(os.path.abspath(results)), SWEEP)

    experiments = load(results, "experiments.csv")
    micro = load(results, "microbench.csv")
    baseline = runs(results, "baseline")

    # ---- 1. The gap and its closure.
    fig, ax = plt.subplots(figsize=(11, 6.2))
    aggregate = load(sweep, "aggregate.csv")
    if aggregate:
        for engine in ("nixl", "omnikv"):
            rows = sorted((int(r["block_size"]), float(r["bw_gbs_median"])) for r in aggregate
                          if r["engine"] == engine)
            ax.plot([x for x, _ in rows], [y for _, y in rows], color=COLOR[engine], lw=2, alpha=0.85,
                    label=LABEL[engine] + (", 7-trial median" if engine == "omnikv" else ", 7-trial median"))
    if experiments:
        plain, shim = {}, {}
        for r in experiments:
            bucket = plain if r["variant"].startswith("plain") else \
                (shim if r["variant"] == "stash1024" else None)
            if bucket is not None:
                bucket.setdefault(int(r["block_size"]), []).append(float(r["bw_gbs"]))
        if plain:
            xs = sorted(plain)
            ax.plot(xs, [median(plain[x]) for x in xs], color=COLOR["omnikv"], marker="o", lw=0,
                    ms=9, mfc="none", label="omnikv-transfer, plain runs of the A/B")
        if shim:
            xs = sorted(shim)
            ax.plot(xs, [median(shim[x]) for x in xs], color=COLOR["shim"], marker="D", ms=7, lw=1.8,
                    label="omnikv-transfer + send-gathering shim (LD_PRELOAD experiment)")
    if micro:
        for msg in sorted({int(r["msg"]) for r in micro}):
            whole = [float(r["gbs"]) for r in micro if int(r["msg"]) == msg and r["recv"] == "0" and
                     (r["chunk"] == "0" or int(r["chunk"]) >= msg)]
            chunk64 = [float(r["gbs"]) for r in micro if int(r["msg"]) == msg and r["recv"] == "0" and
                       r["chunk"] == "65536"]
            if whole:
                ax.scatter([msg] * len(whole), whole, marker="x", color=COLOR["micro"], s=60, zorder=5,
                           label="plain sockets, one send() per message" if msg == min(
                               int(r["msg"]) for r in micro) else None)
            if chunk64:
                ax.scatter([msg] * len(chunk64), chunk64, marker="+", color=COLOR["micro"], s=70, zorder=5,
                           label="plain sockets, 64 KiB send()s" if msg == min(int(r["msg"]) for r in micro)
                           else None)
    ax.set_xscale("log", base=2)
    ax.set_xticks([4096, 16384, 65536, 262144, 1 << 20, 4 << 20, 16 << 20, 64 << 20, 128 << 20])
    ax.set_xticklabels([fmt_size(x) for x in ax.get_xticks()])
    ax.set_xlabel("Transfer size (bytes)")
    ax.set_ylabel("Throughput (GB/s, 10$^9$ B/s)")
    ax.set_ylim(0, 5)
    ax.grid(True, alpha=0.3)
    ax.set_title("CPU-to-CPU over loopback TCP, NIXLBench pairwise WRITE\n"
                 "the same binary with and without handing the kernel the 64 KiB writes in one sendmsg")
    ax.legend(loc="upper left", fontsize=9)
    save(fig, results, "throughput_and_fix.png")

    # ---- 2. Dose-response of the sendmsg batch size.
    if experiments:
        fig, axes = plt.subplots(1, 2, figsize=(13.5, 5.6))
        order = ["plain", "stash1", "stash2", "stash16", "stash1024"]
        names = ["plain\n16 per MiB", "control\n16 per MiB", "8 per MiB", "1 per MiB", "1 per frame"]
        sizes = sorted({int(r["block_size"]) for r in experiments})
        width = 0.8 / len(sizes)
        for index, size in enumerate(sizes):
            bw, cpu = [], []
            for variant in order:
                rows = [r for r in experiments if int(r["block_size"]) == size and r["variant"] == variant]
                bw.append(median([float(r["bw_gbs"]) for r in rows]) if rows else np.nan)
                cpu.append(median([float(r["initiator_sys_cpu_s_per_gib"]) for r in rows]) if rows else np.nan)
            positions = np.arange(len(order)) + (index - (len(sizes) - 1) / 2) * width
            axes[0].bar(positions, bw, width, label=f"{fmt_size(size)} transfers")
            axes[1].bar(positions, cpu, width)
        for ax, title, ylabel in zip(axes, ("Throughput", "Sender's kernel CPU time (initiator, sys)"),
                                     ("GB/s", "CPU-seconds per GiB")):
            ax.set_xticks(range(len(order)))
            ax.set_xticklabels(names, fontsize=9)
            ax.set_title(title)
            ax.set_ylabel(ylabel)
            ax.grid(True, axis="y", alpha=0.3)
        axes[0].legend(title="sendmsg syscalls the TCP path issues", fontsize=9, loc="upper center",
                       bbox_to_anchor=(0.5, -0.14), ncol=4)
        fig.suptitle("omnikv-transfer, unmodified binary, with the LD_PRELOAD send-gathering shim: "
                     "fewer, larger sendmsg calls")
        save(fig, results, "sendmsg_gathering.png")

    # ---- 3. Plain sockets.
    if micro:
        # 65,472 / 65,483 / 65,536 are 64 B apart: on a log axis they share one x
        # position, so they get a categorical panel of their own.
        near = (65472, 65483, 65536)
        fig, axes = plt.subplots(1, 4, figsize=(20.5, 5.6))
        ticks = sorted({int(r["chunk"]) for r in micro} - {0} - set(near))
        for msg in sorted({int(r["msg"]) for r in micro}):
            rows = [r for r in micro if int(r["msg"]) == msg and r["recv"] == "0" and int(r["chunk"]) not in near]
            # "Whole message" (chunk 0, or a chunk not smaller than the message) is
            # one send() per message: it belongs at x = message size.
            points = {}
            for r in rows:
                chunk = int(r["chunk"])
                x = msg if chunk == 0 or chunk >= msg else chunk
                points.setdefault(x, []).append(r)
            xs = sorted(points)
            label = f"{fmt_size(msg)} message"
            for panel, field in ((0, "gbs"), (1, "sender_cpu_s_per_gib"), (2, "receiver_cpu_s_per_gib")):
                axes[panel].plot(xs, [median([float(r[field]) for r in points[x]]) for x in xs],
                                 marker="o", label=label)
        titles = ("Throughput", "Sender CPU", "Receiver CPU", "The 64 KiB neighbourhood")
        ylabels = ("GB/s", "CPU-seconds per GiB", "CPU-seconds per GiB", "GB/s")
        for panel in range(3):
            ax = axes[panel]
            ax.set_xscale("log", base=2)
            ax.set_xticks(ticks)
            ax.set_xticklabels([fmt_size(x) for x in ticks], rotation=45, ha="right", fontsize=8)
            ax.set_xlabel("Bytes per send(); rightmost point: the whole message in one call", fontsize=9)
            ax.set_title(titles[panel])
            ax.set_ylabel(ylabels[panel])
            ax.grid(True, alpha=0.3)
        axes[0].legend(loc="upper left", fontsize=9)
        ax = axes[3]
        width = 0.8 / len(sorted({int(r["msg"]) for r in micro}))
        for index, msg in enumerate(sorted({int(r["msg"]) for r in micro})):
            values = [median([float(r["gbs"]) for r in micro if int(r["msg"]) == msg and r["recv"] == "0"
                              and int(r["chunk"]) == chunk]) for chunk in near]
            bars = ax.bar(np.arange(len(near)) + (index - 0.5) * width, values, width,
                          label=f"{fmt_size(msg)} message")
            for bar, value in zip(bars, values):
                ax.annotate(f"{value:.2f}", (bar.get_x() + bar.get_width() / 2, value), textcoords="offset points",
                            xytext=(0, 3), ha="center", fontsize=8)
        ax.set_xticks(range(len(near)))
        notes = {65483: "one MSS", 65536: "ASIO's chunk:\n53 B left over per call"}
        ax.set_xticklabels([f"{chunk:,} B\n{notes.get(chunk, '')}" for chunk in near], fontsize=8)
        ax.set_ylim(2.4, 3.8)
        ax.set_title(titles[3])
        ax.set_ylabel(ylabels[3])
        ax.grid(True, axis="y", alpha=0.3)
        ax.legend(loc="upper left", fontsize=9)
        fig.suptitle("Plain sockets, no library (tcp_stream_bench.c): 16 B header, then the payload "
                     "in send() calls of the given size; medians of the repeats")
        save(fig, results, "microbench_chunk_sweep.png")

    # ---- 4. CPU per thread.
    if baseline:
        keys = ["initiator main, user", "initiator main, sys", "initiator other threads, user",
                "initiator other threads, sys", "target main, user", "target main, sys",
                "target other threads, user", "target other threads, sys"]
        colors = ["#9ecae1", "#3182bd", "#fdae6b", "#e6550d", "#e5f5e0", "#a1d99b", "#c7e9c0", "#31a354"]

        def stack(ax, groups):
            bottoms = np.zeros(len(groups))
            for key, color in zip(keys, colors):
                values = []
                for _, _, rows in groups:
                    total = 0.0
                    for r in rows:
                        for t in r["threads"]:
                            place, kind = key.rsplit(", ", 1)[0], key.rsplit(", ", 1)[1]
                            main = t["main"]
                            matches = (place == "initiator main" and t["role"] == "initiator" and main) or \
                                      (place == "initiator other threads" and t["role"] == "initiator" and not main) or \
                                      (place == "target main" and t["role"] == "target" and main) or \
                                      (place == "target other threads" and t["role"] == "target" and not main)
                            if matches:
                                total += t["cpu_ms_u" if kind == "user" else "cpu_ms_s"] / 1000.0 / r["gib"]
                    values.append(total / len(rows))
                values = np.array(values)
                ax.bar(range(len(groups)), values, bottom=bottoms, color=color, label=key, width=0.7)
                bottoms += values
            ax.set_xticks(range(len(groups)))
            ax.set_xticklabels([f"{fmt_size(size)}\n{'omnikv' if engine == 'omnikv' else 'NIXL/UCX'}"
                                for size, engine, _ in groups], fontsize=9)
            ax.set_ylabel("CPU-seconds per GiB transferred")
            ax.grid(True, axis="y", alpha=0.3)

        all_groups = []
        for size in sorted({r["block_size"] for r in baseline}):
            for engine in ("omnikv", "nixl"):
                rows = [r for r in baseline if r["engine"] == engine and r["block_size"] == size]
                if rows:
                    all_groups.append((size, engine, rows))
        small = [g for g in all_groups if g[0] <= 64 << 10]
        large = [g for g in all_groups if g[0] > 64 << 10]
        panels = [p for p in (small, large) if p]
        fig, axes = plt.subplots(1, len(panels), figsize=(6.8 * len(panels), 5.8), squeeze=False)
        titles = ("4 KiB transfers", "4 MiB and 64 MiB transfers")
        for ax, groups, title in zip(axes[0], panels, titles[:len(panels)]):
            stack(ax, groups)
            ax.set_title(title)
            ax.set_ylim(top=ax.get_ylim()[1] * 1.04)
        axes[0][-1].legend(fontsize=8, ncol=1, loc="center left", bbox_to_anchor=(1.0, 0.5))
        fig.suptitle("CPU-seconds per GiB per thread and role: medians of the repeats, /proc per-thread "
                     "counters; NIXLBench's benchmark thread busy-polls the completion API")
        save(fig, results, "cpu_per_thread.png")

    # ---- 5. Latency distribution at one size: the largest with raw samples for both.
    with_samples = [r for r in baseline if os.path.exists(os.path.join(results, "baseline", r["run"], "samples.csv"))
                    and r["block_size"] <= (4 << 20)]
    sizes = sorted({r["block_size"] for r in with_samples})
    if sizes:
        size = max(sizes)
        series = {}
        for engine in ("omnikv", "nixl"):
            chunks = []
            for r in with_samples:
                if r["engine"] == engine and r["block_size"] == size:
                    values = nixlbench.load_samples(os.path.join(results, "baseline", r["run"], "samples.csv"))
                    tx = values.get((size, "transfer_duration"))
                    post = values.get((size, "post_duration"))
                    if tx and post:
                        chunks.append(np.array(post) + np.array(tx))   # the whole transfer, either engine
            if chunks:
                series[engine] = np.sort(np.concatenate(chunks))
        if series:
            fig, axes = plt.subplots(1, 2, figsize=(13.5, 5.6))
            for engine, data in series.items():
                axes[0].plot(data, np.arange(1, data.size + 1) / data.size, color=COLOR[engine],
                             label=f"{LABEL[engine]}, {data.size:,} iterations")
                axes[1].plot(data, 1 - np.arange(data.size) / data.size, color=COLOR[engine],
                             label=LABEL[engine])
            low = min(d[0] for d in series.values())
            high = np.percentile(max(series.values(), key=lambda d: d[-1]), 99.5)
            for ax in axes:
                ax.set_xlim(low * 0.95, high)
                ticks = plt.MaxNLocator(6).tick_values(low, high)
                ax.set_xticks([t for t in ticks if low * 0.95 <= t <= high])
                ax.set_xlabel("Latency of one transfer (us): post + post->completion, "
                              "same definition for both engines")
                ax.grid(True, alpha=0.3)
            axes[0].set_title(f"{fmt_size(size)} transfers: CDF")
            axes[0].set_ylim(0, 1.02)
            axes[1].set_yscale("log")
            axes[1].set_ylim(1e-4, 1.5)
            axes[1].set_title("Tail: share of iterations slower than x (log scale)")
            axes[1].legend(loc="upper right")
            save(fig, results, "latency_distribution.png")


if __name__ == "__main__":
    main()
