"""Links the MIPS objects that LLVM makes into a program or a driver for Windows CE 6.
   python link.py -o OUT --entry NAME [--dll] [--export NAME]... [--order FILE] [--map FILE] OBJECT...

Reads ELF, writes PE. Functions of Windows are found by their number in functions.txt. The file in memory:
   .text   a jump of 16 bytes for each function of Windows, then our code
   .rdata  constants, the list of functions we need, and the ones a driver offers
   .data   the addresses that Windows fills in, then our variables
   .reloc  only in a driver: every place that holds an address, because a driver is loaded anywhere
All sections are marked "never paged out", so the program runs on when the USB stick is pulled."""
import argparse, struct, sys
from pathlib import Path

PAGE, FILE_UNIT, HEADERS = 0x1000, 0x200, 0x400
JUMP = 16                                                         # bytes of the jump to a function of Windows
IN_PLACE = 0x08000000                                             # never paged out
FIX_ADDRESS, FIX_JUMP, FIX_HIGH, FIX_LOW, FIX_HINT = 2, 4, 5, 6, 37      # R_MIPS_32, 26, HI16, LO16 and JALR
BASE_HIGH, BASE_LOW, BASE_ADDRESS, BASE_JUMP = 4, 2, 3, 5         # the same in .reloc: HIGHADJ, LOW, HIGHLOW, MIPS_JMPADDR

