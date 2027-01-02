"""Looks for mistakes without running anything: warnings of the compiler, Clang's static analyzer, and dead links in the documents.
   python check.py"""
import concurrent.futures, re, subprocess, sys, tempfile
from pathlib import Path
ROOT = Path(__file__).resolve().parent; sys.path.insert(0, str(ROOT / "cpauth"))
import build as b
SOURCES = ["cpsess/cplive.c", "cpsess/h264.c", "cpsess/colour.c", "cpauth/rt.c", "cplay/cplay.c"]      # the other files are part of these
def problems(source, folder):
    """What the compiler and the analyzer say about one source, or nothing"""
    dirs = [x for d in ("cpsess", "cpauth", "cpauth/sys", "cplay", "wince") for x in ("-I", ROOT / d)]
    mbed = ["-isystem", b.TLS / "include", "-isystem", b.TLS / "library", '-DMBEDTLS_CONFIG_FILE="tls_config.h"']
    clang = [b.KIT / "llvm/bin/clang.exe", *b.flags, "-Werror", *dirs, *mbed, ROOT / source]
    analyze = ["--analyze", "-Xclang", "-analyzer-output=text", "-Xclang", "-analyzer-werror", "-Xclang", "-analyzer-disable-checker=deadcode.DeadStores", "-o", Path(folder) / (Path(source).stem + ".plist")]
    for more in (["-fsyntax-only"], analyze):                         # the analyzer leaves out the warnings of the compiler
        r = subprocess.run([str(x) for x in clang + more], capture_output=True, text=True)
        if r.returncode: return "%s\n%s" % (source, r.stderr)
    return ""
def dead_links():
    """Links between our own files that lead nowhere"""
    docs = [f for p in ("*.md", "docs/*.md", "cp*/*.md", "wince/*.md") for f in ROOT.glob(p)]
    return ["%s: %s does not exist" % (f.relative_to(ROOT).as_posix(), l) for f in docs for l in re.findall(r"\]\((?!https?:|#)([^)#]+)", f.read_text(encoding="utf-8")) if not (f.parent / l).exists()]
if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as t, concurrent.futures.ThreadPoolExecutor() as p: bad = [x for x in p.map(problems, SOURCES, [t] * len(SOURCES)) if x]
    bad += dead_links()
    sys.exit("\n".join(bad) if bad else print("No mistakes found."))
