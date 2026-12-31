#!/usr/bin/env python3
"""Check an extracted Linux AppImage AppDir for compatibility regressions.

The x64 AppImage is built on Ubuntu 22.04 and must start on Debian 12 as well:
  * Debian 12: glibc 2.36, GLIBCXX 3.4.30
  * Ubuntu 22.04: glibc 2.35, GLIBCXX 3.4.29
The oldest supported target (Ubuntu 22.04) therefore sets the limits passed by
the workflow.

This script scans every ELF file in the AppDir and fails if a required
GLIBC/GLIBCXX symbol version is newer than the limit. It also rejects bundled
GLib/GIO/PCRE2: GLib has to come from the host because the app spawns
/usr/bin/gsettings and nmcli. A bundled GLib would be loaded by those host
tools through LD_LIBRARY_PATH, which breaks symbol lookup on newer
distributions (and an older bundled GLib breaks text scaling on Ubuntu 24.04+).
"""

import argparse
import os
import re
import subprocess
import sys

# GLib and its private dependencies are host libraries. Keep this list in sync
# with the --exclude-library flags and rm lines in create-appimage.sh.
FORBIDDEN_LIBRARY_PREFIXES = (
    "libglib-2.0.so",
    "libgobject-2.0.so",
    "libgio-2.0.so",
    "libgmodule-2.0.so",
    "libgthread-2.0.so",
    "libpcre2-8.so",
)

NEEDED_VERSION_RE = re.compile(r"Name:\s+(GLIBCXX|GLIBC)_([0-9]+(?:\.[0-9]+)+)")


def parse_version(value: str) -> tuple:
    return tuple(int(part) for part in value.split("."))


def read_needed_versions(path: str) -> tuple:
    """Return (glibc_versions, glibcxx_versions) required by an ELF file."""
    try:
        result = subprocess.run(
            ["readelf", "-V", path],
            capture_output=True,
            text=True,
            check=False,
            env={**os.environ, "LC_ALL": "C"},
        )
    except OSError as exc:
        raise RuntimeError(f"cannot run readelf: {exc}") from exc

    output = result.stdout
    marker = "Version needs section"
    start = output.find(marker)
    if start < 0:
        return set(), set()

    block = output[start:]
    end = block.find("Version definition section")
    if end >= 0:
        block = block[:end]

    glibc = set()
    glibcxx = set()
    for family, version in NEEDED_VERSION_RE.findall(block):
        if family == "GLIBCXX":
            glibcxx.add(version)
        else:
            glibc.add(version)
    return glibc, glibcxx


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", help="extracted AppDir (squashfs-root)")
    parser.add_argument("--max-glibc", required=True, help="oldest supported glibc, e.g. 2.35")
    parser.add_argument("--max-glibcxx", help="oldest supported GLIBCXX, e.g. 3.4.29")
    parser.add_argument(
        "--require-liburing",
        action="store_true",
        help="fail unless liburing.so.2 is bundled",
    )
    args = parser.parse_args()

    root = os.path.abspath(args.root)
    if not os.path.isdir(root):
        print(f"ERROR: not a directory: {root}", file=sys.stderr)
        return 2

    max_glibc = parse_version(args.max_glibc)
    max_glibcxx = parse_version(args.max_glibcxx) if args.max_glibcxx else None

    errors = []
    scanned = 0
    highest_glibc = "0"
    highest_glibcxx = "0"
    has_liburing = False

    for dirpath, _dirnames, filenames in os.walk(root):
        for name in filenames:
            path = os.path.join(dirpath, name)
            relative = os.path.relpath(path, root)

            if name.startswith(FORBIDDEN_LIBRARY_PREFIXES):
                errors.append(f"{relative}: host library must not be bundled")

            if os.path.islink(path) or not os.path.isfile(path):
                continue

            if name.startswith("liburing.so"):
                has_liburing = True

            try:
                with open(path, "rb") as handle:
                    magic = handle.read(4)
            except OSError as exc:
                errors.append(f"{relative}: cannot read: {exc}")
                continue
            if magic != b"\x7fELF":
                continue

            scanned += 1
            try:
                glibc, glibcxx = read_needed_versions(path)
            except RuntimeError as exc:
                errors.append(f"{relative}: {exc}")
                continue

            if glibc:
                current = max(glibc, key=parse_version)
                if parse_version(current) > parse_version(highest_glibc):
                    highest_glibc = current
                if parse_version(current) > max_glibc:
                    errors.append(
                        f"{relative}: requires GLIBC_{current} (limit {args.max_glibc})"
                    )

            if glibcxx and max_glibcxx is not None:
                current = max(glibcxx, key=parse_version)
                if parse_version(current) > parse_version(highest_glibcxx):
                    highest_glibcxx = current
                if parse_version(current) > max_glibcxx:
                    errors.append(
                        f"{relative}: requires GLIBCXX_{current} (limit {args.max_glibcxx})"
                    )

    if not os.path.isfile(os.path.join(root, "usr", "bin", "rpi-imager")):
        errors.append("usr/bin/rpi-imager: missing from AppDir")

    if args.require_liburing and not has_liburing:
        errors.append("liburing.so.2: missing from AppDir")

    if errors:
        print("Linux AppImage compatibility check FAILED:", file=sys.stderr)
        for error in errors:
            print(f"  - {error}", file=sys.stderr)
        return 1

    print(f"OK: scanned {scanned} ELF files under {root}")
    print(f"  highest required GLIBC:   {highest_glibc} (limit {args.max_glibc})")
    if max_glibcxx is not None:
        print(f"  highest required GLIBCXX: {highest_glibcxx} (limit {args.max_glibcxx})")
    print("  host libraries: GLib/GIO/PCRE2 not bundled")
    return 0


if __name__ == "__main__":
    sys.exit(main())