def up(n, unit): return -(-n // unit) * unit
def signed(n): return n - 0x10000 if n & 0x8000 else n
def high(address): return address + 0x8000 >> 16 & 0xFFFF         # the low half is added with its sign

class Section:
    """A piece of code or data from an object. fixes: (offset, kind, symbol). at: its address, once that is known"""
    def __init__(self, name, kind, data, size, unit): self.name, self.kind, self.data, self.size, self.unit = name, kind, data, size, unit; self.fixes = []; self.offset = self.at = None

class Symbol:
    """section: None when it is defined elsewhere"""
    def __init__(self, name, value, section, info): self.name, self.value, self.section, self.binding, self.function = name, value, section, info >> 4, info & 15 == 2
    def address(self): return self.section.at + self.value

def read_object(path):
    d = Path(path).read_bytes()
    if d[:6] != b"\x7fELF\1\1" or struct.unpack_from("<H", d, 18)[0] != 8: sys.exit("%s is not a 32 bit MIPS object" % path)
    table, = struct.unpack_from("<I", d, 32); step, count, names = struct.unpack_from("<3H", d, 46)
    heads = [struct.unpack_from("<10I", d, table + i * step) for i in range(count)]            # name, type, flags, address, offset, size, link, info, unit, step
    def text(section, at): start = heads[section][4] + at; return d[start:d.index(0, start)].decode()
    sections = []
    for name, sort, flags, _, offset, size, _, _, unit, _ in heads:
        used = sort in (1, 8) and flags & 2; kind = "text" if flags & 4 else "bss" if sort == 8 else "data" if flags & 1 else "rdata"
        sections.append(Section(text(names, name), kind, d[offset:offset + size] if sort == 1 else b"", size, max(unit, 1)) if used else None)
    symbols = []
    for _, sort, _, _, offset, size, link, _, _, _ in heads:
        if sort != 2: continue
        for at in range(offset, offset + size, 16):
            name, value, _, info, _, index = struct.unpack_from("<IIIBBH", d, at); name = text(link, name)
            if index == 0xFFF2: sys.exit("%s: %s has no section, build with -fno-common" % (path, name))
            symbols.append(Symbol(name, value, sections[index] if index < count else None, info))
            symbols[-1].missing, symbols[-1].fixed = index == 0, index == 0xFFF1
    for _, sort, _, _, offset, size, _, target, _, _ in heads:
        if sort != 9 or not sections[target]: continue
        for at in range(offset, offset + size, 8): where, info = struct.unpack_from("<II", d, at); sections[target].fixes.append((where, info & 255, symbols[info >> 8]))
    return [s for s in sections if s], symbols

def place(sections, order):
    """Gives each section its offset among those of its kind. order: names of functions whose code comes first. Returns the size of each kind"""
    size = dict.fromkeys(("text", "rdata", "data", "bss"), 0); first = {}
    for s in sections:
        if s.kind == "text": first.setdefault(s.name, s)
    front = [first[".text." + n] for n in order if ".text." + n in first]
    for s in front + [s for s in sections if s not in front]: s.offset = up(size[s.kind], s.unit); size[s.kind] = s.offset + s.size
    return size

def import_table(names, numbers, at, data_at):
    """The list of functions of Windows for .rdata at this address, and the same list for the start of .data"""
    if not names: return b"", b"", 0
    wanted = b"".join(struct.pack("<I", 1 << 31 | numbers[n]) for n in names) + bytes(4); head = 40              # 40: one entry and an empty one
    return struct.pack("<5I", at + head, 0, 0, at + head + len(wanted), data_at) + bytes(20) + wanted + b"COREDLL.dll\0", wanted, head

def export_table(names, file, at, find):
    """What a driver offers. names: sorted, Windows searches them by halves"""
    n = len(names); strings = file.encode() + b"\0"; places = []; text_at = at + 40 + 12 * n                     # 12: as others leave it, 10 are used
    for name in names: places.append(text_at + len(strings)); strings += name.encode() + b"\0"
    head = struct.pack("<IIHHIIIIIII", 0, 0, 0, 0, text_at, 1, n, n, at + 40, at + 40 + 4 * n, at + 40 + 8 * n)
    return head + struct.pack("<%dI" % (2 * n), *map(find, names), *places) + struct.pack("<%dH" % n, *range(n)) + bytes(2 * n) + strings

def fix(section, image, start, base, moved):
    """Fills in the addresses that the code of a section refers to. moved: collects the places for .reloc"""
    waiting = []                                                  # upper halves, until the lower half says whether to round up
    for where, kind, symbol in section.fixes:
        if kind in (0, FIX_HINT): continue
        here = section.at + where; at = here - start; word, = struct.unpack_from("<I", image, at); to = symbol.target
        if to is None: sys.exit("%s refers to %s, which is not in the program" % (section.name, symbol.name))
        def put(value, at=at): struct.pack_into("<I", image, at, value & 0xFFFFFFFF)
        if kind == FIX_ADDRESS: put(word + to); moved.append((here - base, BASE_ADDRESS, 0))
        elif kind == FIX_JUMP:
            to += (word & 0x3FFFFFF) << 2
            if to >> 28 != here + 4 >> 28: sys.exit("%s is too far away" % symbol.name)
            put(word & 0xFC000000 | to >> 2 & 0x3FFFFFF); moved.append((here - base, BASE_JUMP, 0))
        elif kind == FIX_HIGH: waiting.append((here, word, symbol))
        elif kind == FIX_LOW:
            low = signed(word & 0xFFFF)
            for h in [h for h in waiting if h[2] is symbol]:
                full = to + ((h[1] & 0xFFFF) << 16) + low & 0xFFFFFFFF
                put(h[1] & 0xFFFF0000 | high(full), h[0] - start); moved.append((h[0] - base, BASE_HIGH, full & 0xFFFF)); waiting.remove(h)
            put(word & 0xFFFF0000 | to + low & 0xFFFF); moved.append((here - base, BASE_LOW, 0))
        else: sys.exit("%s: unknown kind of address %d" % (section.name, kind))
    if waiting: sys.exit("%s: half an address" % section.name)

def base_table(moved):
    out = b""; pages = {}
    for m in sorted(moved): pages.setdefault(m[0] // PAGE, []).append(m)
    for page, places in pages.items():
        words = []
        for at, kind, low in places: words += [kind << 12 | at % PAGE] + [low] * (kind == BASE_HIGH)
        words += [0] * (len(words) % 2); out += struct.pack("<II%dH" % len(words), page * PAGE, 8 + 2 * len(words), *words)
    return out

def pe_file(sections, entry, base, dll, tables):
    """sections: name, address, size in memory, bytes, flags"""
    heads = body = b""; sizes = {True: 0, False: 0}
    for name, at, size, data, flags in sections:
        data = data.ljust(up(len(data), FILE_UNIT), b"\0"); sizes[name == b".text"] += len(data)
        heads += struct.pack("<8s6I2HI", name, size, at, len(data), HEADERS + len(body), 0, 0, 0, 0, flags | IN_PLACE); body += data
    end = up(sections[-1][1] + sections[-1][2], PAGE); at = {name: at for name, at, *_ in sections}
    # what every DOS header has, and the program that says it needs Windows
    dos = struct.pack("<2s13H", b"MZ", 0x90, 3, 0, 4, 0, 0xFFFF, 0, 0xB8, 0, 0, 0, 0x40, 0).ljust(60, b"\0") + struct.pack("<I", 0x80)
    dos += bytes.fromhex("0e1fba0e00b409cd21b8014ccd21") + b"This program cannot be run in DOS mode."
    coff = struct.pack("<2H3I2H", 0x166, len(sections), 0x4BC82F4F, 0, 0, 0xE0, 0x2102 if dll else 0x0103)        # MIPS. The date is always the same: so is the file
    rest = struct.pack("<H2B9I", 0x10B, 8, 0, sizes[True], sizes[False], 0, entry, at[b".text"], at[b".rdata"], base, PAGE, FILE_UNIT)
    rest += struct.pack("<6H4I2H6I", 4, 0, 0, 0, 6, 0, 0, end, HEADERS, 0, 9, 0, 1 << 16, PAGE, 1 << 20, PAGE, 0, 16)     # Windows CE 6. Stack and heap
    for i in range(16): rest += struct.pack("<II", *tables.get(i, (0, 0)))
    return (dos.ljust(0x80, b"\0") + b"PE\0\0" + coff + rest + heads).ljust(HEADERS, b"\0") + body

def link(objects, out, entry, dll=False, exports=(), order=(), map_file=None):
    numbers = {name: int(n) for n, name in (l.split() for l in Path(__file__).with_name("functions.txt").read_text().splitlines() if l and l[0] != "#")}
    read = [read_object(o) for o in objects]; sections = [s for r in read for s in r[0]]; symbols = [s for r in read for s in r[1]]; known = {}; base = 0x10000000 if dll else 0x10000
    for s in symbols:                                             # binding 1: global, 2: weak, gives way to a global one
        if not s.section or s.binding not in (1, 2): continue
        if s.name in known and s.binding == known[s.name].binding == 1: sys.exit("%s is defined twice" % s.name)
        if s.name not in known or s.binding == 1: known[s.name] = s
    windows = list(dict.fromkeys(s.name for s in symbols if s.missing and s.name in numbers and s.name not in known))
    lost = sorted({s.name for s in symbols if s.missing and s.name and s.binding != 2} - set(windows) - set(known)) + [n for n in (entry, *exports) if n not in known]
    if lost: sys.exit("Not defined: %s. A function of Windows needs a line in functions.txt." % ", ".join(lost))

    # where everything goes
    size = place(sections, order); jumps = up(len(windows) * JUMP, 32); text_at = PAGE; rdata_at = up(text_at + jumps + size["text"], PAGE); tables = {}
    constants = up(size["rdata"], 4); imports_at = rdata_at + constants; length = len(import_table(windows, numbers, 0, 0)[0]); exports_at = up(imports_at + length, 4)
    names = sorted(exports); offered = len(export_table(names, Path(out).name, 0, lambda n: 0)) if names else 0
    rdata_size = up(exports_at + offered - rdata_at, 4); data_at = up(rdata_at + rdata_size, PAGE)
    imports, slots, head = import_table(windows, numbers, imports_at, data_at)
    own = up(len(slots), 16); data_size = own + size["data"]; zero = up(data_size, 16); memory = zero + size["bss"]
    start = {"text": base + text_at + jumps, "rdata": base + rdata_at, "data": base + data_at + own, "bss": base + data_at + zero}
    for s in sections: s.at = start[s.kind] + s.offset
    jump_to = {n: base + text_at + i * JUMP for i, n in enumerate(windows)}
    for s in symbols: s.target = s.address() if s.section else known[s.name].address() if s.name in known else jump_to.get(s.name, 0) if s.missing else s.value if s.fixed else None

    # what is in it
    moved = []; text, rdata, data = bytearray(jumps + size["text"]), bytearray(rdata_size), bytearray(data_size); images = {"text": (text, base + text_at), "rdata": (rdata, base + rdata_at), "data": (data, base + data_at)}
    for i in range(len(windows)):
        slot = base + data_at + 4 * i; at = text_at + i * JUMP
        struct.pack_into("<4I", text, i * JUMP, 0x3C190000 | high(slot), 0x8F390000 | slot & 0xFFFF, 0x03200008, 0)              # lui t9 / lw t9, (t9) / jr t9 / nop
        moved += [(at, BASE_HIGH, slot & 0xFFFF), (at + 4, BASE_LOW, 0)]
    for s in sections:
        if s.kind != "bss": image, first = images[s.kind]; image[s.at - first:s.at - first + s.size] = s.data
    for s in sections:
        if s.fixes: fix(s, *images[s.kind], base, moved)
    rdata[constants:constants + len(imports)] = imports; data[:len(slots)] = slots
    if imports: tables[1] = imports_at, head; tables[12] = data_at, len(slots)
    if names: offers = export_table(names, Path(out).name, exports_at, lambda n: known[n].address() - base); rdata[exports_at - rdata_at:exports_at - rdata_at + offered] = offers; tables[0] = exports_at, offered
    parts = [(b".text", text_at, len(text), text, 0x60000020), (b".rdata", rdata_at, rdata_size, rdata, 0x40000040), (b".data", data_at, memory, data, 0xC0000040)]
    if dll: table = base_table(moved); at = up(data_at + memory, PAGE); parts.append((b".reloc", at, len(table), table, 0x42000040)); tables[5] = at, len(table)
    Path(out).write_bytes(pe_file([(n, a, z, bytes(d), f) for n, a, z, d, f in parts], known[entry].address() - base, base, dll, tables))
    if map_file:
        lines = sorted((s.address(), n) for n, s in known.items()) + [(a, "import:" + n) for n, a in jump_to.items()] + [(s.address(), s.name) for s in symbols if s.function and s.binding == 0 and s.section]
        Path(map_file).write_text("".join("%08x %s\n" % l for l in lines))
    print("%s: %d bytes, %d functions of Windows" % (out, Path(out).stat().st_size, len(windows)))

if __name__ == "__main__":
    p = argparse.ArgumentParser(); p.add_argument("objects", nargs="+"); p.add_argument("-o", required=True); p.add_argument("--entry", required=True)
    p.add_argument("--dll", action="store_true"); p.add_argument("--export", action="append", default=[]); p.add_argument("--order"); p.add_argument("--map"); a = p.parse_args()
    link(a.objects, a.o, a.entry, a.dll, a.export, Path(a.order).read_text().split() if a.order else (), a.map)
