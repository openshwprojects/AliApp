# AliApp

A bare-metal C application for ALi M3801 DVB-T set-top boxes (S3811 silicon: the Opticum HD N2 and the
Comsat TE 1050 HD), started by the box's own bootloader in place of its TV application: a command line on
the UART and over telnet, a TV picture over HDMI, the front panel or buttons, the remote control, a USB host
(keyboards, mice, hubs, disks, Ethernet adapters, an LTE modem), TCP/IP (DHCP, HTTP / HTTPS, FTP, SMB, a web
page), a web browser and the players. No SDK, no RTOS. What it does and how: [docs/demo.md](docs/demo.md).
Forum thread: https://www.elektroda.pl/rtvforum/topic4188056.html (Polish).

It was split out of AliSimulator, the emulator it was written and tested in (2026-12-06). AliSimulator
keeps the released images in its `firmware/maciej_app/bin/` and the emulator tests that boot them.

## Files to flash

The online build publishes them with every push to `main`: the newest are always at
https://github.com/openshwprojects/AliApp/releases/latest (one file directly, e.g.
https://github.com/openshwprojects/AliApp/releases/latest/download/AliApp_M3801.abs). A local build writes
the same files into `bin/` (git-ignored).

Only for M3801 / S3811 boxes, in two 4 MiB flash layouts, each with its own bootloader:
`AliApp_M3801.*` in the Opticum HD N2's (`base/dump_maciej.bin`: main code at `0x50000`, LZMA) and
`AliApp_URZ0083Q.*` in the Cabletech URZ0083Q's (`base/cabletech_urz0083q.bin`, the vic.wang loader: main
code at `0x20000`, LZO). Other ALi chips (M3501, M3602, ...) need images of their own.

| File | What it is | How it gets onto the box |
| --- | --- | --- |
| `AliApp_M3801.abs` | the whole 4 MiB flash image | USB stick, the box's original firmware upgrade menu |
| `AliApp_M3801.bin` | the same bytes | an external SPI flash programmer |
| `AliApp_M3801.maincode.bin` | only the main code chunk (at `0x50000`) | the box's UART bootloader: `tools/aliapp_uart.py` |
| `AliApp_M3801_uart.zip` | the UART kit: updater, payload, `README_UART.txt` | as above, on a PC without this repository |
| `AliApp_M3801.json` | manifest: sizes, addresses, SHA-256, commands | -- |
| `AliApp_URZ0083Q.abs` | the Cabletech URZ0083Q's whole flash image: its own bootloader, HDCP key chunk and databases, the demo as its main code | USB stick, the box's original firmware upgrade menu |
| `AliApp_URZ0083Q.bin` | the same bytes | an external SPI flash programmer |
| `AliApp_URZ0083Q.maincode.bin` | only its main code chunk (at `0x20000`) | the box's UART bootloader: `tools/aliapp_uart.py` |
| `AliApp_URZ0083Q.json` | its manifest | -- |

`tools/aliapp_uart.py` knows both bootloaders by their bytes and writes only the main code chunk the
payload's header names (the Opticum's at `0x50000`, the URZ0083Q's at `0x20000`). To keep a box's own
databases in a whole image, pack into its own dump instead (any image of either layout):
`python tools/aliapp_image.py pack --dump my_dump.bin --app build/v4/app.bin --output my_aliapp.bin`.

On the URZ0083Q the demo drives its TM1628 front panel (digits; UP / DOWN / POWER, POWER = standby: the
picture off and on) and replays the display set-up recorded from its own firmware at 720p@50, with that
firmware's SCART (CVBS) TV encoder set-up.

The v2 and v3 releases (the small first application, `app.c`) and the v4 from before the split stay in
AliSimulator's `firmware/maciej_app/bin/` under their first names (`elektroda_ali_m3801_maciej_vN.*`,
`maciej_uart_vN.zip`).

### USB upgrade from the original menu

