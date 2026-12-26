"""Check NDK-vectorized loops against scalar builds, Python and optionally Unicorn."""
import argparse
import json
import random
import struct
import subprocess
import tempfile
from pathlib import Path

BUILD = Path(__file__).resolve().parents[1] / "build"
RUNNER = BUILD / "ob-func.exe"
NEON, SCALAR = BUILD / "libneon.so", BUILD / "libscalar.so"
DATA, SEED = 0x20000, 30502


def run(lib, name, path, args, *options, rc=0):
    cmd = [RUNNER, lib, "--symbol", name, "--data", path, "--vectors", *options, *map(hex, args)]
    proc = subprocess.run(cmd, capture_output=True, timeout=8)
    if proc.returncode != rc:
        raise AssertionError((cmd, proc.returncode, proc.stderr[:200]))
    return json.loads(proc.stdout)


def arrays(rng):
    edges = [0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 23, 24, 25, 31, 32, 33, 127, 257]
    for width, name in [(4, "offset32"), (1, "adjust8")]:
        for n in edges + [rng.randrange(512) for _ in range(12)]:
            head, tail = rng.randbytes(width), rng.randbytes(9)
            payload = rng.randbytes(n * width)
            args = [DATA + width, n, rng.getrandbits(8 * width)]
            if width == 4:
                output = b"".join(struct.pack("<I", (x + args[2]) & 0xffffffff)
                                  for x, in struct.iter_unpack("<I", payload))
            else:
                args.append(rng.getrandbits(8))
                output = bytes(((x - args[2]) & 255) ^ args[3] for x in payload)
            yield name, args, head + payload + tail, head + output + tail
    for index in range(32):
        payload = rng.randbytes(128)
        a, b, mask = payload[32:64], payload[64:96], payload[96:]
        output = bytes((x & m) | (y & ~m) for x, y, m in zip(a, b, mask))
        start = (index % 4) * 32  # include in-place replacement of each input
        args = [DATA + start, DATA + 32, DATA + 64, DATA + 96]
        yield "combine32", args, payload, payload[:start] + output + payload[start + 32:]


def main(path, oracle):
    if oracle:
        from elf_oracle import load_library, reference
        exports, segments, pointers = load_library(NEON)
    for index, (name, args, data, expected) in enumerate(arrays(random.Random(SEED)), 1):
        path.write_bytes(data)
        result = run(NEON, name, path, args, "--stack", "--module-data")
        if result["data_hex"] != expected.hex():
            raise AssertionError(("Python", name, index, SEED))
        if oracle:
            wanted = reference(segments, pointers, exports[name], args, data, vectors=True)
            for key in ("v", "x"):
                result[key] = [int(x, 16) for x in result[key]]
            for key, value in wanted.items():
                if result[key] != value:
                    raise AssertionError(("Unicorn", key, name, index, SEED))
        elif name != "combine32":
            scalar = run(SCALAR, name, path, args)
            if scalar["data_hex"] != result["data_hex"]:
                raise AssertionError(("scalar", name, index, SEED))
            if args[1] >= 127 and result["steps"] >= scalar["steps"]:
                raise AssertionError(("expected vectorized loop", name, index))
    if oracle:
        print(f"PASS: {index} NEON calls vs pyelftools + Unicorn including all V registers, seed={SEED}")
        return
    for n, flags, status in [(15, [], "invalid read"), (16, ["--readonly"], "invalid write")]:
        data = bytes(range(n))
        path.write_bytes(data)
        fault = run(NEON, "offset32", path, [DATA, 4, 1], *flags, rc=3)
        if fault["status"] != status or fault["data_hex"] != data.hex() or fault["address"] != DATA:
            raise AssertionError(("vector bounds", n))
    print(f"PASS: {index} NEON outputs vs Python, 64 scalar comparisons, bounds and read-only checks")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--oracle", action="store_true")
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(tmp) / "array.bin", parser.parse_args().oracle)
