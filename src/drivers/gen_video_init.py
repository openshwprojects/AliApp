#!/usr/bin/env python3
"""Generate video_init.h: the register writes with which the original
applications bring up their picture, recorded in the emulator, for the demo's
'video init' command -- one table per board and chip revision, each from the
board's own firmware:

    opticum   dumps/dump_maciej.bin   maciej_333's Opticum HD N2 (TM1650 panel)
    comsat    dumps/dump.bin          the Comsat TE 1050 HD (two buttons, no panel chip)
    urz0083q  dumps/CABLETECH URZ0083Q/jarekgol_20261203.bin
                                      jarekgol's Cabletech URZ0083Q (TM1628 panel)

(all in AliSimulator's dumps/: the recording runs in its emulator).

The URZ0083Q's application starts its output at the resolution of its
settings -- 1080p@50 in that box's flash, which the demo's 1280 x 720 picture
does not fit -- so its flash is first set to 720p@50 the way a user would:
urz0083q_720p() starts it in the emulator and walks its menu with the remote
(MENU, Ustawienia Systemu, System TV, Rozdzielczość four steps to the left,
each confirmed with Tak), which saves a new system-data record in its flash;
the recording then starts from that flash.  Its tables differ from the
Comsat's in the TV encoder (0xB8008004 bit 5 set; 0xB8008085 left at 0xF0,
where the Comsat's ends at 0xF8) -- its SCART carries CVBS -- besides the
buffer addresses and the HDMI transmitter's packet set-up.

The firmwares branch on the S3811's revision (sys_ic_get_rev_id: the low byte
of the chip ID word 0xB8000000, 0 -> IC_REV_0, else IC_REV_1): the TV
encoder's set-up differs (0xB8008004 / 8084 / 8086 / 8087 / 809B) and on
revision 1 the Comsat's application switches its output on (display engine
0xB8006000 / 6080 / 6084, the clock bit 16 of 0xB8000078) 0.8 s after the HDMI
transmitter starts instead of 0.08 s.  The emulator answers revision 0 unless
told otherwise; a real box (the Comsat TE 1050 HD tested) reads revision 1.
So each board is recorded twice, with the chip ID word set to 0x38110000 and
0x38110001, and the demo replays the table of the revision its chip reports.

The emulator's device registers start at 0, the chip's do not: the HDMI
transmitter's PHY bytes (+0x0A..+0x0F) come up as 02 92 24 49 82 21, the
display engine with a PAL timing set, the TV encoder with dozens of values,
0xB800006C / 0xB80000B0 as 0x80000000 / 0x00030100.  The drivers set many of
these bits read-modify-write, so a recording made from zeros writes values the
chip never gets from its own firmware -- and on the real box the TV saw no
signal.  The recording therefore first presets the values read on a real S3811
revision 1 after a reset (s3811_rev1_reset_values.json; the same set for the
revision-0 tables, for want of such a chip).

The bootloader never touches the display: on the box the TV stays dark until
the application programs the display engine (0xB8006000), the TV encoder
(0xB8008000), VCAP and the SD display (0xB8007000 / 0xB8007800, below), the
DMA engine (0xB800F000, the SDK's dma_s3601), the HDMI transmitter
(0xB802A000), its PHY setting at 0xB8000400 (0x300, written as the HDMI driver
starts; it reads 0 on a box until then) and a few clock / reset registers.

The SCART's picture (CVBS / RGB from the TV encoder's SD side) is not a second
display engine: VCAP (0xB8007000, the SDK's VCAP_M36F) captures the 720p
picture into RAM scaled to 720 x 576 and the SD display (0xB8007800; a real
chip resets its +0x40 / +0x44 to 719 / 575) shows the frames VCAP hands it.
The drivers set both up, VCAP with a 0x600-byte filter table it reads from
RAM (the address in +0x10), and switch the SD display on -- but VCAP's capture
only from the display engine's interrupt (the line-meet handler, every other
field: AliSimulator's chips/m3801.display_interrupt and its test
run_dump_sd_output.py), which the demo does not run.  The recording is made
without that interrupt, as before: the drivers' SD set-up is the same with it
(the same 76 stores, checked), and the rest of each table stays as it was --
with it the interrupt load moved the HDMI side's stores and pauses and the
drivers' read-modify-write of 0xB8006004 picked up the model's status bits.
The table holds the drivers' whole SD set-up; the demo copies the filter
table to its address (VIDEO_INIT_*_VCAP_FILTER, the same 0x600 bytes for all
four tables, read here from the emulator's RAM at the end of the recording)
before the replay and starts the capture itself afterwards, into a frame of
its own (hw.h VCAP_FB_PHYS: the originals' four frames lie in the demo's
MEDIA_PHYS).  The tables before 2026-12-11 had none of the 0xB8007000 stores:
the SD display stayed off and the SCART dark.  The HDMI
driver (the SDK's libHDMI: hdmi_ctrl_task) leaves the transmitter in soft
reset (bit 0 of +0x07) until it sees a TV: hot plug and receiver sense, bits
0 and 1 of +0x08.  The recording therefore makes those two bits read as set
-- a TV on the HDMI port -- so that it includes the transmitter's start (its
PHY and packet set-up, reset released, three AV-unmute pulses on +0x09).  The
TV's EDID makes no difference to what the drivers write (checked with a TV
EDID on the DDC lines: the same stores, three of them in another order).

This records every store to those ranges from the application's start until
1.5 s after the transmitter leaves its reset (past the output switch-on of
both revisions), in order, with its width -- but not the GMA layer registers
(0xB8006300.., the demo sets its own), the SPI flash controller, the
interrupt controller, GPIO (the DDC and panel lines are bit-banged there) or a
reset of the USB host (bit 28 of 0xB8000080, the demo's own).  Where the
original paused 2 ms or more between two of these stores the table holds a
wait (size 0, value = milliseconds, at most 100), so the replay leaves the
clocks and the PHY the time they had.  The display buffers the original
pointed its registers at (all zero when the picture comes up) are left where
they were; the demo keeps its own picture clear of them (hw.h FB_PHYS).
Replaying stores without the drivers' status polls is a guess at what the
hardware needs.

Needs an AliSimulator checkout with its C++ core built: ALISIM_DIR, else
../AliSimulator beside this repository.

    python src/drivers/gen_video_init.py
"""
import json
import os
from pathlib import Path
import struct
import sys

