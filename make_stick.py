"""Makes a USB stick for the head unit, or the zip that others can unpack on theirs. Builds the programs when needed.
   python make_stick.py D:       puts CarPlay on the stick in drive D:
   python make_stick.py zip      makes MediaNavCarPlay.zip"""
import subprocess, sys, zipfile
from pathlib import Path
ROOT = Path(__file__).resolve().parent; ZIP = ROOT / "MediaNavCarPlay.zip"
START = "ULC2_recovery.exe"                                       # the unit starts a program with this name by itself, see docs/HOW_IT_WORKS.md
DRIVER, PROGRAM = ROOT / "cplay/build/cplay.dll", ROOT / "cpsess/build/cplive.exe"
README = """MediaNavCarPlay: wired CarPlay for the Media Nav Evolution. Tried with software version 7.0.5.
Experimental and at your own risk. Install and try it only while parked.

1. Unpack this zip on a USB stick (FAT32 or exFAT). ULC2_recovery.exe has to be in the main folder, not in a folder of its own.
2. Plug the stick into the head unit while its menu is on, and tap Install in the window that appears.
   The first time it makes private keys for your unit. That can take a few minutes.
3. Take out the stick and switch the car off. Wait until the screen of the unit is dark, then start the car.
4. Plug in your iPhone.

The same window has Uninstall, which deletes everything again. On a software version that nobody tried yet it asks
first, and on a unit with other hardware it changes nothing.

Source, explanation and licences: https://github.com/ewblom/MediaNavCarPlay
"""
def build():
    for out, script, dirs in ((DRIVER, "cplay/build.py", ["cplay", "wince"]), (PROGRAM, "cpsess/build.py", ["cpsess", "cpauth", "cplay", "wince"])):
        if out.exists() and out.stat().st_mtime > max(f.stat().st_mtime for d in dirs for f in (ROOT / d).iterdir() if f.suffix in (".c", ".h", ".S", ".py", ".txt")): continue
        print("Building", out.name, "...", flush=True)
        r = subprocess.run([sys.executable, ROOT / script], capture_output=True, text=True)
        if r.returncode: sys.exit("Building failed:\n" + r.stderr[-3000:])
def problem(drive):
    """Why this is not a drive to write to, or None"""
    import ctypes
    k = ctypes.windll.kernel32; name = ctypes.create_unicode_buffer(32)
    if k.GetDriveTypeW(drive) != 2: return "%s is not a USB stick." % drive                                                # 2: removable
    if not k.GetVolumeInformationW(drive, None, 0, None, None, None, name, 32): return "%s cannot be read." % drive
    if name.value not in ("FAT", "FAT32", "exFAT"): return "The head unit cannot read %s. Format the stick as FAT32 first; that erases it." % name.value
def programs(): return {"carplay/cplay.dll": DRIVER.read_bytes(), START: PROGRAM.read_bytes()}
def fill(stick):
    """Puts the programs on the stick and reads them back. Everything else on it stays"""
    if (stick / START).exists() and not (stick / "carplay/cplay.dll").exists(): sys.exit("%s on the stick belongs to another tool. Nothing was changed." % START)
    (stick / "carplay").mkdir(exist_ok=True)
    for name, data in programs().items():
        (stick / name).write_bytes(data)
        if (stick / name).read_bytes() != data: sys.exit("%s was not written well. Try another stick." % name)
def pack(to):
    """The programs, with what their licences ask for. The same programs always give the same zip"""
    text = lambda f: (ROOT / f).read_text(encoding="utf-8").encode()
    files = {**programs(), "README.txt": README.replace("\n", "\r\n").encode(), "licences/LICENSE.txt": text("LICENSE"), "licences/THIRD_PARTY_NOTICES.md": text("THIRD_PARTY_NOTICES.md")}
    with zipfile.ZipFile(to, "w") as z:
        for name, data in files.items(): z.writestr(zipfile.ZipInfo(name, (2026, 1, 1, 0, 0, 0)), data, zipfile.ZIP_DEFLATED)
if __name__ == "__main__":
    if sys.argv[1:] == ["zip"]: build(); pack(ZIP); print("Made", ZIP.name); sys.exit()
    if len(sys.argv) != 2 or len(sys.argv[1].rstrip(":\\/")) != 1: sys.exit(__doc__)
    drive = sys.argv[1][0].upper() + ":\\"; bad = problem(drive)
    if bad: sys.exit(bad)
    build(); fill(Path(drive)); print("The stick is ready. Eject it, plug it into the head unit while its menu is on, and choose Install.")
