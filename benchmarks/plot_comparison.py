#!/usr/bin/env python3
"""Plots the p2p bandwidth comparison (omnikv-transfer vs NIXL) with matplotlib.

Reads the per-impl summary CSVs written by p2p_pair.py and renders:
  * bandwidth vs block size (initiator-side completion, nixlbench-style)
  * bandwidth vs block size (round-trip confirmed arrival)
  * latency vs block size

Also prints a text table to stdout.
"""

import argparse
import csv
import os

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402


LABELS = {
    "omnikv": "omnikv-transfer (ASIO TCP)",
    "nixl": "NIXL (UCX/TCP)",
}


def load_summary(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f))


def fmt_size(n):
    n = int(n)
    for unit, factor in (("B", 1), ("KiB", 1024), ("MiB", 1024**2), ("GiB", 1024**3)):
        if n < factor * 1024 or unit == "GiB":
            return f"{n / factor:g} {unit}"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--results", default="results")
    parser.add_argument("--impls", nargs="+", default=["omnikv", "nixl"])
    args = parser.parse_args()

    series = {}
    for impl in args.impls:
        path = os.path.join(args.results, f"p2p_{impl}_summary.csv")
        if os.path.exists(path):
            series[impl] = load_summary(path)
        else:
            print(f"warning: missing {path}")

    if not series:
        raise SystemExit("no summary CSVs found")

    colors = {"omnikv": "tab:blue", "nixl": "tab:orange"}
    marker = {"omnikv": "o", "nixl": "s"}

    def value(impl, row, field):
        try:
            return float(row[field])
        except (KeyError, ValueError, TypeError):
            return None

    fig, axes = plt.subplots(1, 2, figsize=(12, 4.5))

    for field, title in (("send_gbps_median", "Initiator-side completion (nixlbench-style)"),
                         ("round_gbps_median", "Round-trip confirmed arrival")):
        for impl, rows in series.items():
            xs = [int(r["size_bytes"]) for r in rows]
            ys = [value(impl, r, field) for r in rows]
            pts = [(x, y) for x, y in zip(xs, ys) if y]
            if not pts:
                continue
            axes[0 if field.startswith("send") else 1].plot(
                [p[0] for p in pts], [p[1] for p in pts],
                marker=marker.get(impl, "x"), color=colors.get(impl, "tab:green"),
                label=LABELS.get(impl, impl))

    for ax, title in zip(axes, ("Initiator-side completion (nixlbench-style)",
                                "Round-trip confirmed arrival")):
        ax.set_xscale("log", base=2)
        ax.set_yscale("log", base=10)
        ax.set_xlabel("Block size (bytes)")
        ax.set_ylabel("Bandwidth (GB/s)")
        ax.set_title(title)
        ax.grid(True, which="both", alpha=0.3)
        ax.legend()
        ax.set_xticks([s for s in (8 * 1024, 64 * 1024, 512 * 1024, 4 * 1024**2,
                                   32 * 1024**2, 128 * 1024**2)
                       if any(int(r["size_bytes"]) == s for rows in series.values()
                              for r in rows)])
        ax.set_xticklabels([fmt_size(s) for s in ax.get_xticks()])

    fig.suptitle("omnikv-transfer vs NIXL: CPU-to-CPU TCP, p2p WRITE bandwidth")
    fig.tight_layout()
    out_png = os.path.join(args.results, "p2p_bandwidth_comparison.png")
    fig.savefig(out_png, dpi=150)
    print(f"wrote {out_png}")

    # Latency figure.
    fig, ax = plt.subplots(figsize=(7, 4.5))
    for impl, rows in series.items():
        pts = [(int(r["size_bytes"]), value(impl, r, "send_ms_median")) for r in rows]
        pts = [(x, y) for x, y in pts if y]
        if pts:
            ax.plot([p[0] for p in pts], [p[1] for p in pts], marker=marker.get(impl, "x"),
                    color=colors.get(impl, "tab:green"), label=LABELS.get(impl, impl))
    ax.set_xscale("log", base=2)
    ax.set_yscale("log", base=10)
    ax.set_xlabel("Block size (bytes)")
    ax.set_ylabel("Median transfer time (ms)")
    ax.set_title("Initiator-side transfer latency")
    ax.grid(True, which="both", alpha=0.3)
    ax.legend()
    fig.tight_layout()
    out_png = os.path.join(args.results, "p2p_latency_comparison.png")
    fig.savefig(out_png, dpi=150)
    print(f"wrote {out_png}")

    print("\nsize        | impl    | send GB/s | round GB/s | send ms")
    print("------------+---------+-----------+------------+---------")
    for size in sorted({int(r["size_bytes"]) for rows in series.values() for r in rows}):
        for impl, rows in series.items():
            row = next((r for r in rows if int(r["size_bytes"]) == size), None)
            if row:
                print(f"{fmt_size(size):>11} | {impl:>7} | {row['send_gbps_median']:>9} | "
                      f"{row['round_gbps_median']:>10} | {row['send_ms_median']:>7}")


if __name__ == "__main__":
    main()
