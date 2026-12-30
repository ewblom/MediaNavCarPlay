"""Builds cplay.dll on Windows.   python build.py
The steps: clang -> bitcode, Rust's linker -> MIPS object, wince/link.py -> Windows CE file."""
import subprocess, sys
from pathlib import Path
OWN = Path(__file__).resolve().parent; KIT = OWN.parent / "buildkit"; WINCE = OWN.parent / "wince"; OBJ = OWN / "build/obj"
sysroot = Path(subprocess.check_output(["rustc", "--print", "sysroot"], text=True).strip())
lld = sysroot / "lib/rustlib/x86_64-pc-windows-msvc/bin/rust-lld.exe"
flags = ("--target=mipsel-unknown-none-elf -mabi=32 -msoft-float -mno-abicalls -fno-pic -mno-gpopt -ffreestanding -fno-builtin "
         "-fshort-wchar -Os -Wall -Wextra -Wno-unused-parameter -ffunction-sections -fdata-sections -fno-stack-protector "
         "-fno-asynchronous-unwind-tables -fno-unwind-tables -march=mips2").split()
backend = ["-mllvm", "-mno-check-zero-division", "-mllvm", "-mips-ssection-threshold=0", "-mllvm", "-mgpopt=0"]
run = lambda *a: subprocess.run([str(x) for x in a], check=True)
OBJ.mkdir(parents=True, exist_ok=True)

EXPORTS = [y for x in "Init Deinit Open Close Read Write Seek IOControl PowerUp PowerDown".split() for y in ("--export", "CPL_" + x)]
for src, name, defs, link in (("cplay.c", "cplay.dll", [], ["--dll", "--entry", "DllEntry", *EXPORTS]),
                              ):
    k = OBJ / name.split(".")[0]; bc, o = k.with_suffix(".bc"), k.with_suffix(".o")
    run(KIT / "llvm/bin/clang.exe", *flags, *defs, "-I", WINCE, "-I", OWN, "-I", OBJ, "-emit-llvm", "-c", OWN / src, "-o", bc)
    run(lld, "-flavor", "gnu", "-m", "elf32ltsmip", "-r", "--lto-O2", *backend, bc, "-o", o)
    run(sys.executable, "-I", WINCE / "link.py", "-o", OWN / "build" / name, *link, "--map", k.with_suffix(".map"), o)
    bc.unlink()
