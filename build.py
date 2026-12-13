#!/usr/bin/env python3
"""Build the RAM application with a MIPS little-endian GCC cross toolchain.

  python build.py --version v4 --demo        the v4 demo -> build/v4/app.bin
  python build.py --version v3               the small examples/app.c -> build/v3/app.bin

tools/aliapp_release.py then packages app.bin as the flash image, the USB
upgrade file, the UART payload and the UART ZIP.

The sources are in src/ (README.md: Layout): src/core/ (start-up, link.ld,
main loop and command line), src/drivers/, src/usb/, src/fs/, src/net/,
src/browser/, src/media/, src/emulators/ (with src/emulators/common/: CPU
and sound cores the players share); BearSSL in third_party/bearssl.
Every one of those folders is on the include path, so a file includes any
header by its name alone."""
import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

HERE = Path(__file__).resolve().parent
ROOT = HERE


def find_prefix(explicit=None):
    if explicit:
        return explicit.replace("\\", "/")
    if os.environ.get("MIPS_CROSS_COMPILE"):
        return os.environ["MIPS_CROSS_COMPILE"].replace("\\", "/")
    for prefix in ("mipsel-none-elf-", "mipsel-linux-gnu-", "mipsel-unknown-elf-"):
        compiler = shutil.which(prefix + "gcc")
        if compiler:
            p = compiler[:-7] if compiler.lower().endswith("gcc.exe") else compiler[:-3]
            return p.replace("\\", "/")
    raise SystemExit("MIPS GCC not found. Set MIPS_CROSS_COMPILE or pass --cross-prefix /path/bin/mipsel-none-elf-")


DEFAULT_LOAD_ADDRESS = 0x80000200
# the source folders, all of them on the include path (and src/net/, with web.html and tls_anchors.bin, on the
# assembler's for .incbin)
SOURCE_DIRS = ("src/core", "src/drivers", "src/usb", "src/fs", "src/net", "src/browser", "src/media",
               "src/emulators", "src/emulators/common")
# the v4 demo's sources under src/, in link order (the order decides the program's layout: keep it)
DEMO_SOURCES = tuple("src/" + s for s in (
    "core/main.c", "core/time.c", "core/uart.c", "core/gfx.c", "drivers/panel.c", "drivers/ir.c",
    "usb/usb.c", "usb/kbd.c", "core/dog.c", "fs/disk.c", "usb/mouse.c", "core/console.c", "usb/serial.c",
    "net/eth.c", "net/tcp.c", "net/net.c", "fs/explorer.c", "net/ftp.c", "net/smb.c", "emulators/nes.c",
    "emulators/gb.c", "emulators/play.c", "media/image.c", "media/view.c", "net/http.c", "net/web.S",
    "drivers/rf.c", "drivers/snd.c", "emulators/common/z80.c", "emulators/sms.c", "emulators/zx.c",
    "emulators/a26.c", "emulators/c64.c", "emulators/amiga.c", "emulators/dos.c", "media/av.c",
    "media/avc.c", "media/mp2.c", "emulators/md.c", "fs/zip.c", "net/tls.c", "net/tls_anchors.S",
    "net/ssdp.c", "media/jpeghw.c", "emulators/pce.c", "emulators/col.c", "emulators/msx.c",
    "emulators/ws.c", "emulators/snes.c", "emulators/neo.c", "emulators/gba.c", "emulators/a78.c",
    "emulators/lnx.c", "emulators/vec.c", "emulators/o2.c", "emulators/intv.c", "emulators/ngp.c",
    "emulators/psx.c", "emulators/cps.c", "emulators/st.c", "emulators/s16.c", "emulators/a8.c",
    "emulators/sv.c", "emulators/chip8.c", "emulators/channelf.c", "emulators/pokemini.c",
    "emulators/cpc.c", "emulators/vic20.c", "emulators/apple2.c", "emulators/coco.c", "emulators/cvm5.c",
    "emulators/z80con.c", "emulators/arcadia.c", "emulators/scv.c", "emulators/vb.c", "emulators/segacd.c",
    "emulators/bbc.c", "emulators/ti99.c", "emulators/oric.c", "emulators/ted81.c", "emulators/jp8bit.c",
    "emulators/s32x.c", "emulators/cd32.c", "emulators/arcade.c", "emulators/x68k.c",
    "emulators/threedo.c", "emulators/pc98.c", "emulators/konami.c", "emulators/williams.c",
    "emulators/irem.c", "emulators/taito.c", "emulators/pico8.c", "emulators/jaguar.c", "emulators/pcfx.c",
    "emulators/n64.c", "browser/web_fetch.c", "browser/html_dom.c", "browser/css_layout.c",
    "browser/js_engine.c", "browser/browser.c", "core/prof.c", "browser/web_font.c",
    "browser/svg_render.c", "net/netstream.c", "media/aac.c"))
