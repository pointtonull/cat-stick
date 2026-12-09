#!/usr/bin/env python3
"""Run ESP-IDF commands for the Voice Stick firmware fork inside Espressif's Docker image (ADR-003).

    host/fw.py build              idf.py -DBOARD=m5stack_stick_s3 build (what upstream's CI runs)
    host/fw.py idf ARGS...        any other idf.py command, e.g. `idf size`
    host/fw.py shell              an interactive shell in the container
    host/fw.py --dry-run build    print the docker command and stop
    host/fw.py --tree DIR build   build another checkout of the fork (a `git clone --local` of a branch)

The repository root is mounted at /app/voicestick. The ESP-IDF project's build/ and
managed_components/ directories are bind-mounted from ~/.local/share/voicestick/fw/, outside
the source tree, so a file-sync tool never copies them. Flashing is not done here: Docker on
macOS cannot reach the USB port, so esptool runs on the host (host/stick.py).

Every tree is mounted at the same /app/voicestick, so the objects ninja keeps in build/ look alike
to it whichever tree compiled them: a build from a fresh clone, whose files are all newer, leaves
objects newer than the main tree's sources, and the main tree's next build keeps them. So a tree
gets a build/ of its own: the first tree to run this script owns `build/` (the name that
`stick.py` flashes from), written in `build.tree`, and any other tree builds in `build-NAME-HASH/`.
To build another branch run THIS script with `--tree DIR`, never the clone's own copy: an older
copy mounts the shared `build/` and brings the stale objects back. managed_components/ stays shared.
"""

import argparse
import hashlib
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


def build_dir(tree, state=STATE, *, claim=False):
    """The host directory that is `tree`'s firmware/build/.

    `state/build` belongs to the tree named in `state/build.tree`; with no such file, or when that
    tree's folder is gone, `tree` takes it over (written only with `claim`). Any other tree gets its
    own `state/build-NAME-HASH`, so its objects never meet another tree's sources.
    """
    marker = state / "build.tree"
    owner = Path(marker.read_text().strip()) if marker.is_file() else None
    if owner is None or not owner.is_dir():
        if claim:
            state.mkdir(parents=True, exist_ok=True)
            marker.write_text(f"{tree}\n")
        return state / "build"
    if owner == tree:
        return state / "build"
    return state / f"build-{tree.name}-{hashlib.sha1(str(tree).encode()).hexdigest()[:8]}"


def docker_command(inner, *, image=IMAGE, interactive=False, tty=False, tree=FORK, build=None):
    """The `docker run` argv that runs `inner` (a list) inside the IDF image, on the source `tree`
    with `build` (default: STATE/build) as its build/."""
    flags = ["--rm", "-e", f"IDF_TARGET={CHIP}", "-w", f"{APP}/firmware"]
    if interactive:
        flags.append("-i")
    if tty:
        flags.append("-t")
    mounts = [
        (tree, APP),
        (build or STATE / "build", f"{APP}/firmware/build"),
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
    parser.add_argument("--tree", type=Path, default=FORK,
                        help="repository root to build (default: the one this script is in)")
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
    tree = args.tree.resolve()
    build = build_dir(tree, STATE, claim=not args.dry_run)
    cmd = docker_command(inner, image=args.image, interactive=args.cmd == "shell" or tty, tty=tty,
                         tree=tree, build=build)
    if args.dry_run:
        print(shlex.join(cmd))
        return 0
    if not (tree / "firmware").is_dir():
        sys.exit(f"no ESP-IDF project at {tree / 'firmware'}")
    for host_dir in (build, STATE / "managed_components"):
        host_dir.mkdir(parents=True, exist_ok=True)
    print(f"fw: tree {tree}, build dir {build}", file=sys.stderr)
    return subprocess.call(cmd)


if __name__ == "__main__":
    sys.exit(main())
