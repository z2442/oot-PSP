#!/usr/bin/env python3
"""Read display counters from a matching PSPLINK --fps-bench launch."""

import argparse
import re
import subprocess
import time

SCENES = ("Kakariko Village", "Gerudo Fortress", "Castle Town Market (child)", "Hyrule Field")
REFRESH = 59.94


def shell(command):
    return subprocess.check_output(["pspsh", "-e", command], timeout=6, text=True)


def counter_address(elf):
    symbols = subprocess.check_output(["psp-nm", elf], text=True)
    symbol = re.search(r"^([0-9a-f]+) b sFrameStats$", symbols, re.MULTILINE)
    module = re.search(r"UID: (0x\w+).*Name: OOT PSP Benchmark", shell("modlist"))
    if not symbol or not module:
        raise SystemExit("Launch the matching PSP benchmark PRX with --fps-bench first")
    base = re.search(r"TextAddr: (0x\w+)", shell("mi " + module[1]))
    return int(base[1], 16) + int(symbol[1], 16)


def sample(address):
    for _ in range(5):
        lines = shell(f"dm {address:#x} w").splitlines()[2:6]
        words = [int(x, 16) for line in lines for x in line.split()[2:6]]
        if len(words) == 16:
            return words
        time.sleep(0.2)
    raise SystemExit("Could not read display counters from PSPLINK")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", default="build/psp-bench/ntsc-1.0/oot-psp-bench.prx.elf")
    parser.add_argument("--seconds", type=int, default=65)
    args = parser.parse_args()
    address = counter_address(args.elf)
    previous = sample(address)
    totals = [[0] * 7 for _ in SCENES]
    end = time.monotonic() + args.seconds
    while time.monotonic() < end:
        time.sleep(1)
        current = sample(address)
        scene, tick = current[8:10]
        if 1 <= scene <= len(SCENES) and scene == previous[8] and 35 <= previous[9] < tick <= 235:
            delta = [(x - y) & 0xFFFFFFFF for x, y in zip(current, previous)]
            refreshes, frames, same, single = delta[:4]
            if sum(delta[2:8]) == frames and refreshes:
                counts = totals[scene - 1]
                for i, value in enumerate((refreshes, frames, same, single, delta[9], delta[10], delta[12])):
                    counts[i] += value
        previous = current

    passed = True
    for name, (refreshes, frames, same, single, ticks, errors, unconfirmed) in zip(SCENES, totals):
        if not refreshes:
            print(f"{name}: missing sample")
            passed = False
            continue
        unique = frames - same
        logic = REFRESH * ticks / refreshes
        print(f"{name}: {REFRESH * unique / refreshes:.2f} fps, "
              f"{refreshes - unique}/{refreshes} missed refreshes, "
              f"{same} extra submissions, {errors} buffer errors, "
              f"{unconfirmed} unconfirmed image changes, {logic:.2f} logic Hz")
        # Allow two ticks of uncertainty at each scene's sampling boundaries.
        passed &= single == frames == refreshes and errors == 0 and unconfirmed == 0
        passed &= refreshes >= 360 and abs(ticks - refreshes / 3) <= 2
    return 0 if passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
