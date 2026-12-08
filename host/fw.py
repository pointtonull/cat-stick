#!/usr/bin/env python3
"""Run ESP-IDF commands for the Voice Stick firmware fork inside Espressif's Docker image (ADR-003).

    host/fw.py build              idf.py -DBOARD=m5stack_stick_s3 build (what upstream's CI runs)
    host/fw.py idf ARGS...        any other idf.py command, e.g. `idf size`
    host/fw.py shell              an interactive shell in the container
    host/fw.py --dry-run build    print the docker command and stop

The repository root is mounted at /app/voicestick. The ESP-IDF project's build/ and
managed_components/ directories are bind-mounted from ~/.local/share/voicestick/fw/, outside
the source tree, so a file-sync tool never copies them. Flashing is not done here: Docker on
macOS cannot reach the USB port, so esptool runs on the host (host/stick.py).
"""

import argparse
import os
import shlex
import subprocess
import sys
from pathlib import Path

FORK = Path(__file__).resolve().parent.parent  # the repository root; the ESP-IDF project is FORK/firmware
STATE = Path.home() / ".local/share/voicestick/fw"
IMAGE = os.environ.get("FW_IMAGE", "espressif/idf:release-v6.1")
BOARD = "m5stack_stick_s3"
CHIP = "esp32s3"
APP = "/app/voicestick"
# The CI action marks every directory safe for git before it runs the command; so do we.
WRAP = 'git config --global --add safe.directory "*" && exec "$@"'


def docker_command(inner, *, image=IMAGE, interactive=False, tty=False):
    """The `docker run` argv that runs `inner` (a list) inside the IDF image."""
    flags = ["--rm", "-e", f"IDF_TARGET={CHIP}", "-w", f"{APP}/firmware"]
    if interactive:
        flags.append("-i")
    if tty:
        flags.append("-t")
    mounts = [
        (FORK, APP),
        (STATE / "build", f"{APP}/firmware/build"),
        (STATE / "managed_components", f"{APP}/firmware/managed_components"),
    ]
    for host, guest in mounts:
        flags += ["-v", f"{host}:{guest}"]
    return ["docker", "run", *flags, image, "/bin/bash", "-c", WRAP, "fw", *inner]


def main(argv=None):
    parser = argparse.ArgumentParser(description=(__doc__ or "").split("\n\n")[0])
    parser.add_argument("--dry-run", action="store_true", help="print the docker command, do not run it")
    parser.add_argument("--board", default=BOARD, help=f"board for `build` (default {BOARD})")
    parser.add_argument("--image", default=IMAGE, help=f"Docker image (default {IMAGE})")
    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("build", help="idf.py build")
    sub.add_parser("idf", help="run idf.py with every argument after `idf`")
    sub.add_parser("shell", help="interactive shell in the container")
    argv = sys.argv[1:] if argv is None else list(argv)
    # argparse's REMAINDER chokes on a leading option (`idf --version`): split before parsing.
    rest = []
    if "idf" in argv:
        cut = argv.index("idf") + 1
        argv, rest = argv[:cut], argv[cut:]
    args = parser.parse_args(argv)

    if args.cmd == "build":
        inner = ["idf.py", f"-DBOARD={args.board}", "build"]
    elif args.cmd == "idf":
        inner = ["idf.py", *rest]
    else:
        inner = ["/bin/bash"]
    tty = sys.stdout.isatty() and sys.stdin.isatty()
    cmd = docker_command(inner, image=args.image, interactive=args.cmd == "shell" or tty, tty=tty)
    if args.dry_run:
        print(shlex.join(cmd))
        return 0
    for sub_dir in ("build", "managed_components"):
        (STATE / sub_dir).mkdir(parents=True, exist_ok=True)
    if not (FORK / "firmware").is_dir():
        sys.exit(f"no ESP-IDF project at {FORK / 'firmware'}")
    return subprocess.call(cmd)


if __name__ == "__main__":
    sys.exit(main())
