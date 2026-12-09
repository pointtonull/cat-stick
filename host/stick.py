#!/usr/bin/env python3
"""App-only flashing of the StickS3 with esptool on the host (ADR-003).

The stick must be in download mode first (hold the power button until the green LED blinks, then
release; it shows up as 303A:1001, which the running fork app also shows, and esptool's own reset
then puts the app into download mode with no button). The port is the one serial device with that
USB id (its /dev/cu.usbmodem name follows the USB socket); `--port` overrides it. Every step uses
`--after no-reset` and esptool 5 does not chain commands, so each step is its own esptool run.

The stick stays in download mode after every step: a plain hard reset lands in the ROM loader again
(GPIO0 stays low over USB-Serial/JTAG) until a power-cycle. `flash` ends the way four device flashes
did (2026-12-08): after the read-back matches, one more run `--after watchdog-reset read-mac`. The
S3's RTC watchdog resets the chip, so the app boots with no button press. If the screen stays dark,
or the boot log's first line says `boot:0x23 DOWNLOAD`, power-cycle it: double-click the power
button (off), single-click (on). That fallback is also the way when the app has no USB console
(stock UiFlow2, a crashed app).

    host/stick.py backup            save nvs, otadata and phy_init to ~/backups/sticks3/ (read-only)
    host/stick.py slot              say which app slot the bootloader will run (reads otadata)
    host/stick.py flash [--bin F] [--no-reset]
                                    write the built app into the booting slot (default build/voice_stick.bin),
                                    read it back, and on a match reset the stick (watchdog) so it boots the
                                    app; --no-reset leaves it in download mode, a difference always does
    host/stick.py verify [--bin F]  read the slot back and compare it with the file
    host/stick.py reset             leave download mode (watchdog reset), after `verify` or a `--no-reset` flash
    host/stick.py dump-store        save the message store partition to ~/backups/sticks3/ (read-only;
                                       read it with host/store_dump.py, ADR-005)

The nvs partition holds the BLE pairing; `backup` exists so that a bad flash can be undone without
a re-pair (`restore` is not automated: `esptool write-flash 0x9000 nvs.bin`).
"""

import argparse
import hashlib
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_BIN = Path.home() / ".local/share/voicestick/fw/build/voice_stick.bin"
BACKUPS = Path.home() / "backups/sticks3"
USB_ID = "303A:1001"  # Espressif's USB-Serial/JTAG: the ESP32-S3 in download mode
MAC = "14:c1:9f:d5:61:e0"
# partitions_ota.csv in the fork: name -> (offset, size)
PARTS = {"nvs": (0x9000, 0x4000), "otadata": (0xD000, 0x2000), "phy_init": (0xF000, 0x1000)}
STORE = (0x610000, 0x1F0000)  # the `storage` partition: the LittleFS message store (ADR-005)
SLOTS = {0: 0x10000, 1: 0x310000}
SLOT_SIZE = 0x300000
UVX = ["uvx", "--from", "esptool"]
ESPTOOL = [*UVX, "esptool", "--chip", "esp32s3"]
# pyserial comes with esptool; its list_ports filter prints one matching device per line.
LIST_PORTS = [*UVX, "python", "-m", "serial.tools.list_ports", "-q", f"VID:PID={USB_ID}"]


def pick_port(listing):
    """The one port in list_ports' output, or exit: none means the stick is not in download mode,
    several means `--port` must choose (esptool's own scan is not used: it probes every device)."""
    ports = [line.strip() for line in listing.splitlines() if line.strip()]
    if not ports:
        sys.exit(f"no serial port with USB id {USB_ID}: put the stick in download mode "
                 "(hold the power button until the green LED blinks, release) or pass --port")
    if len(ports) > 1:
        sys.exit(f"several serial ports with USB id {USB_ID} ({', '.join(ports)}): pass --port")
    return ports[0]


def find_port():
    run = subprocess.run(LIST_PORTS, capture_output=True, text=True, check=True)
    port = pick_port(run.stdout)
    print(f"port {port} ({USB_ID})")
    return port


def booting_slot(otadata):
    """Which app slot (0 or 1) the ESP-IDF bootloader picks, from the 8 KiB otadata partition.

    Each 4 KiB sector starts with a 32-byte record: ota_seq (u32), 20 bytes of label, ota_state
    (u32), crc (u32) over ota_seq. The valid record with the highest sequence wins and its slot is
    (seq - 1) mod 2. Both sectors erased (all 0xff) means no OTA ever ran: slot 0.
    Returns (slot, seq or None).
    """
    best = None
    for sector in (otadata[:0x1000], otadata[0x1000:0x2000]):
        seq, _, state, crc = struct.unpack_from("<I20sII", sector, 0)
        # ESP-IDF: esp_rom_crc32_le(UINT32_MAX, &ota_seq, 4), which is zlib's crc32 seeded with 0xFFFFFFFF.
        if seq == 0xFFFFFFFF or crc != zlib.crc32(struct.pack("<I", seq), 0xFFFFFFFF):
            continue
        if state in (3, 4):  # ESP_OTA_IMG_INVALID, ESP_OTA_IMG_ABORTED: the bootloader may skip it
            raise ValueError(f"otadata record with ota_seq {seq} has state {state}: refusing to guess")
        if best is None or seq > best:
            best = seq
    if best is None:
        if set(otadata) != {0xFF}:
            raise ValueError("otadata is not erased and holds no valid record: refusing to guess")
        return 0, None
    return (best - 1) % 2, best


