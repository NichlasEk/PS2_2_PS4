#!/usr/bin/env python3
"""Measure a reviewed interval in a local GOW2 Linux combat test."""
import argparse
from pathlib import Path
import re

TARGETS = (30, 60)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run", type=Path, help="directory containing video.log")
    parser.add_argument("first", type=int, help="first full sample, counting from 1")
    parser.add_argument("last", type=int, nargs="?", help="last full sample, inclusive")
    parser.add_argument("--windows", action="store_true",
                        help="show sequential main-thread costs per flip in each window")
    args = parser.parse_args()
    log = (args.run / "video.log").read_text()
    windows = [
        (float(t), int(changes), int(fields))
        for t, changes, fields in re.findall(
            r"Wayland sample ([0-9.]+)s changed=(\d+).*guest_fields=(\d+)", log
        )
    ]
    last = len(windows) if args.last is None else args.last
    if not 1 <= args.first <= last <= len(windows):
        parser.error(f"select a complete interval within 1..{len(windows)}")
    selected = windows[args.first - 1:last]
    seconds, frames, fields = map(sum, zip(*selected))
    rates = [n / t for t, n, _ in selected]
    # Match the Linux scheduler's 16667 us VBlank period. Unchanged images
    # still advance the guest, so use fields for the timing comparison.
    field_rate = fields / seconds
    realtime = field_rate * 16667 / 1_000_000
    print(f"{args.run.name} windows {args.first}-{last}  "
          f"{frames} changes in {seconds:.3f}s  {frames/seconds:.2f} fps  "
          f"window range {min(rates):.2f}-{max(rates):.2f}  "
          f"{field_rate:.2f} guest fields/s  {realtime:.1%} of target field rate")
    intervals = re.findall(r"^Present intervals_us((?: [0-9]+)*)$", log, re.M)
    if intervals:
        if len(intervals) != len(windows):
            parser.error("incomplete presentation interval data")
        gaps = sorted(int(us) for line in intervals[args.first - 1:last] for us in line.split())
        if gaps:
            # Nearest rank over individual SDL presents, not window averages.
            def percentile(p):
                return gaps[(p * len(gaps) - 1) // 100] / 1000

            print(f"Changed SDL presents  {len(gaps)} intervals  "
                  f"p50 {percentile(50):.2f} ms  p95 {percentile(95):.2f} ms  "
                  f"p99 {percentile(99):.2f} ms  max {gaps[-1]/1000:.2f} ms  "
                  f"over 50 ms {sum(g > 50000 for g in gaps)}  "
                  f"over 100 ms {sum(g > 100000 for g in gaps)}")
    # The game samples its own delta once per simulation update. An EE
    # field can be repeated or used for loading without a completed flip.
    gameplay = re.findall(
        r"Game timing updates=(\d+) flips=(\d+) seconds=([0-9.]+)", log
    )
    if args.windows and not gameplay:
        parser.error("--windows requires game timing data")
    if gameplay:
        if len(gameplay) != len(windows):
            parser.error("incomplete game timing data")
        rows = gameplay[args.first - 1:last]
        sim = [float(row[2]) for row in rows]
        speed = [dt / w[0] for dt, w in zip(sim, selected)]
        print(f"Game time {sum(sim):.3f}s  {sum(sim)/seconds:.1%} of wall time  "
              f"window range {min(speed):.1%}-{max(speed):.1%}  "
              f"{sum(int(row[0]) for row in rows)} updates  "
              f"{sum(int(row[1]) for row in rows)} completed flips")
        for target in TARGETS:
            passed = sum(f >= target and .95 <= v <= 1.05 for f, v in zip(rates, speed))
            print(f"Windows with >={target} changes/s and 95–105% game speed  "
                  f"{passed}/{len(rows)}")
        dark = re.findall(r"Game timing .* dark_fields=(\d+)", log)
        if len(dark) == len(windows):
            count = sum(map(int, dark[args.first - 1:last]))
            print(f"Near-black center on {count} fields (includes fades)")
        scanout = re.findall(
            r"Scanout ms drain=([0-9.]+) latch=([0-9.]+) display=([0-9.]+)", log
        )
        if args.windows and not scanout:
            parser.error("--windows requires scanout timing data")
        if scanout:
            if len(scanout) != len(windows):
                parser.error("incomplete scanout timing data")
            if args.windows:
                clocks = {}
                clock_log = args.run / "gpu-mhz.log"
                if clock_log.exists():
                    for index, mhz in re.findall(r"^(\d+) (\d+)$", clock_log.read_text(), re.M):
                        clocks.setdefault(int(index), []).append(int(mhz))
                print("Window    fps    speed    flips   wall_ms   drain_ms   latch_ms   display_ms   other_ms"
                      + ("   GPU_MHz(min-max)" if clocks else ""))
                for i, (window, rate, ratio, row) in enumerate(
                        zip(selected, rates, speed, rows), args.first):
                    count = int(row[1])
                    prefix = f"{i:6} {rate:6.2f} {ratio:8.1%} {count:8}"
                    if not count:
                        print(prefix, " no completed flips")
                        continue
                    wall = window[0] * 1000 / count
                    drain, latch, display = (float(v) / count for v in scanout[i - 1])
                    other = wall - drain - latch - display
                    readings = clocks.get(i, [])
                    gpu = f"   {min(readings)}-{max(readings)}" if readings else ""
                    print(f"{prefix} {wall:9.2f} {drain:10.2f} {latch:10.2f} "
                          f"{display:12.2f} {other:10.2f}{gpu}")
            completed = sum(int(row[1]) for row in rows)
            if completed:
                # All three intervals run sequentially on the main thread.
                # Include repeated fields in the cost of a completed flip.
                drain, latch, display = (sum(map(float, c)) / completed
                                         for c in zip(*scanout[args.first - 1:last]))
                rest = seconds * 1000 / completed - drain - latch - display
                print(f"Main thread per flip  VBlank wait {drain:.2f} ms  "
                      f"latch {latch:.2f} ms  display {display:.2f} ms  "
                      f"outside scanout {rest:.2f} ms")
    # These intervals overlap. EE wait is time draining the worker queues,
    # including work that may be running on either of the other threads.
    timings = re.findall(
        r"Worker timing vif=([0-9.]+)ms gs=([0-9.]+)ms ee_wait=([0-9.]+)ms", log
    )
    if len(timings) == len(windows):
        samples = [tuple(map(float, row)) for row in timings[args.first - 1:last]]
        vif, gs, wait = (sum(column) / (1000 * seconds) for column in zip(*samples))
        print(f"Overlapping wall times  VIF {vif:.1%}  GS {gs:.1%}  EE wait {wait:.1%}")
        if gameplay:
            flips = sum(int(row[1]) for row in rows)
            if flips:
                # Normalize service time by completed flips, even when two
                # consecutive flips produced the same image. Never add the
                # overlapping worker times to estimate total frame time.
                ms = seconds * 1000 / flips
                active = sum(int(row[1]) > 0 for row in rows)
                print(f"Per completed flip  wall {ms:.2f} ms  VIF {vif*ms:.2f} ms  "
                      f"GS {gs*ms:.2f} ms  EE wait {wait*ms:.2f} ms")
                for target in TARGETS:
                    budget = 1000 / target
                    over = sum(sample[0] > int(row[1]) * budget
                               for sample, row in zip(samples, rows) if int(row[1]))
                    print(f"{target} fps  budget {budget:.2f} ms  "
                          f"mean excess per flip {max(0, ms-budget):.2f} ms  "
                          f"VIF alone over budget in {over}/{active} active windows")


if __name__ == "__main__":
    main()
