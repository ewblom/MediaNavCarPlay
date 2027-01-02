"""Shows which version of USBware.dll is in NK.BIN, the Windows CE image of a head unit, and whether the driver knows it. In another version it
looks for the places that the driver needs. Installing does not need it. NK.BIN is only read.   python usbware.py NK.BIN"""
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
# What the driver calls (see cplay.c): number of instructions to compare, and their checksum without the addresses in them. Short functions look
# alike, so for those the code behind them counts as well
CALLS = {
    "usb_register": (55, 0xD80B9344),
    "usb_unregister": (34, 0xA2F6767E),
    "usb_offer_again": (10, 0x532AF6C5),
    "usb_lock": (28, 0x4D0DAAB1),
    "usb_unlock": (32, 0xFB3B1B7D),
    "usb_request": (10, 0x7A893C79),
    "usb_config": (322, 0xBD93A152),
    "usb_alternate": (63, 0xC12EF24E),
    "usb_open": (8, 0xED11EEDA),
    "usb_stop": (31, 0x41DB9560),
    "usb_close": (33, 0x9AEBFA0F),
    "usb_sleep": (15, 0xCEC55B1A),
    "usb_alloc": (56, 0x3E42D57E),
    "usb_fill": (19, 0x598BFE26),
    "usb_submit": (57, 0x84BE785E),
    "usb_free": (51, 0x35671C9F),
}
# What it reads: the instruction of a function that has the address, and how far the value is from there
DATA = {"STACK_LOCK": ("usb_lock", 4, 0), "STACK_FIRST": ("usb_register", 24, 0), "STACK_DRIVERS": ("usb_register", 24, 4)}
def shape(words, base, size):
    """The instructions without the addresses inside USBware.dll, which differ in every version, and {instruction: address}"""
    high = {}; out = []; found = {}
    for i, w in enumerate(words):
        op, rs, rt, low = w >> 26, w >> 21 & 31, w >> 16 & 31, w & 0xFFFF; write = rt if op in (9, 13) or 32 <= op < 40 else w >> 11 & 31 if op == 0 else None; old = high.get(rs)
        if op == 15:                                                                                       # lui: the high half
            high.pop(rt, None)
            if base >> 16 <= low <= base + size + 0x8000 >> 16: high[rt] = low << 16; w &= ~0xFFFF
        elif old is not None and (op in (9, 13) or op >= 32): found[i] = old + (low - 0x10000 if low > 0x7FFF and op != 13 else low); w &= ~0xFFFF
        elif op in (2, 3) and base <= (base & 0xF0000000 | (w & 0x3FFFFFF) << 2) < base + size: w &= ~0x3FFFFFF   # j, jal
        if write is not None: high.pop(write, None)
        out.append(w)
    return out, found
def mark(words): return checksum(struct.pack("<%dI" % len(words), *words))
def places(base, size, code):
    """{name: the places where it can be}, and a short checksum of every function, to compare two versions"""
    words = struct.unpack("<%dI" % (len(code) // 4), code[:len(code) & ~3]); text = base + 0x1000; starts = {0}
    for i, w in enumerate(words):
        if w >> 26 == 3: starts.add((base & 0xF0000000 | (w & 0x3FFFFFF) << 2) - text >> 2)                     # called from somewhere
        if w == 0x03E00008:                                                                                  # after a return
            i += 2
            while i < len(words) and not words[i]: i += 1
            starts.add(i)
    starts = sorted(i for i in starts if 0 <= i < len(words)); at = {}
    for name, (n, want) in CALLS.items(): at[name] = [text + 4 * i for i in starts if i + n <= len(words) and mark(shape(words[i:i + n], base, size)[0]) == want]
    for name, (call, i, more) in DATA.items():
        at[name] = [shape(words[(a - text) // 4:(a - text) // 4 + CALLS[call][0]], base, size)[1].get(i, 0) + more for a in at[call]]
    return at, ["%04X" % (mark(shape(words[a:b], base, size)[0]) & 0xFFFF) for a, b in zip(starts, starts[1:] + [len(words)])]
if __name__ == "__main__":
    if len(sys.argv) != 2: sys.exit(__doc__)
    base, size, sections, code = find(Path(sys.argv[1]).read_bytes()); own = (base + 0x1000, len(code), checksum(code[:len(code) & ~3]))
    known = tuple(int(x, 16) for x in re.findall(r"#define USBWARE_\w+ 0x(\w+)u", (Path(__file__).resolve().parent / "usbware_id.h").read_text(encoding="utf-8")))
    print("USBware.dll at 0x%X, size 0x%X, sections %s" % (base, size, " ".join("0x%X" % x for x in sections))); print("code at 0x%X, size 0x%X, checksum 0x%08X" % own)
    if own == known: print("The driver knows this version."); sys.exit()
    at, marks = places(base, size, code); good = sum(len(a) == 1 for a in at.values())
    print("The driver does not know this version. It needs %d places, found here: %d" % (len(at), good))
    for name, a in at.items(): print("  %-16s%s" % (name, " or ".join("0x%X" % x for x in a) if a else "not found"))
    print("Finding them all does not mean that it works: that has to be checked and tested first.\nA short checksum of each function, to compare versions:\n" + "".join(marks))
