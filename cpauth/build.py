"""The build steps for programs of the head unit, used by cpsess/build.py.
Same steps as cplay/build.py. Mbed TLS (Apache 2.0) comes from buildkit/mbedtls with tls_config.h.
One line differs: pairing certificates of iPhones have an empty issuer, which its parser refuses although it accepts an empty subject."""
import concurrent.futures, os, subprocess, sys
from pathlib import Path
OWN = Path(__file__).resolve().parent; KIT = OWN.parent / "buildkit"; TLS = KIT / "mbedtls"; WINCE = OWN.parent / "wince"; CPSESS = OWN.parent / "cpsess"
OUT = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else OWN / "build"; OBJ = OUT / "obj"
sysroot = Path(subprocess.check_output(["rustc", "--print", "sysroot"], text=True).strip())
lld = sysroot / "lib/rustlib/x86_64-pc-windows-msvc/bin/rust-lld.exe"
flags = ("--target=mipsel-unknown-none-elf -mabi=32 -msoft-float -mno-abicalls -fno-pic -mno-gpopt -ffreestanding -fno-builtin "
         "-fshort-wchar -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -ffunction-sections -fdata-sections -fno-stack-protector "
         "-fno-asynchronous-unwind-tables -fno-unwind-tables -march=mips2").split()
backend = ["-mllvm", "-mno-check-zero-division", "-mllvm", "-mips-ssection-threshold=0", "-mllvm", "-mgpopt=0"]
LIB = """aes asn1parse asn1write base64 bignum bignum_core bignum_mod bignum_mod_raw block_cipher cipher cipher_wrap constant_time ctr_drbg ecdh ecp
 ecp_curves gcm md memory_buffer_alloc oid pem pk pk_ecc pk_wrap pkparse pkwrite platform platform_util rsa rsa_alt_helpers sha1 sha256 sha512
 ssl_ciphersuites ssl_client ssl_msg ssl_tls ssl_tls12_client x509 x509_create x509_crt x509write x509write_crt""".split()
def cc(job):
    src, opt, inc = job; bc = OBJ / (src.stem + ".bc")
    # the two that decrypt every byte of picture and sound: with builtins a memcpy of 4 bytes is two instructions, not a call
    own = [f for f in flags if f not in ("-ffreestanding", "-fno-builtin")] if src.stem in ("chacha20", "poly1305") else flags
    subprocess.run([str(x) for x in (KIT / "llvm/bin/clang.exe", *own, opt, *inc, "-emit-llvm", "-c", src, "-o", bc)], check=True); return bc
# The options with which the video decoder is fastest on this processor: use the slots after loads and jumps, and jump instead of a call at the end
DECODER = ["-O3", "-funroll-loops", "-fno-vectorize", "-fno-slp-vectorize", "-fno-strict-aliasing", "-fbuiltin"]
SLOTS = [x for o in ("-disable-mips-df-forward-search=0", "-disable-mips-df-succbb-search=0", "-mips-tail-calls=1", "-post-RA-scheduler", "-enable-misched")
         for x in ("-mllvm", o)]
# Its functions in the order in which they run: first those that read, then those that draw. Neighbours do not push each other out of the cache
ORDER = """h264_yes even h264_refilled slice_blocks skipped_read inter_read part_read vector_choose difference cbp_read chip_values_read chip_light_read chip_colour_read chip_parts_put values_all sides_set edges_set
 intra_kind modes_read light_dc_read h264_two_bytes ends batch_make inter_make part copy_new sideways_new copy_mix downwards_mix downwards_new middle
 two_clipped colour_part colour_down colour_across light_add add_4 add_dc add_8_all colour_add four_clipped block_clipped copy_16 copy_8 tile_store blocks_same copy_wide intra_make
 predict_large predict_small add_large smooth_row light_left light_up colour_left colour_up strong_left strong_up strong_colour memset add_8_few
 sideways_mix slanted patch"""
def decoder_objects(more=()):
    """The video decoder and the colours. This clang has no code generator for MIPS, only the linker has. So the part in assembler travels as text
    inside a C file, and the linker translates it."""
    base = [f for f in flags if f != "-march=mips2"] + ["-march=mips32", "-I", WINCE]; out = []
    lines = [l.split("#")[0].rstrip() for l in (CPSESS / "values_mips.S").read_text(encoding="utf-8").splitlines()]
    wrap = OBJ / "values_mips.c"; wrap.write_text("__asm__(\n%s);\n" % "\n".join('"%s\\n"' % l.replace("\\", "\\\\").replace('"', '\\"') for l in
                                                  [".set push", ".set mips32", *lines, ".set pop", ".text"]), encoding="utf-8")
    for src, opt, late in ((wrap, ["-O2"], []), (CPSESS / "h264.c", [*DECODER, *more], SLOTS), (CPSESS / "colour.c", ["-O2"], [])):
        bc = OBJ / (src.stem + ".bc"); o = OBJ / (src.stem + ".o")
        subprocess.run([str(x) for x in (KIT / "llvm/bin/clang.exe", *base, *opt, "-emit-llvm", "-c", src, "-o", bc)], check=True)
        subprocess.run([str(x) for x in (lld, "-flavor", "gnu", "-m", "elf32ltsmip", "-r", "--lto-O2", *backend, *late, bc, "-o", o)], check=True); bc.unlink(); out.append(o)
    order = OBJ / "h264.order"; order.write_text(ORDER); return [*out, "--order", order]
def build(name, own_dir, more=(), decoder=False):
    """name.c in own_dir, with tls_config.h from there; more: further modules of Mbed TLS; decoder: with the video decoder."""
    opt = "-O2"
    OBJ.mkdir(parents=True, exist_ok=True)
    inc = ["-I", OWN / "sys", "-I", TLS / "include", "-I", TLS / "library", '-DMBEDTLS_CONFIG_FILE="%s"' % (own_dir / "tls_config.h").as_posix()]
    own = ["-I", own_dir, "-I", CPSESS, "-I", OWN, "-I", OWN.parent / "cplay", "-I", WINCE, *inc]
    src = (TLS / "library/x509_crt.c").read_text(encoding="utf-8"); old = "if ((ret = mbedtls_x509_get_name(&p, p + len, &crt->issuer)) != 0)"; assert src.count(old) == 1
    fixed = OBJ / "x509_crt.c"; fixed.write_text(src.replace(old, old.replace("if ((ret", "if (len && (ret")), encoding="utf-8")
    jobs = [(fixed if n == "x509_crt" else TLS / "library" / (n + ".c"), "-O2", inc) for n in LIB + list(more)] + [(OWN / "rt.c", "-O2", inc), (own_dir / (name + ".c"), opt, own)]
    with concurrent.futures.ThreadPoolExecutor(max(2, (os.cpu_count() or 4) // 2)) as p: bcs = list(p.map(cc, jobs))
    o = OBJ / (name + ".o")
    subprocess.run([str(x) for x in (lld, "-flavor", "gnu", "-m", "elf32ltsmip", "-r", "--gc-sections", "-u", "entry", "--lto-O2", *backend, *bcs, "-o", o)], check=True)
    extra = decoder_objects() if decoder else []
    subprocess.run([str(x) for x in (sys.executable, "-I", WINCE / "link.py", "-o", OUT / (name + ".exe"), "--entry", "entry", "--map", OBJ / (name + ".map"), o, *extra)], check=True)
    for b in bcs: b.unlink()
