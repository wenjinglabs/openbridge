"""ZIP32 and dependency regressions using only project-built ARM64 fixtures."""
import io
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import warnings
import zipfile

BUILD = Path(__file__).resolve().parents[1] / "build"
PREFIX = "lib/arm64-v8a/"
NAMES = ["libfacade.so", "libconsumer.so", "libprovider.so"]


class Streaming(io.BytesIO):
    def seek(self, *_):
        raise io.UnsupportedOperation("stream")


def archive(names=NAMES, align=16384, method=0, streaming=False, directory=PREFIX):
    stream = Streaming() if streaming else io.BytesIO()
    with warnings.catch_warnings(), zipfile.ZipFile(stream, "w") as z:
        warnings.simplefilter("ignore", UserWarning)
        z.writestr("assets/notes.txt", "OpenBridge", compress_type=8)
        z.comment = b"nonempty APK comment"
        for name in names:
            entry = zipfile.ZipInfo(directory + name)
            entry.compress_type = method
            if align:
                pad = -(stream.tell() + 34 + len(entry.filename)) % align
                entry.extra = struct.pack("<HH", 0x1a2b, pad) + bytes(pad)
            z.writestr(entry, (BUILD / name).read_bytes())
    return stream.getvalue()


def run(path, *args, expect=None):
    result = subprocess.run([BUILD / "ob-func.exe", path, "--symbol", "combined", *args, "5"],
                            capture_output=True, timeout=5)
    if expect:
        if result.returncode != 4 or expect not in result.stderr.decode(errors="replace"):
            raise AssertionError((expect, result.returncode, result.stderr[:250]))
    else:
        if result.returncode:
            raise AssertionError((result.returncode, result.stderr[:250]))
        return json.loads(result.stdout)


def mutate(data, offset, fmt, value):
    b = bytearray(data)
    struct.pack_into("<" + fmt, b, offset, value)
    return b


def check(tmp):
    package = tmp / "arm64 sample.apk"
    target = str(package) + "!/" + PREFIX + NAMES[0]
    regular = run(BUILD / NAMES[0], "--lib-dir", BUILD)
    for align in (4096, 16384):
        for streaming in (False, True):
            package.write_bytes(archive(align=align, streaming=streaming))
            result = run(target)
            for key in ("x", "data_hex", "steps", "nzcv", "sp", "bindings", "modules"):
                if result[key] != regular[key]:
                    raise AssertionError((align, streaming, key))
            if int(result["x"][0], 16) != 18 or len(result["modules"]) != 3:
                raise AssertionError("wrong cross-library result")
    source = archive()
    end = source.rindex(b"PK\x05\x06")
    central, = struct.unpack_from("<I", source, end + 16)
    with zipfile.ZipFile(io.BytesIO(source)) as z:
        member = z.getinfo(PREFIX + NAMES[0])
        local = member.header_offset
        start = source.index((BUILD / NAMES[0]).read_bytes())
    hn, ex, comment = struct.unpack_from("<HHH", source, central + 28)
    index = central + 46 + hn + ex + comment
    bad = [
        (source[:15], "ZIP32 length"), (source[:-1], "missing APK central directory"),
        (archive(align=0), "page aligned"), (archive(method=8), "uncompressed"),
        (archive(names=NAMES[:2]), "missing ARM64 library"),
        (archive(names=NAMES + NAMES[:1]), "duplicate ARM64 library"),
        (archive(directory="lib/x86_64/"), "missing ARM64 library"),
        (mutate(source, end + 4, "H", 1), "multi-disk"),
        (mutate(source, end + 16, "I", central - 5), "directory extent"),
        (mutate(source, index, "I", 0), "central record"),
        (mutate(source, index + 42, "I", 0), "duplicate ZIP local"),
        (mutate(source, index + 42, "I", central), "local offset"),
        (mutate(source, index + 8, "H", 1), "unencrypted"),
        (mutate(source, index + 28, "H", 65535), "truncated APK"),
        (mutate(source, local, "I", 0), "local header"),
        (mutate(source, local + 8, "H", 8), "local header"),
        (mutate(source, local + 14, "I", 0), "local dimensions"),
        (mutate(source, local + 30, "B", 88), "local name"),
        (mutate(source, start + 17, "B", source[start + 17] ^ 1), "CRC mismatch"),
    ]
    for data, reason in bad:
        package.write_bytes(data)
        run(target, expect=reason)
    package.write_bytes(source)
    run(target, "--lib-dir", BUILD, expect="must share the same archive")
    run(target.replace("arm64-v8a", "x86_64"), expect="invalid APK library directory")
    run(target.replace("libfacade.so", "../libfacade.so"), expect="invalid APK library directory")
    if list(tmp.iterdir()) != [package]:
        raise AssertionError("unexpected extraction")
    print(f"PASS: four stored ZIP layouts, same three-DSO state, {len(bad)+3} invalid APK cases")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(tmp))
