#!/usr/bin/env python3
"""Collect NIXLBench results produced by run_sweep.sh into CSVs and a table.

For every finished trial, reads <results>/trialNN/<engine>/initiator.log (the
NIXLBench stats table the initiator prints) and samples.csv (the per-iteration
samples dumped by the patched printStats()). Writes into <results>:

  summary.csv          one row per trial / engine / block size, NIXLBench columns
  aggregate.csv        one row per engine / block size, spread over trials
  samples_summary.csv  one row per engine / block size, per-iteration samples
                       pooled over all trials
  summary.md           aggregate.csv as a Markdown table

Units are NIXLBench's: GB/s means 10^9 bytes/s, times are microseconds.
"""

import argparse
import csv
import json
import os
import re
import sys

import numpy as np

ROW = re.compile(
    r"^\s*(\d+)\s+(\d+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+"
    r"([\d.]+)\s+([\d.]+)\s+([\d.]+)\s*$")
ROW_COLUMNS = ["block_size", "batch_size", "bw_gbs", "avg_lat_us", "avg_prep_us", "p99_prep_us",
               "avg_post_us", "p99_post_us", "avg_tx_us", "p99_tx_us"]
LARGE_BLOCK_SIZE = 1 << 20  # nixlbench: above this, iterations are divided by large_blk_iter_ftr


def parse_initiator_log(path):
    """Return ({block_size: row dict}, config dict) from one initiator log."""
    config, rows = {}, {}
    with open(path, errors="replace") as f:
        for line in f:
            m = re.match(r"^[A-Za-z][A-Za-z /-]*\(--([a-z_]+)=[^)]*\)\s*:\s*(\S+)\s*$", line)
            if m:
                config[m.group(1)] = m.group(2)
                continue
            m = ROW.match(line)
            if m:
                row = dict(zip(ROW_COLUMNS, m.groups()))
                rows[int(row["block_size"])] = row
    return rows, config


def iterations_for(block_size, config):
    num_iter = int(config["num_iter"])
    ftr = int(config.get("large_blk_iter_ftr", 1))
    return num_iter // ftr if block_size > LARGE_BLOCK_SIZE else num_iter


