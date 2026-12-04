#!/usr/bin/env python3
"""Matplotlib comparison plots for the NIXLBench results of run_sweep.sh.

Reads aggregate.csv, summary.csv and samples_summary.csv (written by
collect_results.py) from a results directory and renders PNGs into <results>/plots:

  throughput_vs_size.png            GB/s per block size, trials as faint lines
  latency_vs_size.png               average latency per transfer vs block size
  latency_breakdown.png             post time and post-to-completion time vs size
  iteration_latency_percentiles.png per-iteration p50 and p99 of the
                                    post-to-completion time (raw samples)
  relative_comparison.png           omnikv-transfer throughput relative to NIXL,
                                    and the latency difference per transfer

Units are NIXLBench's: GB/s means 10^9 bytes/s, times are microseconds.
"""

import argparse
import csv
import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

LABEL = {"nixl": "NIXL (UCX plugin, TCP)", "omnikv": "omnikv-transfer (TCP backend)"}
COLOR = {"nixl": "tab:orange", "omnikv": "tab:blue"}
MARKER = {"nixl": "s", "omnikv": "o"}


def load(results, name):
    with open(os.path.join(results, name), newline="") as f:
        return list(csv.DictReader(f))


def fmt_size(n):
    n = int(n)
    for factor, unit in ((1 << 20, "M"), (1 << 10, "K")):
        if n >= factor:
            return f"{n // factor}{unit}" if n % factor == 0 else f"{n / factor:g}{unit}"
    return str(n)


def points(rows, engine, field):
    xs = sorted(int(r["block_size"]) for r in rows if r["engine"] == engine)
    return xs, [float(next(r[field] for r in rows if r["engine"] == engine
                           and int(r["block_size"]) == x)) for x in xs]


def style(ax, blocks, ylabel, title, rotate=False):
    ax.set_xscale("log", base=2)
    ax.set_xticks(blocks)
    ax.set_xticklabels([fmt_size(b) for b in blocks],
                       rotation=45 if rotate else 0, ha="right" if rotate else "center")
    ax.set_xlabel("Transfer size (bytes)")
    ax.set_ylabel(ylabel)
    ax.set_title(title)
    ax.grid(True, which="major", alpha=0.3)
    ax.legend()


def sweep_note(results):
    """The configuration a figure was produced under, as a two-line title."""
    path = os.path.join(results, "sweep_config.txt")
    try:
        with open(path) as f:
            config = dict(line.rstrip("\n").split("=", 1) for line in f if "=" in line)
    except FileNotFoundError:
        return ""
    return (f"NIXLBench pairwise DRAM$\\rightarrow$DRAM WRITE over TCP, 1 thread, "
            f"batch {config.get('BATCH', '1')}, pipeline depth {config.get('PIPELINE_DEPTH', '1')}\n"
            f"median of {config.get('TRIALS', '?')} interleaved trials, faint lines = individual trials "
            f"(initiator on CPUs {config.get('INITIATOR_CPUS', '?')}, target on CPUs "
            f"{config.get('TARGET_CPUS', '?')})")


