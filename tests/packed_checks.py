"""Check expanded relocation addresses against LLVM on our own NDK inputs."""
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

from elf_checks import BUILD, run
from elf_fixture import ANDROID, APS, ASZ, RELR, RENT, RSZ, ElfFixture

VARIANTS = ("plain", "aps2", "relr", "both", "compat")


def check(ok, detail):
    if not ok:
        raise AssertionError(detail)


class Image(ElfFixture):
    def __init__(self, name):
        self.path = BUILD / f"libpacked_{name}.so"
        super().__init__(self.path.read_bytes())

    def change(self, offset, payload):
        out = bytearray(self.data)
        if isinstance(payload, int):
            payload = struct.pack("<Q", payload)
        out[offset:offset+len(payload)] = payload
        return out

    def tag(self, key, value):
        return self.change(self.slots[key] + 8, value)

    def stream(self, value):
        check(len(value) <= self.tags[ASZ], "APS2 replacement is oversized")
        return self.change(self.at(self.tags[APS]), value.ljust(self.tags[ASZ], b"\0"))


def execute(path, seed):
    out = run(path, "--lib-dir", str(BUILD), "--symbol", "packed_sum", "--module-data", "--tls-data",
              "--repeat", "3", hex(seed))
    expected = seed + 36 * sum([1, 13, 5, 9, 17, 2]) + 2*7 + (2+3) + 3 + 7 + 1
    check(int(out["x"][0], 16) == expected % 2**64 and out["tls_data"][0]["hex"] == "0400000000000000",
          ("wrong packed pointer sum or TLS", path, out["x"][0]))
    return out


def compare_llvm(readelf, image, out):
    text = subprocess.check_output([readelf, "-r", "--wide", image.path], encoding="utf-8")
    entries = re.findall(r"^([0-9a-f]{16})\s+[0-9a-f]{16}\s+R_AARCH64_(\w+)(.*)$", text, re.M)
    check(len(entries) == out["relocations"] == 222, ("relocation count", len(entries), image.path))
    bias = out["modules"][0]["bias"]
    data = [(region["base"], bytes.fromhex(region["hex"])) for region in out["module_data"]]
    bindings = {item["slot"]: item for item in out["bindings"]}

    def actual(slot):
        for start, raw in data:
            if 0 <= slot - start <= len(raw)-8:
                return struct.unpack_from("<Q", raw, slot - start)[0]
        raise AssertionError(f"no relocated byte at {slot:x}")

    seen = set()
    for address, kind, args in entries:
        va = int(address, 16)
        slot = va + bias
        check(slot not in seen, ("duplicate", kind, va))
        seen.add(slot)
        if kind == "RELATIVE":
            addend = int(args, 16) if args.strip() else struct.unpack_from("<Q", image.data, image.at(va))[0]
            expected = bias + addend
        elif kind == "TLSDESC":
            check(bindings[slot]["kind"] == 1031 and actual(slot + 8) == out["tls_data"][0]["base"] - out["tp"],
                  "incorrect TLS offset")
            expected = 0x19000
        else:
            item = bindings[slot]
            check(item["name"] in args and item["kind"] == {"GLOB_DAT": 1025, "ABS64": 257, "JUMP_SLOT": 1026}[kind],
                  ("symbol", kind, item))
            expected = item["address"]
        check(actual(slot) == expected, (image.path, kind, hex(slot), hex(expected), hex(actual(slot))))


def sleb(value):
    data = bytearray()
    while True:
        byte = value & 127
        value >>= 7
        if (value == 0 and byte < 64) or (value == -1 and byte >= 64):
            return bytes(data + bytes([byte]))
        data.append(byte | 128)


def aps(*words):
    return b"APS2" + b"".join(sleb(x) for x in words)


def grouped(readelf, image, tmp):
    # The first 48 slots form eight repetitions of ROW. Make them all point
    # to the first element instead. A shared addend is applied once per
    # group. The other groups keep the LLVM offsets, info and addends.
    text = subprocess.check_output([readelf, "-r", "--wide", image.path], encoding="utf-8")
    rows = [(int(addr,16), int(info,16), int(value,16) if kind == "RELATIVE" else 0)
            for addr, info, kind, value in re.findall(
                r"^([0-9a-f]{16})\s+([0-9a-f]{16})\s+R_AARCH64_(\w+)(.*)$", text, re.M) if kind != "JUMP_SLOT"]
    relative = [r for r in rows if r[1] == 1027]
    symbolic = [r for r in rows if r[1] != 1027]
    base, _, addend = relative[0]
    check(len(relative) == 217 and relative[47][0] == base + 47*8, "unexpected fixture")
    fields = [len(rows), base - 8, 48, 15, 8, 1027, addend]
    target, i = base + 47*8, 48
    while i < len(relative):
        count = 1
        stride = relative[i][0] - target
        while i+count < len(relative) and relative[i+count][0] - relative[i+count-1][0] == stride:
            count += 1
        fields.extend([count, 11, stride, 1027])
        for target, info, value in relative[i:i+count]:
            fields.append(value - addend)
            addend = value
        i += count
    fields.extend([len(symbolic), 0])
    for addr, info, _ in symbolic:
        fields.extend([addr - target, info])
        target = addr
    tmp.write_bytes(image.stream(aps(*fields)))
    result = run(tmp, "--lib-dir", str(BUILD), "--symbol", "packed_sum", "b")
    check(int(result["x"][0],16) == 1733 - 8*47 + 48*2, "shared APS2 group addend")