def app_length(image):
    """Length of an ESP app image: segments, padding, checksum byte, appended sha256 digest."""
    segments = image[1]
    off = 24
    for _ in range(segments):
        off += 8 + struct.unpack_from("<I", image, off + 4)[0]
    # The checksum byte is the last of a 16-byte block; the sha256 digest follows when hash_appended is set.
    return ((off + 1 + 15) & ~15) + (32 if image[23] == 1 else 0)


def esptool(port, *args, after="no-reset"):
    cmd = [*ESPTOOL, "--port", port, "--after", after, *args]
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True)


def reset(port):
    """Leave download mode: esptool's watchdog reset, the one argv that booted the app on four flashes.
    It is its own run (a `read-mac` carries it): `--after watchdog-reset` on `write-flash` is untried."""
    esptool(port, "read-mac", after="watchdog-reset")
    print("stick reset: the app should boot now. If the screen stays dark or the boot log says "
          "`boot:0x23 DOWNLOAD`, power-cycle it (double-click the power button, then single-click).")


def read_region(port, offset, size, out):
    esptool(port, "read-flash", hex(offset), hex(size), str(out))
    return Path(out).read_bytes()


def check_mac(port):
    """Refuse to touch a stick that is not ours (other devices may share the USB bus)."""
    cmd = [*ESPTOOL, "--port", port, "--after", "no-reset", "read-mac"]
    run = subprocess.run(cmd, capture_output=True, text=True)
    text = (run.stdout + run.stderr).lower()
    if run.returncode != 0:
        sys.exit(f"esptool cannot reach {port} (is the stick in download mode? green LED blinking):\n{text}")
    if MAC not in text:
        sys.exit(f"{port} is not the stick (expected MAC {MAC}):\n{text}")
    print(f"MAC {MAC} ok")


def current_slot(port):
    with tempfile.TemporaryDirectory() as tmp:
        data = read_region(port, *PARTS["otadata"], Path(tmp) / "otadata.bin")
    slot, seq = booting_slot(data)
    print(f"otadata: ota_seq {seq} -> boots ota_{slot} at {SLOTS[slot]:#x}")
    return slot


def main(argv=None):
    parser = argparse.ArgumentParser(description=(__doc__ or "").split("\n\n")[0])
    parser.add_argument("--port", help=f"serial port (default: the one device with USB id {USB_ID})")
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("backup")
    sub.add_parser("slot")
    sub.add_parser("dump-store")
    sub.add_parser("reset")
    flash = sub.add_parser("flash")
    flash.add_argument("--no-reset", action="store_true",
                       help="leave the stick in download mode after a matching read-back")
    for parser_with_bin in (flash, sub.add_parser("verify")):
        parser_with_bin.add_argument("--bin", type=Path, default=DEFAULT_BIN)
    args = parser.parse_args(argv)

    args.port = args.port or find_port()
    check_mac(args.port)
    if args.cmd == "backup":
        dest = BACKUPS / time.strftime("pairing-%Y%m%d-%H%M%S")
        dest.mkdir(parents=True)
        for name, (offset, size) in PARTS.items():
            data = read_region(args.port, offset, size, dest / f"{name}.bin")
            print(f"{name}: {len(data)} bytes, sha256 {hashlib.sha256(data).hexdigest()}")
        print("saved in", dest)
        return 0
    if args.cmd == "dump-store":
        BACKUPS.mkdir(parents=True, exist_ok=True)
        out = BACKUPS / time.strftime("store-%Y%m%d-%H%M%S.bin")
        data = read_region(args.port, *STORE, out)
        print(f"storage: {len(data)} bytes, sha256 {hashlib.sha256(data).hexdigest()}, saved as {out}")
        print(f"list its messages: host/store_dump.py list {out}")
        return 0
    if args.cmd == "reset":
        reset(args.port)
        return 0
    slot = current_slot(args.port)
    if args.cmd == "slot":
        return 0
    image = args.bin.read_bytes()
    length = app_length(image)
    if length != len(image):
        sys.exit(f"{args.bin}: header says {length} bytes, file has {len(image)}")
    if len(image) > SLOT_SIZE:
        sys.exit(f"{args.bin} does not fit a {SLOT_SIZE:#x} slot")
    offset = SLOTS[slot]
    if args.cmd == "flash":
        esptool(args.port, "write-flash", hex(offset), str(args.bin))
    with tempfile.TemporaryDirectory() as tmp:
        back = read_region(args.port, offset, len(image), Path(tmp) / "slot.bin")
    ok = back == image
    print(f"ota_{slot} sha256 {hashlib.sha256(back).hexdigest()}\nfile      sha256 {hashlib.sha256(image).hexdigest()}")
    print("MATCH" if ok else "DIFFERENT")
    if args.cmd == "flash":
        if not ok:
            print("the slot differs from the file: the stick stays in download mode, flash again")
        elif args.no_reset:
            print("the stick stays in download mode (--no-reset): `reset` boots the new app")
        else:
            reset(args.port)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
