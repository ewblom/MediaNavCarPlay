"""Shows which version of USBware.dll is in NK.BIN, the Windows CE image of a head unit, and whether the driver knows it. For work on
other versions; installing does not need it. NK.BIN is only read.   python usbware.py NK.BIN"""
import re, struct, sys
from pathlib import Path
def find(nk):
    """(base address, size, sizes of the sections, code of the first section)"""
    try:
        if nk[:7] != b"B000FF\n": raise ValueError
        start, size = struct.unpack_from("<II", nk, 7); rom = bytearray(size); at = 15
        while True:
            to, n, check = struct.unpack_from("<III", nk, at); at += 12
            if not to: break
            part = nk[at:at + n]; at += n; to -= start
            if len(part) != n or to < 0 or to + n > size or sum(part) & 0xFFFFFFFF != check: raise ValueError
            rom[to:to + n] = part
        head = struct.unpack_from("<I", rom, 0x44)[0] - start; count = struct.unpack_from("<17I", rom, head)[4]
        for i in range(count):
            m = struct.unpack_from("<8I", rom, head + 84 + 32 * i); name = m[4] - start
            if rom[name:name + 12].lower() == b"usbware.dll\0": break
        else: sys.exit("There is no USBware.dll in this NK.BIN.")
        e = struct.unpack_from("<HHIIHHII", rom, m[5] - start); parts = [struct.unpack_from("<6I", rom, m[6] - start + 24 * k) for k in range(e[0])]
        at = parts[0][3] - start; return e[3], e[7], [p[0] for p in parts], bytes(rom[at:at + parts[0][0]])
    except (ValueError, IndexError, struct.error): sys.exit("NK.BIN is damaged or incomplete. Copy it from the head unit again.")
def checksum(code):
    h = 0x811C9DC5
    for (w,) in struct.iter_unpack("<I", code): h = (h ^ w) * 0x01000193 & 0xFFFFFFFF
    return h
if __name__ == "__main__":
    if len(sys.argv) != 2: sys.exit(__doc__)
    base, size, sections, code = find(Path(sys.argv[1]).read_bytes()); own = (base + 0x1000, len(code), checksum(code[:len(code) & ~3]))
    known = tuple(int(x, 16) for x in re.findall(r"#define USBWARE_\w+ 0x(\w+)u", (Path(__file__).resolve().parent / "usbware_id.h").read_text(encoding="utf-8")))
    print("USBware.dll at 0x%X, size 0x%X, sections %s" % (base, size, " ".join("0x%X" % x for x in sections))); print("code at 0x%X, size 0x%X, checksum 0x%08X" % own)
    print("The driver knows this version." if own == known else "The driver does not know this version: the addresses in cplay.c have to be found again first.")
