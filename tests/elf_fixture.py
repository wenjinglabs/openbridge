"""Inspect ELF64 program headers and dynamic entries in the test fixtures."""
import struct

APS, ASZ = 0x60000011, 0x60000012
RELR, RSZ, RENT = 36, 35, 37
ANDROID = 0x6fffe000



class ElfFixture:
    def __init__(self, data):
        self.data = data
        ph = struct.unpack_from("<Q", self.data, 32)[0]
        count = struct.unpack_from("<H", self.data, 56)[0]
        headers = [struct.unpack_from("<IIQQQQQQ", self.data, ph + 56*i) for i in range(count)]
        self.loads = [h for h in headers if h[0] == 1]
        dyn = next(h for h in headers if h[0] == 2)
        self.tags, self.slots = {}, {}
        for entry in range(dyn[2], dyn[2] + dyn[5], 16):
            tag, value = struct.unpack_from("<QQ", self.data, entry)
            if not tag:
                break
            self.tags[tag], self.slots[tag] = value, entry

    def at(self, va):
        for h in self.loads:
            if h[3] <= va < h[3] + h[5]:
                return va - h[3] + h[2]
        raise AssertionError(f"missing fixture data at {va:x}")

    def plt_imports(self):
        # Linker output in these fixtures uses Elf64_Rela and Elf64_Sym.
        syms, strings = (self.at(self.tags[t]) for t in (6, 5))
        start = self.at(self.tags[23])
        for offset in range(start, start + self.tags[2], 24):
            info, = struct.unpack_from("<Q", self.data, offset + 8)
            name, = struct.unpack_from("<I", self.data, syms + (info >> 32) * 24)
            yield self.data[strings + name:].split(b"\0", 1)[0].decode()