ROOT = Path(os.environ.get("ALISIM_DIR") or Path(__file__).resolve().parents[3] / "AliSimulator")
if not (ROOT / "src" / "simulator.py").is_file():
    raise SystemExit(f"AliSimulator not found at {ROOT}: set ALISIM_DIR")
sys.path.insert(0, str(ROOT / "src"))

from simulator import AliMipsSimulator, flash_size_for   # noqa: E402
from chips.base import ReadyBits                          # noqa: E402

BOARDS = [
    ("opticum", "dump_maciej.bin", "Opticum HD N2"),
    ("comsat", "dump.bin", "Comsat TE 1050 HD"),
    ("urz0083q", "CABLETECH URZ0083Q/jarekgol_20261203.bin", "Cabletech URZ0083Q"),
]
TIMING_720P50 = 0x02EE0F78                     # 0xB800600C of every table: 750 lines of 3960 clocks
REVISIONS = (0, 1)
RANGES = [(0x0000, 0x00FF), (0x0400, 0x0403), (0x6000, 0x6FFF), (0x7000, 0x7FFF), (0x8000, 0x80FF),
          (0xF000, 0xF0FF), (0x2A000, 0x2A0FF)]
VCAP_FILTER = 0x7010                           # VCAP: the address of its filter table in RAM
VCAP_FILTER_SIZE = 0x600                       # 0x400 bytes of 8-tap rows, 0x200 of 4-tap ones (16-bit)
SD_DISPLAY, SD_DISPLAY_ON = 0x7800, 3
SKIP = set(range(0x6300, 0x6400)) | {0x0098, 0x0099, 0x009A, 0x009B} | set(range(0x0028, 0x0040)) | \
    set(range(0x0050, 0x005C))
HDMI_CTRL, HDMI_MUTE, HDMI_STATUS = 0x2A007, 0x2A009, 0x2A008
GMA0_ENABLE = 0x6300
USB_RESET = (0x0080, 0x10000000)
AFTER_START = 1.5                              # seconds recorded after the transmitter's start
WAIT_MIN_MS, WAIT_MAX_MS = 2, 100
RESET_VALUES = {int(a, 16): int(v, 16) for a, v in json.loads(
    Path(__file__).with_name("s3811_rev1_reset_values.json").read_text(encoding="utf-8"))["words"].items()}


