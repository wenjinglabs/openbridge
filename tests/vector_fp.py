"""Same ARM64 loop compiled with scalar, vector and fused operations."""
import argparse
import random
import struct
import tempfile
from pathlib import Path

from neon_checks import BUILD, DATA, run

LIBS = {name: BUILD / f"lib{name}.so" for name in ("fpscalar", "fpneon", "fpfused")}
SEED = 30601


def rounding_case(bits):
    # (1-e)*(1+e) rounds to 1 before adding -1 in the unfused builds.
    # One full vector and one scalar tail must both return -e**2 when fused.
    fmt, precision, n = ("f", 23, 5) if bits == 32 else ("d", 52, 3)
    e = 2.0 ** -precision
    values = [1 + e] * n + [-e] * n + [-1.0] * n
    data = struct.pack(f"<{3*n}{fmt}", *values)
    size = len(data) // 3
    fused = struct.pack(f"<{n}{fmt}", *([-e * e] * n)) + data[size:]
    return n, data, bytes(size) + data[size:], fused


def inputs(bits, rng):
    width = bits // 8
    n, data, plain, fused = rounding_case(bits)
    yield n, data, plain, fused
    sign = 1 << (bits - 1)
    inf = 0x7f800000 if bits == 32 else 0x7ff0000000000000
    edge = [0, sign, 1, sign | 1, inf - 1, inf, sign | inf, inf | 31, inf | ((sign - inf) >> 1) | 12]
    for n in [0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17, 31, 32, 33, 127, 257] + [rng.randrange(256) for _ in range(14)]:
        if n <= 9:
            payload = b"".join(edge[i % len(edge)].to_bytes(width, "little") for i in range(3 * n))
        else:
            payload = rng.randbytes(3 * n * width)
        yield n, payload, None, None


def main(tmp, oracle):
    if oracle:
        from elf_oracle import load_library, reference
        mappings = {name: load_library(path) for name, path in LIBS.items()}
    rng = random.Random(SEED)
    count = 0
    for bits in (32, 64):
        width, symbol = bits // 8, f"mix{bits}"
        for i, (n, payload, plain, fused) in enumerate(inputs(bits, rng)):
            if not oracle and i == 0:
                (BUILD / f"{symbol}.bin").write_bytes(payload)
            size = n * width
            start = DATA + width
            args = [start, start + size, start + 2 * size, n]
            data = rng.randbytes(width) + payload + rng.randbytes(13)
            tmp.write_bytes(data)
            variants = {}
            for name, lib in LIBS.items():
                out = run(lib, symbol, tmp, args, "--stack", "--module-data")
                variants[name] = out
                actual = bytes.fromhex(out["data_hex"])
                expected = fused if name == "fpfused" else plain
                if expected is not None and actual != data[:width] + expected + data[-13:]:
                    raise AssertionError(("single rounding", symbol, name))
                if actual[:width] != data[:width] or actual[width+size:] != data[width+size:]:
                    raise AssertionError(("changed input or guard bytes", name, n))
                if oracle:
                    exports, regions, pointers = mappings[name]
                    wanted = reference(regions, pointers, exports[symbol], args, data, vectors=True)
                    for key in ("v", "x"):
                        out[key] = [int(x, 16) for x in out[key]]
                    for key, value in wanted.items():
                        if out[key] != value:
                            raise AssertionError(("Unicorn", symbol, name, i, SEED, key))
                count += 1
            if variants["fpscalar"]["data_hex"] != variants["fpneon"]["data_hex"]:
                raise AssertionError(("scalar vs vector", symbol, i, SEED))
            if n >= 127 and not variants["fpfused"]["steps"] < variants["fpneon"]["steps"] < variants["fpscalar"]["steps"]:
                raise AssertionError(("unexpected loop shape", symbol, n))
    label = "Unicorn register and memory comparison" if oracle else "scalar comparison and rounding"
    print(f"PASS: {count} NDK FP array runs, {label}, seed={SEED}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--oracle", action="store_true")
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(tmp) / "mix.bin", parser.parse_args().oracle)
