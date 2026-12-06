#!/usr/bin/env python3
"""Build the RAM application with a MIPS little-endian GCC cross toolchain.

  python build.py --version v4 --demo        the v4 demo -> build/v4/app.bin
  python build.py --version v3               the small app.c -> build/v3/app.bin

tools/aliapp_release.py then packages app.bin as the flash image, the USB
upgrade file, the UART payload and the UART ZIP."""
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
# the v4 demo (demo/: command line, TV picture, front panel, remote, USB port)
DEMO_SOURCES = ("demo/main.c", "demo/time.c", "demo/uart.c", "demo/gfx.c",
                "demo/panel.c", "demo/ir.c", "demo/usb.c", "demo/kbd.c", "demo/dog.c", "demo/disk.c",
                "demo/mouse.c", "demo/console.c", "demo/serial.c", "demo/eth.c",
                "demo/tcp.c", "demo/net.c", "demo/explorer.c", "demo/ftp.c", "demo/smb.c", "demo/nes.c", "demo/gb.c",
                "demo/play.c",
                "demo/image.c", "demo/view.c", "demo/http.c", "demo/web.S", "demo/rf.c", "demo/snd.c",
                "demo/z80.c", "demo/sms.c", "demo/zx.c", "demo/a26.c", "demo/c64.c", "demo/amiga.c", "demo/dos.c",
                "demo/av.c", "demo/avc.c", "demo/mp2.c", "demo/md.c", "demo/zip.c", "demo/tls.c",
                "demo/tls_anchors.S", "demo/ssdp.c", "demo/jpeghw.c", "demo/pce.c", "demo/col.c", "demo/msx.c",
                "demo/ws.c", "demo/snes.c", "demo/neo.c", "demo/gba.c", "demo/a78.c", "demo/lnx.c", "demo/vec.c",
                "demo/o2.c", "demo/intv.c", "demo/ngp.c", "demo/psx.c", "demo/cps.c", "demo/st.c", "demo/s16.c",
                "demo/a8.c", "demo/sv.c", "demo/chip8.c", "demo/channelf.c", "demo/pokemini.c",
                "demo/cpc.c", "demo/vic20.c", "demo/apple2.c", "demo/coco.c", "demo/cvm5.c",
                "demo/z80con.c", "demo/arcadia.c", "demo/scv.c", "demo/vb.c", "demo/segacd.c",
                "demo/bbc.c", "demo/ti99.c", "demo/oric.c", "demo/ted81.c", "demo/jp8bit.c",
                "demo/s32x.c", "demo/cd32.c", "demo/arcade.c", "demo/x68k.c", "demo/threedo.c", "demo/pc98.c",
                "demo/konami.c", "demo/williams.c", "demo/irem.c", "demo/taito.c", "demo/pico8.c",
                "demo/jaguar.c", "demo/pcfx.c", "demo/n64.c",
                "demo/web_fetch.c", "demo/html_dom.c", "demo/css_layout.c", "demo/js_engine.c", "demo/browser.c",
                "demo/prof.c", "demo/web_font.c", "demo/svg_render.c")
BEARSSL = HERE / "bearssl"                      # BearSSL 0.6's files a TLS client needs (bearssl/README.txt)
# flags of single files after the common ones: the PlayStation player, whose rasterizer and GTE are the box's
# busiest code, for the S3811's own CPU (a MIPS 24KEc: MIPS32 release 2's ext / ins / seb / seh, and the 24K's
# pipeline for scheduling; its recompiler emits release-2 code already)
FILE_FLAGS = {"demo/psx.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/dos.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/x68k.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/threedo.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/pc98.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/konami.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/williams.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/irem.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/taito.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/jaguar.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/pcfx.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/n64.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/gfx.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/image.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/zip.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/tls.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/web_fetch.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/html_dom.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/svg_render.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/css_layout.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/js_engine.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/web_font.c": ["-march=mips32r2", "-mtune=24kc"],
              "demo/browser.c": ["-march=mips32r2", "-mtune=24kc"]}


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


def build(output, version="v1", cross_prefix=None, *, sources=("app.c",),
          load_address=DEFAULT_LOAD_ADDRESS, defines=None, start="start.S", disasm=True):
    """Compile `start` (start.S; the flash survey's test application uses the
    self-relocating survey_start.S) + `sources` (files in this folder) into
    OUTPUT/app.bin, linked to run at `load_address` (the main code chunk's
    load and entry address; link.ld's own is 0x80000200).  `defines`:
    {name: value} for -D."""
    if not re.fullmatch(r"[A-Za-z0-9_.-]+", version):
        raise ValueError("version must contain only letters, digits, dot, underscore or dash")
    if load_address & 3 or not 0x80000000 <= load_address < 0xA0000000:
        raise ValueError(f"load address {load_address:#x} must be a word-aligned KSEG0 address")
    prefix = find_prefix(cross_prefix)
    output = Path(output).resolve()
    output.mkdir(parents=True, exist_ok=True)
    elf, binary = output / "app.elf", output / "app.bin"
    linker_script = HERE / "link.ld"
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
             # web.S's and tls_anchors.S's .incbin find their files in the demo's folder
             "-Wa,-I" + str(HERE / "demo")]
    libraries = []
    if "demo/tls.c" in sources:                 # (wget's https://: BearSSL, its headers for tls.c)
        libraries.append(str(build_bearssl(prefix, arch_flags, output)))
        flags += ["-I" + str(BEARSSL / "shim"), "-I" + str(BEARSSL / "inc")]
    for name, value in (defines or {}).items():
        if not re.fullmatch(r"[A-Z_][A-Z0-9_]*", name):
            raise ValueError(f"invalid define name {name!r}")
        flags.append(f"-D{name}" if value is None else f"-D{name}={value}")
    all_sources = [start, *sources]
    obj_dir = output / "objs"
    obj_dir.mkdir(parents=True, exist_ok=True)
    shared_deps = sorted([*HERE.glob("*.h"), *(HERE / "demo").glob("*.h"), *(HERE / "demo").glob("*.inc"),
                          *(HERE / "demo").glob("*.html"), *(HERE / "demo").glob("*.bin")],
                         key=lambda p: p.relative_to(HERE).as_posix())
    asm_deps_hash = _tree_digest(shared_deps)
    inc_re = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.MULTILINE)
    search_dirs = (HERE / "demo", HERE)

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
                        help="build the v4 demo (demo/*.c) instead of the small app.c")
    parser.add_argument("--no-disasm", action="store_true",
                        help="skip writing app.disasm for faster iterative builds")
    args = parser.parse_args()
    build(args.output or ROOT / "build" / args.version, args.version, args.cross_prefix,
          sources=DEMO_SOURCES if args.demo else ("app.c",), disasm=not args.no_disasm)


if __name__ == "__main__":
    main()