def load_samples(path):
    """{(block_size, metric): [values]} for one trial's samples.csv."""
    out = {}
    if not os.path.exists(path):
        return out
    with open(path, newline="") as f:
        for rec in csv.reader(f):
            if not rec or rec[0].startswith("#"):
                continue
            key = (int(rec[0]), rec[2])
            out.setdefault(key, []).append(float(rec[4]))
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("results", help="directory written by run_sweep.sh")
    args = parser.parse_args()
    results = args.results

    with open(os.path.join(results, "sweep_config.txt")) as f:
        sweep = dict(line.rstrip("\n").split("=", 1) for line in f if "=" in line)

    summary, samples, trial_dirs = [], {}, []
    for name in sorted(os.listdir(results)):
        if not re.match(r"^trial\d+$", name):
            continue
        trial = name
        for engine in sorted(os.listdir(os.path.join(results, name))):
            directory = os.path.join(results, name, engine)
            if not os.path.exists(os.path.join(directory, "ok")):
                print(f"skip unfinished {directory}", file=sys.stderr)
                continue
            rows, config = parse_initiator_log(os.path.join(directory, "initiator.log"))
            if not rows:
                sys.exit(f"no NIXLBench rows in {directory}/initiator.log")
            for block_size, row in sorted(rows.items()):
                summary.append({
                    "engine": engine, "trial": trial, **row,
                    "iterations": iterations_for(block_size, config),
                    "num_iter_config": config["num_iter"],
                    "warmup_iter_config": config["warmup_iter"],
                    "consistency_check": sweep.get("CHECK_CONSISTENCY", "0"),
                })
            for key, values in load_samples(os.path.join(directory, "samples.csv")).items():
                samples.setdefault((engine,) + key, []).append(np.array(values))
        if os.path.isdir(os.path.join(results, name)):
            trial_dirs.append(name)

    if not summary:
        sys.exit("no finished trials found")

    summary_path = os.path.join(results, "summary.csv")
    fields = ["engine", "trial", "block_size", "batch_size", "iterations", "bw_gbs", "avg_lat_us",
              "avg_prep_us", "p99_prep_us", "avg_post_us", "p99_post_us", "avg_tx_us", "p99_tx_us",
              "num_iter_config", "warmup_iter_config", "consistency_check"]
    with open(summary_path, "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=fields, extrasaction="ignore")
        writer.writeheader()
        for row in summary:
            writer.writerow(row)

    # Median over trials is the headline number; min/max show the spread.
    engines = sorted({r["engine"] for r in summary})
    blocks = sorted({int(r["block_size"]) for r in summary})
    aggregate = []
    for block_size in blocks:
        for engine in engines:
            rows = [r for r in summary
                    if r["engine"] == engine and int(r["block_size"]) == block_size]
            if not rows:
                continue
            def spread(column):
                values = np.array([float(r[column]) for r in rows])
                return {"median": float(np.median(values)), "min": float(values.min()),
                        "max": float(values.max())}
            record = {"engine": engine, "block_size": block_size,
                      "batch_size": rows[0]["batch_size"], "trials": len(rows),
                      "iterations": rows[0]["iterations"]}
            for column in ("bw_gbs", "avg_lat_us", "avg_post_us", "p99_post_us", "avg_tx_us",
                           "p99_tx_us", "avg_prep_us"):
                record.update({f"{column}_{k}": round(v, 4) for k, v in spread(column).items()})
            aggregate.append(record)

    aggregate_fields = ["engine", "block_size", "batch_size", "trials", "iterations"] + [
        f"{column}_{stat}" for column in ("bw_gbs", "avg_lat_us", "avg_post_us", "p99_post_us",
                                          "avg_tx_us", "p99_tx_us", "avg_prep_us")
        for stat in ("median", "min", "max")]
    with open(os.path.join(results, "aggregate.csv"), "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=aggregate_fields)
        writer.writeheader()
        writer.writerows(aggregate)

    # Per-iteration view from the raw samples: transfer_duration is one value per
    # iteration (post -> completion), total_duration one per timed loop.
    sample_rows = []
    for block_size in blocks:
        for engine in engines:
            tx = [a for (e, b, metric), chunks in samples.items() if e == engine and b == block_size
                  and metric == "transfer_duration" for a in chunks]
            post = [a for (e, b, metric), chunks in samples.items() if e == engine and b == block_size
                    and metric == "post_duration" for a in chunks]
            total = [a for (e, b, metric), chunks in samples.items() if e == engine and b == block_size
                     and metric == "total_duration" for a in chunks]
            if not tx:
                continue
            tx_all = np.concatenate(tx)
            post_all = np.concatenate(post) if post else np.array([])
            # loop time per iteration, per trial, then the median over trials
            loops = [float(t[0]) / len(x) for t, x in zip(total, tx) if len(t) == 1]
            sample_rows.append({
                "engine": engine, "block_size": block_size, "iterations": int(tx_all.size),
                "tx_us_mean": round(float(tx_all.mean()), 3),
                "tx_us_p50": round(float(np.percentile(tx_all, 50)), 3),
                "tx_us_p90": round(float(np.percentile(tx_all, 90)), 3),
                "tx_us_p99": round(float(np.percentile(tx_all, 99)), 3),
                "tx_us_min": round(float(tx_all.min()), 3),
                "tx_us_max": round(float(tx_all.max()), 3),
                "post_us_mean": round(float(post_all.mean()), 3) if post_all.size else "",
                "loop_us_per_iter": round(float(np.median(loops)), 3) if loops else "",
            })
    # Without samples.csv (stock nixlbench, or NIXLBENCH_RAW_SAMPLES unset) the
    # per-iteration view is simply empty.
    if not sample_rows:
        print("warning: no samples.csv found, samples_summary.csv is empty", file=sys.stderr)
    sample_fields = list(sample_rows[0]) if sample_rows else [
        "engine", "block_size", "iterations", "tx_us_mean", "tx_us_p50", "tx_us_p90", "tx_us_p99",
        "tx_us_min", "tx_us_max", "post_us_mean", "loop_us_per_iter"]
    with open(os.path.join(results, "samples_summary.csv"), "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=sample_fields)
        writer.writeheader()
        writer.writerows(sample_rows)

    with open(os.path.join(results, "collected.json"), "w") as f:
        json.dump({"trials": trial_dirs, "engines": engines, "rows": len(summary)}, f, indent=2)

    # Markdown table: the two engines side by side per block size.
    label = {"nixl": "NIXL (UCX/TCP)", "omnikv": "omnikv-transfer (TCP)"}
    by = {(r["engine"], r["block_size"]): r for r in aggregate}
    with open(os.path.join(results, "summary.md"), "w") as f:
        f.write(f"Median of {aggregate[0]['trials']} trials; GB/s = 10^9 B/s.\n\n")
        header = ["Block size"]
        for engine in engines:
            header += [f"{label.get(engine, engine)} GB/s", "lat. us"]
        f.write("| " + " | ".join(header) + " |\n")
        f.write("|" + "---|" * len(header) + "\n")
        for block_size in blocks:
            cells = [f"{block_size >> 10} KiB" if block_size >= 1024 else str(block_size)]
            for engine in engines:
                record = by.get((engine, block_size))
                cells += [f"{record['bw_gbs_median']:.3f}", f"{record['avg_lat_us_median']:.1f}"] \
                    if record else ["", ""]
            f.write("| " + " | ".join(cells) + " |\n")

    print(f"wrote summary.csv ({len(summary)} rows), aggregate.csv ({len(aggregate)} rows), "
          f"samples_summary.csv ({len(sample_rows)} rows), summary.md in {results}")


if __name__ == "__main__":
    main()
