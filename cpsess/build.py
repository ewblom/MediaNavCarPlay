"""Builds cplive.exe for the head unit on Windows.   python build.py [output folder]
The steps are in cpauth/build.py."""
import sys
from pathlib import Path
OWN = Path(__file__).resolve().parent; out = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else OWN / "build"; src = OWN
sys.path.insert(0, str(OWN.parent / "cpauth")); sys.argv = [sys.argv[0], str(out)]
import build as b                                          # the one of cpauth: it stands first in the path when this file runs as __main__
assert Path(b.__file__).parent.name == "cpauth"
NAMES = {"cplive": src}; DECODER = ["cplive"]
def one(name, own):
    """Each program in a process and a folder of its own, so that they can be built side by side"""
    top = b.OBJ; b.OBJ = top / name; b.build(name, own, ["chacha20", "poly1305", "chachapoly", "hkdf"], name in DECODER); (b.OBJ / (name + ".map")).replace(top / (name + ".map")); b.OBJ = top  # one process may build several
if __name__ == "__main__":
    import concurrent.futures
    with concurrent.futures.ProcessPoolExecutor(3) as p: list(p.map(one, NAMES, NAMES.values()))      # the folder travels along: the helpers do not see our second argument