The box's original application takes a whole flash image as its firmware upgrade file: maciej_333 found
that renaming the image to `*.abs` and copying it onto a FAT32 USB stick is enough, and flashed v2 that way
(elektroda.pl topic 4188056, post #45, 2026-11-28; he put v4 on with a programmer afterwards).

1. Copy the box's `.abs` to a FAT32 USB stick (MBR partition), into its root folder.
2. On the box, still running its original firmware, start the software upgrade from USB and pick the file.
   On the Cabletech URZ0083Q: MENU > Narzędzia > Aktualizacja oprogramowania przez USB, mode AllCode,
   the file (the item stays grey until the stick is mounted).
3. Leave the box powered until it restarts.

`AliApp_M3801.abs` rewrites the whole flash: bootloader, HDCP key chunk and settings become the Opticum
HD N2's from `base/dump_maciej.bin`, the main code becomes the demo. Not tried here through USB, and not
with v4 by anyone yet. `AliApp_URZ0083Q.abs` keeps the URZ0083Q's own bootloader and HDCP key chunk (the
same bytes the box has; its databases are those of `base/cabletech_urz0083q.bin`). The URZ0083Q's
original application drives HDMI at 1080i, which some PC monitors refuse; the demo puts out 720p.
Once the demo runs, the original menu is gone: later updates go through the UART
(`tools/aliapp_uart.py` with the box's `.maincode.bin`), the network (`tools/aliapp_netload.py`, the
demo's port 6464: into RAM only) or a programmer.

## Build locally

A little-endian MIPS GCC with its binutils (`mipsel-none-elf-` or `mipsel-linux-gnu-`): on PATH, in
`MIPS_CROSS_COMPILE`, or `--cross-prefix`. Python 3.

```powershell
$env:MIPS_CROSS_COMPILE = 'W:\TOOLS\g++-mipsel-none-elf-15.2.0\bin\mipsel-none-elf-'
python build.py --version v4 --demo
python tools/aliapp_release.py --version v4 --app build/v4/app.bin
```

`build.py` writes `build/v4/app.bin` (with the ELF and the map); `aliapp_release.py` packs it into
`base/dump_maciej.bin` and writes the five files of the table into `bin/` (`--out-dir` for elsewhere),
the ZIP with `docs/README_UART.txt` as its instructions. Both steps are deterministic: the same source and
compiler give the same bytes (the `.json` lists their SHA-256). The v4 released before the split as
`elektroda_ali_m3801_maciej_v4.*` (application `20805cec...`) is the same program with the old banner
(`ELEKTRODA ALI M3801 TEST FOR MACIEJ`) and the old tool names in three of its messages; AliSimulator
keeps it for its tests.

## Online build

`.github/workflows/build.yml` builds and packages v4 on every push (Ubuntu 24.04, its
`gcc-mipsel-linux-gnu`): the run's `AliApp_M3801-<commit>` artifact holds the five files plus `build.json`
and `SHA256SUMS.txt`. A push to `main` also publishes them as release `build-<run number>`, marked latest;
a pushed tag `v*` as release `<tag>`. The compiler differs from the local one, so the online images' bytes
differ from a local GCC 15 build's.

## Layout

`build.py` builds it all (MIPS32, o32, soft float, loaded and started at `0x80000200`). Every source folder
is on the include path, so a file includes any header by its name alone.

| Folder | What is in it |
| --- | --- |
| `src/core/` | `start.S`, `link.ld`; `main.c` (the main loop and the command line), `hw.h` (the chip's registers and the parts' interfaces), time base, UART, picture (`gfx.c`), TV console, watchdog, profiler, the 5x7 font |
| `src/drivers/` | the box's own devices: front panel, IR remote (+ the remote's key table), RF tuner / demodulator, sound output, the recorded display set-up tables (`video_init.h`) and their generators |
| `src/usb/` | the USB host controller and hubs (`usb.c`), keyboard, mouse, USB serial ports |
| `src/fs/` | USB disks and their file systems (`disk.c`: SCSI, FAT, NTFS), `.zip` reading, the file explorer |
| `src/net/` | Ethernet (USB adapters, LTE RNDIS), TCP, netload / telnet, FTP / SMB / HTTP servers and the box's web page, SSDP, TLS |
| `src/browser/` | the web browser: fetching (HTTP / HTTPS), HTML DOM, CSS layout, JavaScript, SVG, its fonts |
| `src/media/` | pictures (JPEG, PNG, GIF, BMP; JPEG in hardware), the viewer, video (MPEG-2, H.264) and MPEG audio |
| `src/emulators/` | `play.c` (what all players share: loading, input, frames) and one `.c` / `.h` per system |
| `src/emulators/common/` | CPU and sound cores several systems use: Z80, 68000, 6809, V30, YM2151, OPL2, the CD-ROM interface |
| `examples/` | `app.c`: the small v1-v3 application (`python build.py --version v3`) |
| `third_party/bearssl/` | BearSSL 0.6 for TLS (MIT, its `LICENSE.txt`) |
| `third_party/pvaac/` | PacketVideo's AAC decoder from Android 4.0 for the video player's sound (Apache 2.0, its `LICENSE`, `README.txt`) |

- `base/dump_maciej.bin`: maciej_333's Opticum HD N2 flash, the image `AliApp_M3801.*` is packed into;
  `base/cabletech_urz0083q.bin`: a Cabletech URZ0083Q's flash (AliSimulator's
  `dumps/CABLETECH URZ0083Q/Cabletech URZ0083Q/EN25Q32B.bin`), the image of `AliApp_URZ0083Q.*`
- `docs/`: `demo.md` (the description), `README_UART.txt` (the UART kit's instructions)
- `bin/`: a local release's files (git-ignored)
- `tools/`: `aliapp_release.py` (packaging), `aliapp_image.py` (the flash chunk format, both layouts),
  `lzo1x.py` (the vic.wang loaders' LZO1X main code), `aliapp_uart.py` (UART updater), `aliapp_netload.py`, `tls_anchors.py`, `gen_web_font.py`,
  `cps_pack.py`, `s16_pack.py`
- `hosttest/`: the players' PC test kit and box tools (git-ignored)

`src/drivers/gen_video_init.py` and `src/drivers/gen_ir_keys.py` record from the original firmware in the emulator: they
need an AliSimulator checkout (`ALISIM_DIR`, else `../AliSimulator`). AliSimulator's
`tests/run_dump_maciej_demo_v4.py` rebuilds the demo from this repository when `ALIAPP_DIR` points here.
