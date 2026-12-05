#!/usr/bin/env python3
"""Collects system metrics for reproducible benchmark records.

Captures hardware, kernel, network, and software versions into a single
JSON file alongside the benchmark data. No credentials or environment
secrets are recorded (only explicitly allow-listed, non-secret variables).
"""

import argparse
import datetime
import json
import platform
import shutil
import subprocess
import sys


def run(cmd):
    try:
        out = subprocess.run(cmd, shell=True, capture_output=True, text=True, timeout=30)
        return out.stdout.strip() if out.returncode == 0 else ""
    except Exception:
        return ""


def collect():
    metrics = {
        "timestamp_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "hostname": platform.node(),
        "platform": platform.platform(),
        "kernel": run("uname -r"),
        "cpu": {
            "model": run("grep -m1 'model name' /proc/cpuinfo | cut -d: -f2 | sed 's/^ //'"),
            "count": run("nproc"),
            "lscpu": run("lscpu"),
        },
        "memory": {
            "total": run("grep MemTotal /proc/meminfo"),
            "available": run("grep MemAvailable /proc/meminfo"),
        },
        "python": sys.version,
        "loopback": run("ip -brief addr show lo"),
        "tcp_congestion": run("sysctl -n net.ipv4.tcp_congestion_control"),
        "mtu_lo": run("ip link show lo | grep -o mtu\\ [0-9]*"),
    }

    for module in ("numpy", "matplotlib"):
        try:
            metrics[module] = __import__(module).__version__
        except ImportError:
            metrics[module] = None

    for name, cmd in (("nixl_git", "git -C /home/gc/nixl rev-parse HEAD"),
                      ("nixl_describe", "git -C /home/gc/nixl describe --tags --always"),
                      ("ucx_version", "ucx_info -v 2>/dev/null | head -2"),
                      ("libfabric_version", "fi_version 2>/dev/null")):
        out = run(cmd)
        if out:
            metrics[name] = out

    # Non-secret environment settings that affect transfer behavior.
    for var in ("UCX_TLS", "FI_PROVIDER", "UCX_NET_PREFER"):
        value = __import__("os").environ.get(var)
        if value:
            metrics.setdefault("env", {})[var] = value

    return metrics


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out")
    args = parser.parse_args()
    with open(args.out, "w") as f:
        json.dump(collect(), f, indent=2)
    print(f"wrote {args.out}")


if __name__ == "__main__":
    main()