BEARSSL = HERE / "third_party" / "bearssl"     # BearSSL 0.6's files a TLS client needs (its README.txt)
PVAAC = HERE / "third_party" / "pvaac"         # PacketVideo's AAC decoder for the video player's sound (README.txt)
# the decoder's own settings: plain AAC (no AAC_PLUS), its C++-style `__inline` helpers as C's static inline,
# its `bool` from stdbool.h (C23 has it built in, older GCCs' C17 not), its export macros empty
PVAAC_DEFINES = ["-include", "stdbool.h", "-D__inline=static inline", "-DOSCL_IMPORT_REF=", "-DOSCL_EXPORT_REF=",
                 "-DOSCL_UNUSED_ARG(x)=(void)(x)"]
# flags of single files after the common ones: the PlayStation player, whose rasterizer and GTE are the box's
# busiest code, for the S3811's own CPU (a MIPS 24KEc: MIPS32 release 2's ext / ins / seb / seh, and the 24K's
# pipeline for scheduling; its recompiler emits release-2 code already)
FILE_FLAGS = {"src/emulators/psx.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/emulators/dos.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/emulators/x68k.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/emulators/threedo.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/emulators/pc98.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/emulators/konami.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/emulators/williams.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/emulators/irem.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/emulators/taito.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/emulators/jaguar.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/emulators/pcfx.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/emulators/n64.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/core/gfx.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/media/image.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/fs/zip.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/net/tls.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/browser/web_fetch.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/browser/html_dom.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/browser/svg_render.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/browser/css_layout.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/browser/js_engine.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/browser/web_font.c": ["-march=mips32r2", "-mtune=24kc"],
              "src/browser/browser.c": ["-march=mips32r2", "-mtune=24kc"],
              # (the decoder's API header as a system header: its macros and type names, none of our warnings)
              "src/media/aac.c": ["-isystem", str(PVAAC / "src"), "-isystem", str(PVAAC / "shim"),
                                  "-DOSCL_IMPORT_REF=", "-DOSCL_EXPORT_REF="]}


def _tree_digest(paths):
    h = hashlib.sha256()
    for p in paths:
        h.update(str(p.name).encode("utf-8") + b"\0")
        h.update(p.read_bytes() + b"\0")
    return h.hexdigest()


