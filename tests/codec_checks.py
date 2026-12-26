"""Cross-decode NDK ARM64 zlib and Python zlib, including non-success statuses."""
import hashlib
import json
from pathlib import Path
import random
import struct
import subprocess
import tempfile
import zlib

BUILD = Path(__file__).resolve().parents[1] / "build"
SO = BUILD / "libcodec.so"
LIMIT = 8192
SEED = 230049


def check(ok, detail):
    if not ok:
        raise AssertionError(detail)


def run():
    rng = random.Random(SEED)
    report = {"seed": SEED, "libcodec_sha256": hashlib.sha256(SO.read_bytes()).hexdigest(),
              "python_zlib": zlib.ZLIB_RUNTIME_VERSION, "roundtrips": 0, "calls": 0, "bytes": 0,
              "peak_heap_bytes": 0, "max_steps": 0, "errors": []}
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp) / "block.bin"

        def block(src, level=None, cap=LIMIT-8, status=0):
            check(len(src) <= LIMIT and 0 <= cap <= LIMIT-8, "test size")
            # Offset 0 stores uLongf. The output, gap and input occupy disjoint ranges.
            before = struct.pack("<Q", cap) + b"\xa5" * (LIMIT-8) + (src or b"\0")
            path.write_bytes(before)
            name = "inflate_block" if level is None else "deflate_block"
            args = ["ptr:data+8", "ptr:data", "ptr:data+8192", "u64:" + str(len(src))]
            if level is not None:
                args.append(f"i32:{level}")
            cmd = [BUILD / "ob-func.exe", SO, "--symbol", name, "--budget", "16000000",
                   "--data", path, "--returns", "i32"]
            for arg in args:
                cmd += ["--arg", arg]
            p = subprocess.run(cmd, capture_output=True, timeout=30)
            check(not p.returncode, (name, len(src), p.stderr[:300], p.stdout[:300]))
            row = json.loads(p.stdout)
            module, = row["modules"]
            check(row["closed"] and row["status"] == "ok" and "libz.so" not in module["needed"],
                  "did not translate static zlib")
            check(int(row["call"]["value"]) == status, (name, len(src), level, status, row["call"]))
            heap = row["heap"]
            check(heap["blocks"] == heap["bytes"] == 0 and heap["allocations"] == heap["frees"], "leaked heap")
            data = bytes.fromhex(row["data_hex"])
            size, = struct.unpack_from("<Q", data)
            check(size <= cap and data[8+cap:] == before[8+cap:], "output escaped declared capacity")
            report["calls"] += 1
            report["peak_heap_bytes"] = max(report["peak_heap_bytes"], heap["peak"])
            report["max_steps"] = max(report["max_steps"], row["steps"])
            report.update(rx_bytes=module["text_bytes"], jit_code_bytes=row["code_bytes"],
                          jit_mapped_bytes=row["mapped_bytes"], decoded_bytes=row["decoded_bytes"])
            return data[8:8+size]

        corpus = [b"", bytes(range(256)) * 31, "OpenBridge 压缩校验 🌊\n".encode() * 240,
                  bytes(8000), b"abcdefghij" * 800]
        corpus += [rng.randbytes(n) for n in (1, 17, 127, 251, 512, 1024, 4095, 4096, 4097, 8000)]
        for src in corpus:
            for level in (-1, 0, 1, 6, 9):
                packed = block(src, level)
                inflater = zlib.decompressobj()
                check(inflater.decompress(packed) == src and inflater.eof and not inflater.unused_data,
                      "bad guest stream")
                check(block(zlib.compress(src, level), cap=max(1, len(src))) == src, "bad guest decode")
                report["bytes"] += len(src)
                report["roundtrips"] += 1

        valid = zlib.compress(b"test" * 100)
        broken = valid[:-1] + bytes([valid[-1] ^ 1])
        for reason, data, level, cap, code in [
            ("header", b"bad header", None, 1024, -3), ("truncated", valid[:-2], None, 1024, -3),
            ("checksum", broken, None, 1024, -3), ("short inflate", valid, None, 13, -5),
            ("short deflate", b"short", 6, 2, -5), ("level", b"hello", 10, 32, -2)
        ]:
            block(data, level, cap, code)
            report["errors"].append(dict(case=reason, status=code))
    (BUILD / "codec-result.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"PASS: ARM64 vs Python zlib, {report['calls']} calls, {report['roundtrips']} exchanges, "
          f"{report['bytes']} bytes, {len(report['errors'])} error results")


if __name__ == "__main__":
    run()