def urz0083q_720p(image_name):
    """The URZ0083Q's flash with its resolution set to 720p@50 through its own
    menu (see the module doc), as bytes."""
    from front_panel import make_panel
    image = ROOT / "dumps" / image_name
    sim = AliMipsSimulator(rom_size=flash_size_for(str(image)), log_handler=lambda m: None, engine="cpp")
    sim.setSPIDump(False)
    sim.setI2CDump(False)
    panel, _keys, _desc = make_panel(str(image), log_handler=lambda m: None)
    panel.dump_enabled = False
    sim.setGpioHandler(panel.on_gpio_write)
    sim.loadFile(str(image))                     # (the remote's coding goes by the file's name)
    before = bytes(sim.rom_image[:flash_size_for(str(image))])

    def run_for(seconds):
        end = sim._vtime() + seconds
        while sim._vtime() < end:
            sim.run(max_instructions=sim.instruction_count + 10 ** 11, max_vtime=min(end, sim._vtime() + 1))

    run_for(60)                                  # past its start and the tuning of channel 1
    steps = [("MENU", 15), ("DOWN", 8), ("DOWN", 8), ("OK", 12),     # Ustawienia Systemu
             ("DOWN", 6), ("OK", 12)]                                # System TV: Rozdzielczość
    steps += [("LEFT", 5), ("LEFT", 2), ("OK", 10)] * 4             # 1080i@60, 1080i@50, 720p@60, 720p@50
    steps += [("EXIT", 8)] * 3 + [(None, 20)]
    for key, seconds in steps:
        if key:
            sim.press_key(key)
        run_for(seconds)
    after = bytes(sim.rom_image[:len(before)])
    if after == before:
        raise SystemExit(f"{image_name}: the resolution change saved nothing to the flash")
    return after


def record(image_name, revision, flash=None):
    """[(vtime, offset, size, value)] of the application's display set-up, up to
    AFTER_START s after the HDMI transmitter's start, on a chip of `revision`;
    the values it wrote to the GMA layer's enable register; and (address,
    bytes) of VCAP's filter table as the application left it in RAM.  `flash`:
    the image to start from instead of the file (the URZ0083Q's at 720p)."""
    image = ROOT / "dumps" / image_name
    if flash is not None:
        import tempfile
        tmp = Path(tempfile.mkdtemp()) / Path(image_name).name
        tmp.write_bytes(flash)
        image = tmp
    sim = AliMipsSimulator(rom_size=flash_size_for(str(image)), log_handler=lambda m: None, engine="cpp")
    sim.setSPIDump(False)
    sim.setI2CDump(False)
    uart = bytearray()
    app_started = [False]

    def on_uart(ch):
        # (synchronous: the stores right after the application's first line count)
        uart.extend(ch.encode("latin-1"))
        if not app_started[0] and uart.endswith(b"MC: APP"):
            app_started[0] = True

    sim.setUartHandler(on_uart)
    sim.loadFile(str(image))
    if flash is not None:
        import shutil
        shutil.rmtree(image.parent, ignore_errors=True)   # (read whole by loadFile)
    sim.poke(0xB8000000, ((0x3811 << 16) | revision).to_bytes(4, "little"))   # the chip ID word
    for address, value in RESET_VALUES.items():   # the chip's own reset values (see the module doc)
        sim.poke(address, value.to_bytes(4, "little"))
    ReadyBits(sim, {HDMI_STATUS: 0x03})          # a TV on the HDMI port: hot plug + receiver sense
    writes, gma = [], []
    state = {"start": None, "unmutes": 0}

    def observe(uc, access, address, size, value, user_data=None):
        off = address & 0xFFFFFF
        value &= (1 << (8 * size)) - 1
        if not app_started[0]:
            return
        t = sim._vtime()
        if state["start"] is not None and t > state["start"] + AFTER_START:
            return
        if off == GMA0_ENABLE:
            gma.append(value)
        if off in SKIP or (off == USB_RESET[0] and value & USB_RESET[1]):
            return
        writes.append((t, off, size, value))
        if off == HDMI_CTRL and size == 1 and not value & 1 and state["start"] is None:
            state["start"] = t
        elif off == HDMI_MUTE and size == 1 and value & 0x08 and state["start"] is not None:
            state["unmutes"] += 1

    for lo, hi in RANGES + [(GMA0_ENABLE, GMA0_ENABLE)]:
        sim.add_mmio_hook("write", observe, lo, hi)
    osd_on = False
    while sim._vtime() < 300 and (state["start"] is None or sim._vtime() < state["start"] + AFTER_START):
        sim.run(max_instructions=sim.instruction_count + 10 ** 11, max_vtime=sim._vtime() + 0.25)
        osd_on = osd_on or bool(struct.unpack_from("<I", sim._mmio_view, 0x6300)[0] & 1)
    if not osd_on:
        raise SystemExit(f"{image_name}: the original application did not enable its OSD layer")
    if state["unmutes"] < 3:
        raise SystemExit(f"{image_name} rev {revision}: the HDMI transmitter did not start "
                         f"(unmute pulses: {state['unmutes']})")
    timing = [value for _t, off, size, value in writes if off == 0x600C and size == 4]
    if not timing or timing[-1] != TIMING_720P50:
        raise SystemExit(f"{image_name} rev {revision}: the output timing is not 720p@50 "
                         f"({[hex(v) for v in timing]})")
    sd_on = [value for _t, off, size, value in writes if off == SD_DISPLAY and size == 4]
    if not sd_on or sd_on[-1] != SD_DISPLAY_ON:
        raise SystemExit(f"{image_name} rev {revision}: the SD display (0xB8007800) was not switched on "
                         f"({[hex(v) for v in sd_on]})")
    filters = [value for _t, off, size, value in writes if off == VCAP_FILTER and size == 4]
    if not filters:
        raise SystemExit(f"{image_name} rev {revision}: no VCAP filter table address (0xB8007010) stored")
    address = filters[-1]
    table = bytes(sim.peek(0xA0000000 | address, VCAP_FILTER_SIZE))
    taps = struct.unpack(f"<{VCAP_FILTER_SIZE // 2}h", table)
    sums = {sum(taps[i:i + 8]) for i in range(0, 0x200, 8)} | {sum(taps[i:i + 4]) for i in range(0x200, 0x300, 4)}
    if sums != {256}:
        raise SystemExit(f"{image_name} rev {revision}: VCAP's filter table at 0x{address:08x} is not one "
                         f"(row sums {sorted(sums)[:8]})")
    return writes, gma, (address, table)