def build_bearssl(prefix, arch_flags, output):
    """BearSSL's sources (bearssl/src/**/*.c, in name order) compiled into OUTPUT/bearssl/libbearssl.a
    (deterministic: the same files give the same bytes); its path."""
    objects = output / "bearssl"
    objects.mkdir(parents=True, exist_ok=True)
    sources = sorted(BEARSSL.glob("src/**/*.c"), key=lambda p: p.relative_to(BEARSSL).as_posix())
    headers = sorted([*BEARSSL.glob("inc/*.h"), *BEARSSL.glob("src/*.h"), *BEARSSL.glob("shim/*.h")],
                     key=lambda p: p.relative_to(BEARSSL).as_posix())
    bssl_arch = [f for f in arch_flags if not f.startswith("-march=")]
    flags = [*bssl_arch, "-march=mips32r2", "-mtune=24kc", "-w",
             "-DBR_USE_URANDOM=0", "-DBR_USE_WIN32_RAND=0", "-DBR_USE_UNIX_TIME=0",
             "-DBR_USE_WIN32_TIME=0", "-DBR_RDRAND=0", "-DBR_64=0", "-DBR_LOMUL=0",
             "-I" + str(BEARSSL / "shim"), "-I" + str(BEARSSL / "inc"), "-I" + str(BEARSSL / "src")]
    library = objects / "libbearssl.a"
    stamp = objects / "bearssl.stamp"
    want_stamp = hashlib.sha256((prefix + "\0" + "\0".join(flags) + "\0" +
                                 _tree_digest([*sources, *headers])).encode("utf-8")).hexdigest()
    if library.exists() and stamp.exists() and stamp.read_text(encoding="utf-8").strip() == want_stamp:
        return library

    def compile_one(src):
        obj = objects / (src.stem + ".o")
        subprocess.run([prefix + "gcc", *flags, "-c", str(src), "-o", str(obj)], check=True, cwd=objects)
        return src.stem + ".o"

    workers = min(8, max(2, os.cpu_count() or 4))
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
        names = list(pool.map(compile_one, sources))
    if library.exists():
        library.unlink()
    subprocess.run([prefix + "ar", "rcsD", str(library), *names], check=True, cwd=objects)
    stamp.write_text(want_stamp + "\n", encoding="utf-8")
    return library


def build_pvaac(prefix, arch_flags, output):
    """The AAC decoder's sources (pvaac/src/*.c, in name order) compiled into OUTPUT/pvaac/libpvaac.a (for the
    S3811's MIPS32 release 2, -O2: it decodes while pictures are due); its path."""
    objects = output / "pvaac"
    objects.mkdir(parents=True, exist_ok=True)
    sources = sorted(PVAAC.glob("src/*.c"), key=lambda p: p.name)
    headers = sorted([*PVAAC.glob("src/*.h"), *PVAAC.glob("shim/*.h")], key=lambda p: p.relative_to(PVAAC).as_posix())
    aac_arch = [f for f in arch_flags if not f.startswith("-march=") and f != "-Os"]
    flags = [*aac_arch, "-march=mips32r2", "-mtune=24kc", "-O2", "-w", *PVAAC_DEFINES,
             "-I" + str(PVAAC / "shim"), "-I" + str(PVAAC / "src")]
    library = objects / "libpvaac.a"
    stamp = objects / "pvaac.stamp"
    want_stamp = hashlib.sha256((prefix + "\0" + "\0".join(flags) + "\0" +
                                 _tree_digest([*sources, *headers])).encode("utf-8")).hexdigest()
    if library.exists() and stamp.exists() and stamp.read_text(encoding="utf-8").strip() == want_stamp:
        return library

    def compile_one(src):
        obj = objects / (src.stem + ".o")
        subprocess.run([prefix + "gcc", *flags, "-c", str(src), "-o", str(obj)], check=True, cwd=objects)
        return src.stem + ".o"

    workers = min(8, max(2, os.cpu_count() or 4))
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
        names = list(pool.map(compile_one, sources))
    if library.exists():
        library.unlink()
    subprocess.run([prefix + "ar", "rcsD", str(library), *names], check=True, cwd=objects)
    stamp.write_text(want_stamp + "\n", encoding="utf-8")
    return library


