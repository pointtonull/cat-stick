#!/usr/bin/env -S uv run --quiet --script
# /// script
# dependencies = ["pyserial"]
# ///
"""Log the StickS3 USB Serial/JTAG console to a file, without touching DTR/RTS (no reset).

    host/serlog.py PORT OUT.log     (the port: `host/stick.py` finds it the same way, USB id 303A:1001)
Reopens the port when the stick reboots (the USB device disappears for a moment).
"""
import sys
import time

import serial


def main(port: str, out: str) -> None:
    with open(out, "a", buffering=1) as log:
        while True:
            try:
                ser = serial.Serial()
                ser.port = port
                ser.baudrate = 115200
                ser.timeout = 0.5
                ser.dtr = False
                ser.rts = False
                ser.open()
                log.write(f"--- open {time.strftime('%H:%M:%S')}\n")
                while True:
                    line = ser.readline()
                    if line:
                        log.write(f"{time.strftime('%H:%M:%S')} {line.decode('utf-8', 'replace').rstrip()}\n")
            except (serial.SerialException, OSError):
                time.sleep(0.5)


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
