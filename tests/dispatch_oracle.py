"""Compare local AArch64 continuations, indirect calls and nested returns with Unicorn."""
from pathlib import Path
import random
import struct
import tempfile

from function_oracle import compare, EXIT

SEED = 50701
RET = 0xd65f03c0
ADD = 0x91000442  # add x2, x2, #1


def run(work):
    rng = random.Random(SEED)
    count = 0

    def check(words, args):
        nonlocal count
        try:
            compare(work, struct.pack(f"<{len(words)}I", *words), args)
        except Exception as exc:
            raise AssertionError((SEED, count, [hex(x) for x in words], args)) from exc
        count += 1

    for register in range(31):
        for opcode in [0xd61f0000, 0xd63f0000, 0xd65f0000]:  # br, blr, ret
            for skip in range(4):
                # Enter the target block at its head or at one of three
                # interior instructions. BLR X30 must read LR before linking.
                end = 4 if register != 4 else 5
                args = [rng.getrandbits(64) for _ in range(6)]
                args[end] = EXIT
                finish = 0xd65f0000 | (end << 5)
                adr = 0x10000000 | ((4 + skip) << 5) | register
                check([adr, opcode | (register << 5), ADD, finish, ADD, ADD, ADD, ADD,
                       RET if opcode == 0xd63f0000 else finish], args)
    for indirect in (False, True):
        for depth in range(1, 33):
            words = []
            for i in range(depth):
                # Save X19 and X30, call the next function and restore the
                # actual caller's link. Each frame occupies its own 16 bytes.
                words.append(0xa9bf7bf3)  # stp x19, x30, [sp, #-16]!
                if indirect and i % 2 == 0:
                    words += [0x100000be, 0xd63f03c0]  # adr x30, .+20 ; blr x30
                else:
                    words.append(0x94000004)  # bl .+16
                words += [ADD, 0xa8c17bf3, RET]  # ldp x19, x30, [sp], #16
            check(words + [ADD, RET], [0, 0, rng.getrandbits(64)])
    print(f"PASS: {count} branch and call chains vs Unicorn, 31 sources and 32 depths, seed={SEED}")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(tmp))