def trial_lines(ax, summary, engine, field):
    """One faint line per trial, to show the run-to-run spread."""
    for trial in sorted({r["trial"] for r in summary}):
        rows = sorted((int(r["block_size"]), float(r[field])) for r in summary
                      if r["engine"] == engine and r["trial"] == trial)
        if rows:
            ax.plot([x for x, _ in rows], [y for _, y in rows], color=COLOR[engine], alpha=0.18,
                    lw=1.0)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("results", help="directory written by run_sweep.sh + collect_results.py")
    args = parser.parse_args()
    results = args.results
    plots = os.path.join(results, "plots")
    os.makedirs(plots, exist_ok=True)

    aggregate, summary, samples = (load(results, name)
                                   for name in ("aggregate.csv", "summary.csv", "samples_summary.csv"))
    engines = [e for e in ("nixl", "omnikv") if any(r["engine"] == e for r in aggregate)]
    blocks = sorted({int(r["block_size"]) for r in aggregate})
    trials = len({r["trial"] for r in summary})
    note = sweep_note(results)

    def line(ax, rows, engine, field, label_suffix=""):
        xs, ys = points(rows, engine, field)
        ax.plot(xs, ys, color=COLOR[engine], marker=MARKER[engine], lw=2,
                label=f"{LABEL[engine]}{label_suffix}")

    def save(fig, name):
        fig.tight_layout()
        fig.savefig(os.path.join(plots, name), dpi=150)
        plt.close(fig)

    # 1. Throughput.
    fig, ax = plt.subplots(figsize=(11, 6))
    for engine in engines:
        trial_lines(ax, summary, engine, "bw_gbs")
    for engine in engines:
        line(ax, aggregate, engine, "bw_gbs_median")
    style(ax, blocks, "Throughput (GB/s, 10$^9$ B/s)", "Throughput vs transfer size\n" + note)
    save(fig, "throughput_vs_size.png")

    # 2. Latency: NIXLBench's "Avg Lat.", the timed loop divided by its iterations.
    fig, ax = plt.subplots(figsize=(11, 6))
    for engine in engines:
        trial_lines(ax, summary, engine, "avg_lat_us")
    for engine in engines:
        line(ax, aggregate, engine, "avg_lat_us_median")
    ax.set_yscale("log")
    style(ax, blocks, "Average latency per transfer (us)", "Latency vs transfer size\n" + note)
    save(fig, "latency_vs_size.png")

    # 3. Breakdown. The two engines spend their time differently: UCX moves the
    #    data inside the post call, omnikv-transfer on its engine thread after
    #    Submit() returns. The comparable number is their sum (figure 2).
    fig, axes = plt.subplots(1, 2, figsize=(14, 6))
    for ax, field, title in zip(
            axes, ("avg_post_us_median", "avg_tx_us_median"),
            ("postXferReq / Submit() call time",
             "post $\\rightarrow$ completion reported to the initiator")):
        for engine in engines:
            line(ax, aggregate, engine, field)
        ax.set_yscale("log")
        style(ax, blocks, "Time (us), log scale", title, rotate=True)
    fig.suptitle(f"Where the initiator's time goes (median of {trials} trials; the two plots sum "
                 f"to the latency above)")
    save(fig, "latency_breakdown.png")

    # 4. Per-iteration distribution from the raw samples.
    fig, axes = plt.subplots(1, 2, figsize=(14, 6), sharey=True)
    per_engine = sum(int(r["iterations"]) for r in samples if r["engine"] == engines[0])
    for ax, field, title in zip(axes, ("tx_us_p50", "tx_us_p99"),
                                ("p50 (median) of the per-iteration post-to-completion time",
                                 "p99 of the per-iteration post-to-completion time")):
        for engine in engines:
            line(ax, samples, engine, field)
        ax.set_yscale("log")
        style(ax, blocks, "us", f"{title}\n{per_engine:,} samples per engine, pooled over all "
                                 f"sizes and {trials} trials", rotate=True)
    fig.suptitle("Per-iteration latency distribution")
    save(fig, "iteration_latency_percentiles.png")

    # 5. Relative comparison, only when both engines were measured.
    if len(engines) == 2:
        lookup = {(r["engine"], int(r["block_size"])): r for r in aggregate}
        common = [b for b in blocks if all((e, b) in lookup for e in engines)]
        ratio = [float(lookup[("omnikv", b)]["bw_gbs_median"])
                 / float(lookup[("nixl", b)]["bw_gbs_median"]) for b in common]
        # Absolute latency difference per transfer; symlog keeps the +/-10 us of
        # the small sizes visible next to the milliseconds of the large ones.
        delta = [float(lookup[("omnikv", b)]["avg_lat_us_median"])
                 - float(lookup[("nixl", b)]["avg_lat_us_median"]) for b in common]
        fig, axes = plt.subplots(2, 1, figsize=(12, 9), sharex=True)
        positions = list(range(len(common)))
        above = "#2b8cbe"   # omnikv-transfer better
        below = "#bdbdbd"   # NIXL better
        for index, (ax, values, title) in enumerate(zip(
                axes, (ratio, delta),
                ("Throughput ratio: omnikv-transfer / NIXL  (>1 = omnikv-transfer is faster)",
                 "Latency per transfer: omnikv-transfer $-$ NIXL in us  (<0 = omnikv-transfer is "
                 "faster; symlog scale)"))):
            is_ratio = index == 0
            ax.bar(positions, values, color=[above if (v >= 1 if is_ratio else v <= 0) else below
                                              for v in values])
            ax.axhline(1.0 if is_ratio else 0.0, color="black", lw=1)
            ax.set_title(title)
            ax.grid(True, axis="y", alpha=0.3)
            for pos, value in zip(positions, values):
                ax.annotate(f"{value:.2f}" if is_ratio else f"{value:+,.1f}", (pos, value),
                            textcoords="offset points",
                            xytext=(0, -14 if not is_ratio and value < 0 else 3), ha="center")
        axes[1].set_yscale("symlog", linthresh=10)
        axes[1].set_xticks(positions)
        axes[1].set_xticklabels([fmt_size(b) for b in common])
        fig.suptitle("omnikv-transfer relative to NIXL (medians)\n" + note)
        save(fig, "relative_comparison.png")

    print(f"wrote plots to {plots}")


if __name__ == "__main__":
    main()
