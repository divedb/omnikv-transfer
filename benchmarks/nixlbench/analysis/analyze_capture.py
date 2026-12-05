#!/usr/bin/env python3
"""Summarize a loopback capture made by battery.sh's tcpdump phase.

Reads <run>/packets.txt, the text form of <run>/lo.pcap (`tcpdump -r -tt -n -S`,
absolute sequence numbers),
and prints, for the bulk flow of the capture (the direction with the data):

  - packets and bytes per direction: data packets, pure ACKs, hand-shake
  - how much data a packet carries: mean and the most common lengths (GSO on
    loopback hands tcpdump super-frames, so this is the skb size, not the MSS)
  - the ACK ratio: pure ACKs per data packet
  - how evenly the data flows: gaps between consecutive data packets (median,
    p99, max, and the share of the capture's span spent in gaps over 100 us)
  - how long an ACK takes to cover a data packet: median and p99
  - for small transfers (4 KiB): the packet sequence of the first transfers

Writes <run>/capture.json with the same numbers.

Caveats: tcpdump sees a GSO super-frame as one packet; the timestamps are
taken when the frame is tapped on transmit and again on receive (loopback),
so a "gap" on the receive side includes the receiver's processing.
"""

import json
import os
import re
import sys

import numpy as np

LINE = re.compile(r"^(\d+\.\d+) IP (\d+\.\d+\.\d+\.\d+)\.(\d+) > (\d+\.\d+\.\d+\.\d+)\.(\d+): "
                  r"Flags \[(\S*)\],? (.*)$")


def parse(path):
    """[{ts, src, dst, flags, seq0, seq1, ack, win, length}] in capture order."""
    packets = []
    with open(path) as f:
        for line in f:
            m = LINE.match(line)
            if not m:
                continue
            rest = m.group(7)
            length = re.search(r"length (\d+)", rest)
            seq = re.search(r"seq (\d+)(?::(\d+))?", rest)
            ack = re.search(r"ack (\d+)", rest)
            win = re.search(r"win (\d+)", rest)
            src, dst = f"{m.group(2)}:{m.group(3)}", f"{m.group(4)}:{m.group(5)}"
            key = (src, dst)
            packet = {"ts": float(m.group(1)), "src": src, "dst": dst, "flags": m.group(6),
                      "ack": int(ack.group(1)) if ack else None,
                      "win": int(win.group(1)) if win else None,
                      "length": int(length.group(1)) if length else 0}
            if seq:
                # "seq a" for a bare ACK or SYN, "seq a:b" for a data packet.
                first = int(seq.group(1))
                packet["seq0"] = first
                packet["seq1"] = int(seq.group(2)) if seq.group(2) else first
            packets.append(packet)
    return packets


def pct(values, q):
    return float(np.percentile(values, q)) if len(values) else float("nan")


