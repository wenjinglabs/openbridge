"""Unicorn comparison of distant branches and installs with small translation caches."""
import random
from block_checks import BUILD, run
from elf_oracle import load_library, reference

SEED = 50901


def check():
    library = BUILD / "libpaged.so"
    exports, regions, pointers = load_library(library)
    rng = random.Random(SEED)
    count = 0
    for symbol in exports:
        if symbol == "paged_bad":
            continue
        for value in [0, 1, 2, 5, 7, 10, 11, 12, 21, 64] + [rng.getrandbits(64) for _ in range(6)]:
            if symbol == "paged_loop":
                value %= 65
            args = [value, rng.getrandbits(64), rng.getrandbits(64)]
            expected = reference(regions, pointers, exports[symbol], args, b"", vectors=True)
            for block, limit in ((1, 0), (7, 8192), (64, 8 * 1024 * 1024)):
                actual = run(library, "--symbol", symbol, "--stack", "--vectors", "--module-data",
                             "--jit-block-size", block, "--jit-cache-bytes", limit, *map(hex, args))
                for name in ("x", "v"):
                    actual[name] = [int(v, 16) for v in actual[name]]
                for key, wanted in expected.items():
                    if actual[key] != wanted:
                        raise AssertionError((SEED, symbol, value, block, limit, key))
                count += 1
    if count != 384:
        raise AssertionError("missing paged exports")
    print(f"PASS: {count} cross-page ELF calls vs Unicorn, uncached, 8 KiB and 8 MiB caches, seed={SEED}")


if __name__ == "__main__":
    check()
