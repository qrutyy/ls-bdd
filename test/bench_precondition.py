#!/usr/bin/env python3
"""
Speed of the preconditioning, to know what the paper experiments will take.

Every run of the paper experiments that reads begins with one sequential write of
the region (8k blocks, the offset of the measurement, run.region of the drive),
through the module, into an empty index. This does the same, once per index, for
every build, and prints the time of one preconditioning and the total of the paper run.

    sudo python3 bench_precondition.py --backing /dev/disk/by-id/nvme-... \
        --build lf=build/lsbdd-lf.ko --build bl=build/lsbdd-bl.ko

A smaller --region (0.01) is a quick trial: the time grows in proportion to the region.
The drive is overwritten.
"""

import argparse
import subprocess
import sys
import time
from pathlib import Path

from lsvtest import ctl, fio, runner

# Preconditionings of one build in the paper run, per index (see run_paper.sh):
# every point that reads, for 20 rounds. scaling 12 + ops 4 + lat 8 per index.
PER_ROUND_PER_INDEX = 24
ROUNDS = 20
PAPER_REGION = 0.1


def parse(items):
    builds = []
    for item in items:
        name, sep, path = item.partition("=")
        if not sep:
            sys.exit(f"--build is NAME=PATH, got {item!r}")
        builds.append((name, Path(path)))
    return builds


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--backing", required=True, help="the drive, or brd to try it out")
    ap.add_argument("--build", action="append", required=True, metavar="NAME=PATH")
    ap.add_argument("--ds", nargs="+", default=["ht", "sl"])
    ap.add_argument("--region", type=float, default=0.1)
    ap.add_argument("--bs", type=int, default=8192)
    ap.add_argument("--offset", default="16k")
    ap.add_argument("--rounds", type=int, default=ROUNDS)
    args = ap.parse_args()

    system = runner.System()
    total = 0.0
    with ctl.open_backing(args.backing, 4) as backing:
        dev_bytes = system.device_size(backing.path)
        size = int(dev_bytes * args.region) // runner.ALIGN * runner.ALIGN
        print(
            f"drive {backing.path}: {dev_bytes / 1e9:.0f} GB, region {args.region} = {size / 1e9:.1f} GB"
        )
        for name, ko in parse(args.build):
            for ds in args.ds:
                ctl.reload_module(ko)
                dev = ctl.Device(ctl.DeviceSpec("lsvbd1", backing.path, ds)).create()
                try:
                    cmd = fio.precondition_args(
                        str(dev.path), size, args.bs, args.offset
                    )
                    t0 = time.monotonic()
                    proc = subprocess.run(cmd, capture_output=True, text=True)
                    sec = time.monotonic() - t0
                finally:
                    dev.destroy()
                    ctl.unload_module()
                if proc.returncode:
                    print(f"{name}-{ds}: fio failed: {proc.stderr.strip()[:200]}")
                    return 1
                rate = size / sec / 1e6
                print(
                    f"{name}-{ds}: {sec:7.1f} s  {rate:8.0f} MB/s  ({size / args.bs / sec / 1e3:.0f} k writes/s)"
                )
                total += (
                    sec
                    * (PAPER_REGION / args.region)
                    * PER_ROUND_PER_INDEX
                    * args.rounds
                )
    hours = total / 3600
    print(
        f"\npreconditioning of the whole paper run ({args.rounds} rounds, region "
        f"{PAPER_REGION}, scaled from this one): about {hours:.0f} h"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