def with_waits(writes):
    """(offset, size, value) entries; a pause of 2 ms or more becomes (0, 0, ms)."""
    out, last = [], None
    for t, off, size, value in writes:
        if last is not None:
            ms = int(round((t - last) * 1000))
            if ms >= WAIT_MIN_MS:
                out.append((0, 0, min(ms, WAIT_MAX_MS)))
        out.append((off, size, value))
        last = t
    return out


BASE = "comsat"            # the board whose tables are written out whole; the others refer to them


def pieces_of(base, entries):
    """`entries` as [(source, start, count)] slices of `base` ("base") and of a
    list of its own entries ("own", returned too) -- the boards' tables are
    98 % the same, and the demo's code and tables must stay below its stack
    (link.ld), so the same stores are kept once."""
    import difflib
    pieces, own = [], []
    for tag, i1, i2, j1, j2 in difflib.SequenceMatcher(a=base, b=entries, autojunk=False).get_opcodes():
        if tag == "equal":
            pieces.append(("base", i1, i2 - i1))
        elif j2 > j1:
            pieces.append(("own", len(own), j2 - j1))
            own.extend(entries[j1:j2])
    expanded = [e for src, start, count in pieces for e in (base if src == "base" else own)[start:start + count]]
    if expanded != list(entries) or max(count for _s, _st, count in pieces) > 0xFFFF:
        raise SystemExit("pieces_of: the pieces do not give the table back")
    return pieces, own