def main():
    run = sys.argv[1]
    packets = parse(os.path.join(run, "packets.txt"))
    if not packets:
        sys.exit(f"{run}: no packets parsed from packets.txt")
    lines, out = [], {}
    w = lines.append

    # The bulk flow: the direction that carried the most bytes.
    bytes_by_dir = {}
    for p in packets:
        bytes_by_dir[(p["src"], p["dst"])] = bytes_by_dir.get((p["src"], p["dst"]), 0) + p["length"]
    (sender, receiver), total = max(bytes_by_dir.items(), key=lambda kv: kv[1])
    data = [p for p in packets if (p["src"], p["dst"]) == (sender, receiver) and p["length"] > 0]
    # tcpdump prints a pure ACK as "Flags [.]" (PSH+ACK as "P.").
    acks = [p for p in packets if (p["src"], p["dst"]) == (receiver, sender)
            and p["length"] == 0 and "." in p["flags"] and "S" not in p["flags"] and "F" not in p["flags"]
            and p.get("ack") is not None]
    back = [p for p in packets if (p["src"], p["dst"]) == (receiver, sender) and p["length"] > 0]
    other = len(packets) - len(data) - len(acks) - len(back)
    span = data[-1]["ts"] - data[0]["ts"] if len(data) > 1 else 0.0
    lengths = np.array([p["length"] for p in data])
    common = {}
    for value in lengths:
        common[int(value)] = common.get(int(value), 0) + 1
    top = sorted(common.items(), key=lambda kv: -kv[1])[:6]

    w(f"capture: {len(packets)} TCP packets on lo, {total / (1 << 20):.1f} MiB of data "
      f"from {sender} to {receiver}")
    w(f"data packets {len(data)}, mean {lengths.mean():.0f} B, min {lengths.min()}, max {lengths.max()} B; "
      f"most common lengths: " + ", ".join(f"{k} B x{v}" for k, v in top))
    w(f"reverse direction: {len(acks)} pure ACKs ({len(acks) / max(len(data), 1):.3f} per data packet), "
      f"{len(back)} data packets; {other} other packets (SYN, FIN, RST, other connections)")
    if span > 0:
        w(f"span of the data packets {span:.3f} s -> {total / span / 1e9:.3f} GB/s over the span "
          f"({len(data) / span:.0f} data packets per second)")
    out.update({"packets": len(packets), "data_packets": len(data), "bytes": int(total),
                "mean_data_packet_bytes": float(lengths.mean()), "max_data_packet_bytes": int(lengths.max()),
                "min_data_packet_bytes": int(lengths.min()), "pure_acks": len(acks),
                "reverse_data_packets": len(back), "span_s": span, "gbs_over_span": total / span / 1e9 if span else 0,
                "common_lengths": top})

    if len(data) > 2:
        gaps = np.diff([p["ts"] for p in data]) * 1e6
        # Receive-side view of the same packets, if both taps were captured.
        long = gaps[gaps > 100]
        w(f"gaps between consecutive data packets (us): median {np.median(gaps):.1f}, p90 {pct(gaps, 90):.1f}, "
          f"p99 {pct(gaps, 99):.1f}, max {gaps.max():.0f}")
        w(f"gaps over 100 us: {len(long)} ({len(long) / len(gaps) * 100:.2f}% of gaps), "
          f"{long.sum() / 1e3:.1f} ms in total = {long.sum() / 1e6 / span * 100 if span else 0:.1f}% of the span; "
          f"largest 8 (ms): " + " ".join(f"{g / 1e3:.2f}" for g in sorted(long)[-8:][::-1]))
        out.update({"gap_us_median": float(np.median(gaps)), "gap_us_p99": pct(gaps, 99),
                    "gap_us_max": float(gaps.max()), "gaps_over_100us": int(len(long)),
                    "gap_share_pct": float(long.sum() / 1e6 / span * 100) if span else 0.0})

    if acks and data:
        # Delay of the first pure ACK that covers each data packet's end.
        delays, windows = [], []
        cursor = 0
        for p in data:
            while cursor < len(acks) and (acks[cursor]["ack"] < p.get("seq1", 0) or acks[cursor]["ts"] < p["ts"]):
                cursor += 1
            if cursor < len(acks):
                delays.append((acks[cursor]["ts"] - p["ts"]) * 1e6)
        for a in acks:
            if a["win"] is not None:
                windows.append(a["win"])
        delays = np.array(delays)
        w(f"ACK covering a data packet (us): median {np.median(delays):.1f}, p90 {pct(delays, 90):.1f}, "
          f"p99 {pct(delays, 99):.1f}, max {delays.max():.0f}")
        out.update({"ack_delay_us_median": float(np.median(delays)), "ack_delay_us_p99": pct(delays, 99),
                    "ack_delay_us_max": float(delays.max())})
        if windows:
            # tcpdump prints the raw 16-bit field; both ends agreed on wscale 7.
            w(f"receive window advertised by the receiver (16-bit field, x128 with wscale 7): "
              f"min {min(windows)} x{min(windows) * 128 // 1024} KiB, max {max(windows)} "
              f"x{max(windows) * 128 // 1024} KiB; {sum(1 for x in windows if x == 0)} zero-window ACKs")
            out.update({"rcv_win_min": min(windows), "rcv_win_max": max(windows)})

    # Small transfers: show the packet sequence of the first few, split at the
    # start of each transfer (a data packet that follows an ACK-covered one).
    if np.median(lengths) < 16384:
        sequence = [p for p in packets if {p["src"], p["dst"]} == {sender, receiver}]
        w("first packets of the bulk flow (us since capture start, direction, length or ACK):")
        start = sequence[0]["ts"]
        for p in sequence[:40]:
            kind = f"data {p['length']} B seq {p.get('seq0')}:{p.get('seq1')}" if p["length"] else \
                   (f"ACK {p['ack']}" if p.get("ack") is not None else p["flags"])
            w(f"  {(p['ts'] - start) * 1e6:9.1f}  {'>' if p['src'] == sender else '<'} {p['flags']:<3} {kind}")
        # The header/payload pair: gap between the first and second data packet of a transfer.
        small = [p for p in data if p["length"] <= 32]
        pair_gaps = []
        for p in small:
            following = next((q for q in data if q["ts"] >= p["ts"] and q is not p), None)
            if following is not None:
                pair_gaps.append((following["ts"] - p["ts"]) * 1e6)
        if pair_gaps:
            w(f"transfers start with a {int(np.median([p['length'] for p in small]))} B packet "
              f"({len(small)} of them); gap to the payload packet that follows (us): median "
              f"{np.median(pair_gaps):.1f}, p90 {pct(pair_gaps, 90):.1f}, max {max(pair_gaps):.0f}")
            out.update({"small_header_bytes": int(np.median([p["length"] for p in small])),
                        "header_to_payload_gap_us_median": float(np.median(pair_gaps))})

    text = "\n".join(lines) + "\n"
    with open(os.path.join(run, "capture.json"), "w") as f:
        json.dump(out, f, indent=1)
    print(text, end="")


if __name__ == "__main__":
    main()