def build(output, version="v1", cross_prefix=None, *, sources=("examples/app.c",),
          load_address=DEFAULT_LOAD_ADDRESS, defines=None, start="src/core/start.S", disasm=True):
    """Compile `start` (src/core/start.S) + `sources` (paths from this folder) into
    OUTPUT/app.bin, linked to run at `load_address` (the main code chunk's
    load and entry address; src/core/link.ld's own is 0x80000200).  `defines`:
    {name: value} for -D."""
    if not re.fullmatch(r"[A-Za-z0-9_.-]+", version):
        raise ValueError("version must contain only letters, digits, dot, underscore or dash")
    if load_address & 3 or not 0x80000000 <= load_address < 0xA0000000:
        raise ValueError(f"load address {load_address:#x} must be a word-aligned KSEG0 address")
    prefix = find_prefix(cross_prefix)
    output = Path(output).resolve()
    output.mkdir(parents=True, exist_ok=True)
    elf, binary = output / "app.elf", output / "app.bin"
    linker_script = HERE / "src" / "core" / "link.ld"
    if load_address != DEFAULT_LOAD_ADDRESS:
        # the same script with the RAM region (and so _start) moved
        text = linker_script.read_text(encoding="utf-8")
        moved = text.replace("ORIGIN = 0x80000200, LENGTH = 0x007ffe00",
                             f"ORIGIN = {load_address:#010x}, LENGTH = 0x007ffe00")
        if moved == text:
            raise RuntimeError("link.ld no longer has the expected MEMORY line")
        linker_script = output / "link.ld"
        linker_script.write_text(moved, encoding="utf-8")
    arch_flags = ["-EL", "-march=mips32", "-mabi=32", "-msoft-float", "-mno-mips16",
                  "-mno-abicalls", "-fno-pic", "-fno-pie", "-G0", "-Os", "-ffreestanding",
                  "-fno-builtin", "-fno-stack-protector", "-fno-unwind-tables",
                  "-fno-asynchronous-unwind-tables"]
    flags = [*arch_flags, "-nostdlib", "-nostartfiles",
             # Linux cross GCC may default to PIE even with -fno-pie on the
             # compile step. The bootloader supplies no dynamic ELF loader.
             "-static", "-no-pie",
             "-Wall", "-Wextra", "-Werror", f'-DAPP_VERSION="{version}"',
             # src/net/web.S's and src/net/tls_anchors.S's .incbin find their files in src/net/
             "-Wa,-I" + str(HERE / "src" / "net"),
             *("-I" + str(HERE / d) for d in SOURCE_DIRS)]
    libraries = []
    if "src/net/tls.c" in sources:              # (wget's https://: BearSSL, its headers for tls.c)
        libraries.append(str(build_bearssl(prefix, arch_flags, output)))
        flags += ["-I" + str(BEARSSL / "shim"), "-I" + str(BEARSSL / "inc")]
    if "src/media/aac.c" in sources:            # (the video player's AAC sound)
        libraries.append(str(build_pvaac(prefix, arch_flags, output)))
    for name, value in (defines or {}).items():
        if not re.fullmatch(r"[A-Z_][A-Z0-9_]*", name):
            raise ValueError(f"invalid define name {name!r}")
        flags.append(f"-D{name}" if value is None else f"-D{name}={value}")
    all_sources = [start, *sources]
    obj_dir = output / "objs"
    obj_dir.mkdir(parents=True, exist_ok=True)
    search_dirs = tuple(HERE / d for d in SOURCE_DIRS)
    shared_deps = sorted((p for d in search_dirs for pattern in ("*.h", "*.inc", "*.html", "*.bin")
                          for p in d.glob(pattern)), key=lambda p: p.relative_to(HERE).as_posix())
    asm_deps_hash = _tree_digest(shared_deps)
    inc_re = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.MULTILINE)

    def unit_deps_digest(src_path: Path) -> str:
        if src_path.suffix.lower() != ".c":
            return asm_deps_hash
        seen = {}
        stack = [src_path]
        while stack:
            cur = stack.pop()
            try:
                txt = cur.read_text(encoding="utf-8", errors="ignore")
            except OSError:
                continue
            for inc in inc_re.findall(txt):
                for base in (cur.parent, *search_dirs):
                    cand = (base / inc).resolve()
                    if cand.is_file() and cand not in seen:
                        seen[cand] = True
                        stack.append(cand)
                        break
        ordered = sorted(seen.keys(), key=lambda p: p.as_posix())
        return _tree_digest(ordered)

    def compile_unit(item):
        idx, rel = item
        src_path = HERE / rel
        obj_path = obj_dir / f"{idx:03d}_{src_path.stem}.o"
        stamp_path = obj_dir / f"{idx:03d}_{src_path.stem}.stamp"
        extra = FILE_FLAGS.get(rel, ())
        has_march = any(e.startswith("-march=") for e in extra)
        has_opt = any(e.startswith("-O") for e in extra)
        unit_flags = [f for f in flags if not ((f.startswith("-march=") and has_march) or (f == "-Os" and has_opt))]
        unit_flags += extra
        u_deps = unit_deps_digest(src_path)
        unit_key = hashlib.sha256((prefix + "\0" + "\0".join(unit_flags) + "\0" + u_deps + "\0" +
                                   rel + "\0").encode("utf-8") + src_path.read_bytes()).hexdigest()
        if obj_path.exists() and stamp_path.exists() and stamp_path.read_text(encoding="utf-8").strip() == unit_key:
            return str(obj_path)
        print(f"  [cc] {rel}", flush=True)
        stamp_path.unlink(missing_ok=True)
        done = subprocess.run([prefix + "gcc", *unit_flags, "-c", str(src_path), "-o", str(obj_path)])
        if done.returncode:
            obj_path.unlink(missing_ok=True)
            return None
        stamp_path.write_text(unit_key + "\n", encoding="utf-8")
        return str(obj_path)

    # every file is compiled even when one fails, so that one run lists all of a new compiler's complaints
    workers = min(8, max(2, os.cpu_count() or 4))
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
        obj_files = list(pool.map(compile_unit, enumerate(all_sources)))
    failed = [rel for rel, obj in zip(all_sources, obj_files) if obj is None]
    if failed:
        raise SystemExit(f"{len(failed)} file(s) did not compile: {', '.join(failed)}")

    command = [prefix + "gcc", *flags, *obj_files, *libraries,
               "-Wl,--build-id=none", "-Wl,-T," + str(linker_script),
               "-Wl,-Map," + str(output / "app.map"), "-o", str(elf)]
    subprocess.run(command, check=True)
    subprocess.run([prefix + "objcopy", "-O", "binary", str(elf), str(binary)], check=True)
    if disasm:
        disassembly = subprocess.check_output([prefix + "objdump", "-d", str(elf)], text=True)
        (output / "app.disasm").write_text(disassembly, encoding="utf-8")
    compiler_version = subprocess.check_output([prefix + "gcc", "--version"], text=True).splitlines()[0]
    manifest = {"version": version, "load_address": f"{load_address:#010x}",
                "entry_address": f"{load_address:#010x}", "sources": list(sources),
                "defines": defines or {},
                "binary_size": binary.stat().st_size, "compiler": compiler_version,
                "command": command}
    (output / "build.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"Built {binary} ({binary.stat().st_size} bytes), entry {load_address:#010x}, {version}")
    return binary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cross-prefix", help="compiler prefix, including the final dash")
    parser.add_argument("--version", default="v1")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--demo", action="store_true",
                        help="build the v4 demo (DEMO_SOURCES) instead of the small examples/app.c")
    parser.add_argument("--no-disasm", action="store_true",
                        help="skip writing app.disasm for faster iterative builds")
    args = parser.parse_args()
    build(args.output or ROOT / "build" / args.version, args.version, args.cross_prefix,
          sources=DEMO_SOURCES if args.demo else ("examples/app.c",), disasm=not args.no_disasm)


if __name__ == "__main__":
    main()