def generate(tables):
    filters = {table for *_rest, (_address, table) in tables}
    if len(filters) != 1:
        raise SystemExit("the originals' VCAP filter tables differ: video_init.h holds one for all tables")
    taps = struct.unpack(f"<{VCAP_FILTER_SIZE // 2}h", filters.pop())
    lines = ["/* Generated by gen_video_init.py: the original applications' display",
             "   set-up, recorded in the emulator with a TV on the HDMI port, one table",
             "   per board and chip revision (offsets in the 0xB8000000 window, store",
             "   width, value; width 0 = wait `value` milliseconds).  VCAP's capture is",
             "   not in them (the originals switch it on from their display interrupt):",
             "   the demo starts it after the replay.  A table is a list of pieces, each",
             "   `count` entries of a store list from `start` on, replayed in order: the",
             f"   {BASE} tables' own lists are whole, the other boards' tables take the",
             "   stretches they share with them from there.  Edit gen_video_init.py, not",
             "   this file. */",
             "#ifndef VIDEO_INIT_H", "#define VIDEO_INIT_H", "",
             "struct video_write { unsigned int offset : 24, size : 8; unsigned int value; };",
             "struct video_piece { const struct video_write *from; unsigned short start, count; };", "",
             "/* VCAP's filter table as the originals leave it in RAM at the address their",
             "   set-up stores to 0xB8007010 (VIDEO_INIT_*_VCAP_FILTER): 16-bit signed taps,",
             "   the same in all four recordings.  The demo copies it there before a replay. */",
             f"#define VIDEO_VCAP_FILTER_SIZE 0x{VCAP_FILTER_SIZE:x}",
             f"static const short video_vcap_filter[VIDEO_VCAP_FILTER_SIZE / 2] = {{"]
    for i in range(0, len(taps), 12):
        lines.append("    " + ", ".join(str(v) for v in taps[i:i + 12]) + ",")
    lines += ["};", ""]
    base = {rev: entries for key, rev, _image, _label, entries, _gma, _f in tables if key == BASE}
    for key, rev, image, label, entries, gma, (address, _table) in sorted(tables, key=lambda t: t[0] != BASE):
        name = f"{key}_rev{rev}"
        stores = sum(1 for e in entries if e[1])
        waits = [e[2] for e in entries if not e[1]]
        if key == BASE:
            pieces, own = [("own", 0, len(entries))], list(entries)
        else:
            pieces, own = pieces_of(base[rev], entries)
        lines += [f"/* {label}, chip revision {rev}: {image}, {stores} stores, {len(waits)} waits "
                  f"({sum(waits)} ms); its GMA layer 0 enable values: "
                  f"{', '.join(f'0x{v:08x}' for v in sorted(set(gma)))}"
                  + ("" if key == BASE else f"; {len(own)} entries of its own, the rest {BASE}'s") + " */",
                  f"#define VIDEO_INIT_{name.upper()}_VCAP_FILTER 0x{address:08x}u"]
        if own:
            lines.append(f"static const struct video_write video_writes_{name}[{len(own)}] = {{")
            for off, size, value in own:
                lines.append(f"    {{0x{off:05x}, {size}, 0x{value:08x}}},")
            lines += ["};"]
        lines += [f"#define VIDEO_INIT_{name.upper()}_PIECES {len(pieces)}",
                  f"static const struct video_piece video_init_{name}[VIDEO_INIT_{name.upper()}_PIECES] = {{"]
        for src, start, count in pieces:
            lines.append(f"    {{video_writes_{name if src == 'own' else f'{BASE}_rev{rev}'}, {start}, {count}}},")
        lines += ["};", ""]
    lines += ["#endif", ""]
    return "\n".join(lines)


def record_table(job):
    """One recording (a worker process's job): the table's entries and what else generate() needs."""
    key, image, label, rev, flash = job
    writes, gma, vcap_filter = record(image, rev, flash)
    entries = with_waits(writes)
    print(f"{key} rev {rev}: {image}: {sum(1 for e in entries if e[1])} stores, "
          f"{sum(e[2] for e in entries if not e[1])} ms of waits; GMA enable values "
          f"{[hex(v) for v in sorted(set(gma))]}; VCAP filter table at 0x{vcap_filter[0]:08x}", flush=True)
    return key, rev, image, label, entries, gma, vcap_filter


def main():
    import concurrent.futures
    prepared = {"urz0083q": urz0083q_720p}       # boards whose flash is set up first (a few minutes)
    with concurrent.futures.ProcessPoolExecutor(max_workers=len(BOARDS) * len(REVISIONS)) as pool:
        flashes = {key: pool.submit(prepared[key], image) for key, image, _label in BOARDS if key in prepared}
        flashes = {key: future.result() for key, future in flashes.items()}
        print(f"set up first: {', '.join(flashes)}", flush=True)
        jobs = [(key, image, label, rev, flashes.get(key)) for key, image, label in BOARDS for rev in REVISIONS]
        tables = list(pool.map(record_table, jobs))      # (a few minutes each)
    out = Path(__file__).with_name("video_init.h")
    out.write_text(generate(tables), encoding="utf-8", newline="\n")
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
