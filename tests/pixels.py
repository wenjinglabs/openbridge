"""Check the same image kernel compiled at -O2 with and without vectorization."""
import argparse
import random
import struct
import tempfile
from pathlib import Path

from neon_checks import BUILD, DATA, run

SEED = 50201
LIBS = BUILD / "libpixels.so", BUILD / "libpixels_scalar.so"


def reference_pixels(data, offset, count, table, gain, divisor):
    if not divisor or abs(gain) > 1024:
        return data, (1 << 64) - 1
    output = bytearray(data)
    total = 0
    for i in range(count):
        pos = offset + 4 * i
        blue, green, red = data[pos:pos + 3]
        bias, = struct.unpack_from("<h", data, table + 2 * i)
        y = (77 * red + 150 * green + 29 * blue + 128) // 256
        value = (y - 128) * gain + bias
        amount = abs(value) // abs(divisor)
        level = min(255, max(0, 128 + (-amount if (value < 0) != (divisor < 0) else amount)))
        output[pos:pos + 3] = bytes([level]) * 3
        total += level
    return bytes(output), total


def samples(rng):
    for i, n in enumerate([0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 33, 127, 256, 1024]
                          + [rng.randrange(1281) for _ in range(47)]):
        gain, div = [(0, 1), (-1024, -1), (1024, 127), (-125, 240), (37, -88), (128, 256),
                     (1025, 10), (1, 0), (-1025, 255), (227, 360), (-308, -51), (256, 255),
                     (100, 2**31 - 1), (230, -(2**31)), (0, -1), (-500, 1024), (375, 255)][i] \
            if i < 17 else (rng.randrange(-1024, 1025), rng.randrange(-512, 513) or -1)
        head = 4 * (1 + i % 4)
        table = head + 4 * n + 2 * (i % 5)
        data = rng.randbytes(table + n * 2 + 13)
        if n >= 16:
            data = data[:head] + bytes(4) + bytes([255]) * 4 + data[head + 8:]
            data = data[:table] + struct.pack("<hh", -32768, 32767) + data[table + 4:]
        args = [DATA + head, n, DATA + table, gain & 0xffffffff, div & 0xffffffff]
        yield data, args, reference_pixels(data, head, n, table, gain, div)


def main(path, oracle):
    images = {}
    if oracle:
        from elf_oracle import load_library, reference
        images = {lib: load_library(lib) for lib in LIBS}
    for index, (data, args, expected) in enumerate(samples(random.Random(SEED)), 1):
        path.write_bytes(data)
        steps = []
        for lib in LIBS:
            result = run(lib, "grade_pixels", path, args, "--stack", "--module-data")
            steps.append(result["steps"])
            for key in ("v", "x"):
                result[key] = [int(x, 16) for x in result[key]]
            if result["data_hex"] != expected[0].hex() or result["x"][0] != expected[1]:
                raise AssertionError((lib.name, "Python", index, SEED))
            if oracle:
                exports, segments, pointers = images[lib]
                wanted = reference(segments, pointers, exports["grade_pixels"], args, data, vectors=True)
                for key, value in wanted.items():
                    if result[key] != value:
                        raise AssertionError((lib.name, "Unicorn", key, index, SEED))
        if args[1] == 1024:
            if steps[0] >= steps[1]:
                raise AssertionError(("expected vector loop", steps))
            print(f"1024 ARGB pixels: {steps[0]} vectorized vs {steps[1]} scalar guest instructions")
    print(f"PASS: {2 * index} pixel kernels vs Python" + (" + Unicorn" if oracle else "") + f", seed={SEED}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--oracle", action="store_true")
    with tempfile.TemporaryDirectory() as tmp:
        main(Path(tmp) / "scanline.bin", parser.parse_args().oracle)