def invalid(images):
    a, b, c = (images[n] for n in ("aps2", "both", "compat"))
    relr = b.at(b.tags[RELR])
    first = struct.unpack_from("<Q", b.data, relr)[0]
    yield a.stream(b"APS1...")  # unknown magic
    yield a.tag(ASZ, 5)
    yield a.tag(ASZ, a.tags[ASZ] - 1)
    yield a.stream(b"APS2" + b"\x80"*9 + b"\x02")
    yield a.stream(b"APS2" + b"\xff"*10)
    yield a.stream(aps(-1, 0))
    yield a.stream(aps(16385, 0))
    yield a.stream(aps(1, -1))
    yield a.stream(aps(1, 0, 0, 0))
    yield a.stream(aps(1, 0, 2, 0))
    yield a.stream(aps(1, 0, 1, 4))
    yield a.stream(aps(1, 0, 1, 16))
    yield a.stream(aps(1, 2**63-1, 1, 11, 1, 1027, 0))
    yield a.stream(aps(1, 0, 1, 11, 0, 1027, 0))
    yield a.stream(aps(1, 0, 1, 11, 8, 1028, 0))
    yield a.tag(9, 8)
    yield a.change(a.slots[ASZ], 30)
    yield b.tag(RENT, 4)
    yield b.tag(RSZ, 7)
    yield b.tag(RELR, b.tags[RELR] + 1)
    yield b.change(b.slots[RENT], ANDROID + 3)
    yield c.change(c.slots[ANDROID], RELR)
    yield b.change(relr, 1)
    yield b.change(relr, first + 2)
    yield b.change(relr, 2**64 - 8)
    yield b.change(relr, 0)
    yield b.change(relr + 8, first)
    yield b.change(b.at(first), 2**61)
    yield b.stream(aps(1, 0, 1, 11, first, 1027, 0))  # duplicate between formats
    yield b.stream(aps(1, 0, 1, 11, first-8, 1031, 0))  # upper half of TLSDESC overlaps RELR
    yield b.stream(aps(0, 0) + b"\x01")


def main(readelf):
    images, stats = {}, {}
    with tempfile.TemporaryDirectory() as work:
        tmp = Path(work) / "libcase.so"
        for name in VARIANTS:
            image = images[name] = Image(name)
            tags = image.tags
            check((APS in tags) == (name in ("aps2", "both", "compat")), "APS2 not emitted")
            check((RELR in tags) == (name in ("relr", "both")) and (ANDROID in tags) == (name == "compat"),
                  "wrong RELR tags")
            out = execute(image.path, 11)
            compare_llvm(readelf, image, out)
            stripped = bytearray(image.data)
            stripped[40:48], stripped[58:64] = bytes(8), bytes(6)
            tmp.write_bytes(stripped)
            other = execute(tmp, 11)
            check(out["module_data"] == other["module_data"], "section headers affected relocation")
            execute(tmp, 2**64-1)
            stats[name] = dict(sha256=hashlib.sha256(image.data).hexdigest(), file_bytes=len(image.data),
                               expanded=out["relocations"], sum=int(out["x"][0],16),
                               table_bytes=sum(tags.get(k,0) for k in (8,ASZ,RSZ,ANDROID+1,2)))
        grouped(readelf, images["aps2"], tmp)
        for n, broken in enumerate(invalid(images), 1):
            tmp.write_bytes(broken)
            try:
                run(tmp, "--lib-dir", str(BUILD), "--exports", rc=4)
            except AssertionError as e:
                raise AssertionError(f"malformed relocation case {n}") from e
    tool = subprocess.check_output([readelf, "--version"], encoding="utf-8").strip()
    report = dict(llvm=tool, layouts=stats, malformed=n, grouped_addend=True, sectionless=True)
    (BUILD / "packed-result.json").write_text(json.dumps(report,indent=2) + "\n", encoding="utf-8")
    print(f"PASS: {len(stats)*222} expanded slots vs LLVM, grouped APS2, sectionless inputs, {n} rejections")


if __name__ == "__main__":
    main(sys.argv[1])
