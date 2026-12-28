#!/usr/bin/env python3
"""Check packaged PSP binaries after building psp-port and psp-port-bench."""

from pathlib import Path
import struct
import subprocess
import sys


def check_prx(path, benchmark):
    image = path.read_bytes()
    symbols = subprocess.check_output(["psp-nm", str(path) + ".elf"], text=True)
    names = {line.split()[-1] for line in symbols.splitlines() if line.strip()}
    for name in ("gOotPspBenchmark", "gOotPspBenchScene", "gOotPspBenchTicks", "sFrameStats"):
        assert (name in names) == benchmark, (path, name)
    assert (b"--fps-bench\0" in image) == benchmark, path
    assert (b"OOT PSP Benchmark\0" in image) == benchmark, path
    return image


def check_game(directory):
    game = check_prx(directory / "oot-psp-port.prx", False)
    package = (directory / "EBOOT.PBP").read_bytes()
    assert package[:4] == b"\0PBP"
    start, end = struct.unpack_from("<II", package, 32)
    assert package[start:end] == game, directory


if __name__ == "__main__":
    for directory in sys.argv[1:] or ["build/psp-port/ntsc-1.0"]:
        check_game(Path(directory))
    bench = Path("build/psp-bench/ntsc-1.0")
    check_prx(bench / "oot-psp-bench.prx", True)
    assert not (bench / "EBOOT.PBP").exists()
    print("PSP benchmark isolation passed")
