#!/usr/bin/env python3
"""Firmware version tool: reset, bump, or pack the OTA image (and show the current version).

    python3 tools/version.py show      # current version + whether all files agree (default)
    python3 tools/version.py bump      # 1.1 (number 1) -> 1.2 (number 2)
    python3 tools/version.py reset     # back to 1.0 (number 0), everywhere
    python3 tools/version.py pack      # ota_image_tool.py for the CURRENT version

With no verb it runs `show`, so a stray invocation never changes anything.

The version lives in several places that must agree:
  CMakeLists.txt       PROJECT_VER "1.N" and PROJECT_VER_NUMBER N
  sdkconfig.defaults   CONFIG_DEVICE_SOFTWARE_VERSION_NUMBER=N
  sdkconfig            same key (generated and gitignored - used only if present)
  README.md            the ota_image_tool example (-vn N -vs "1.N", the .ota name)
                       and the "builds as version 1.N (...=N)" sentence

show   prints the version and every value found; exit status 1 if they disagree
       (numbers differ, strings differ, or the string is not "<major>.<number>").
bump   reads all of them first. If they disagree it says why and exits without
       touching any file. --force overrides that: CMakeLists.txt is then treated
       as the truth and every other place is rewritten from it.
reset  sets every place to 1.0 / 0 instead of bumping. It does not need the
       current version to be consistent (rewriting all of them is the point, so
       it can also repair an inconsistent state).
pack   does not bump: the image must wrap a build made with the version that is
       already in the files. It checks that build/<project>.bin really carries
       that version string (catches wrapping a stale build) and runs
       ota_image_tool.py, which only exists inside the esp-matter container.
"""
import argparse
import os
import re
import struct
import subprocess
import sys
from pathlib import Path

DEFAULT_OTA_TOOL = "/opt/espressif/esp-matter/connectedhomeip/connectedhomeip/src/app/ota_image_tool.py"
DEFAULT_VENDOR = "0xFFF1"
OTA_NAME_PREFIX = "water-level-sensor"
VER = r"\d+(?:\.\d+)*"

# (file, optional, regex). Named groups: s = version string, n = version number.
SPECS = [
    ("CMakeLists.txt", False, rf'^set\(PROJECT_VER "(?P<s>{VER})"\)'),
    ("CMakeLists.txt", False, r"^set\(PROJECT_VER_NUMBER (?P<n>\d+)\)"),
    ("sdkconfig.defaults", False, r"^CONFIG_DEVICE_SOFTWARE_VERSION_NUMBER=(?P<n>\d+)"),
    ("sdkconfig", True, r"^CONFIG_DEVICE_SOFTWARE_VERSION_NUMBER=(?P<n>\d+)"),
    ("README.md", False, rf'-vn (?P<n>\d+) -vs "(?P<s>{VER})"'),
    ("README.md", False, rf"{OTA_NAME_PREFIX}-v(?P<s>{VER})\.ota"),
    ("README.md", False, rf"builds as version (?P<s>{VER}) \(`CONFIG_DEVICE_SOFTWARE_VERSION_NUMBER=(?P<n>\d+)`"),
]


def find_root(arg):
    return Path(arg).resolve() if arg else Path(__file__).resolve().parent.parent


def read_versions(root):
    """Return (found, problems): found = [(where, kind, value)], problems = [str]."""
    found, problems = [], []
    for name, optional, rx in SPECS:
        path = root / name
        if not path.exists():
            if not optional:
                problems.append(f"{name}: file not found")
            continue
        matches = list(re.finditer(rx, path.read_text(), re.MULTILINE))
        if not matches:
            problems.append(f"{name}: expected pattern not found: {rx}")
            continue
        for m in matches:
            for group, kind in (("s", "string"), ("n", "number")):
                if group in m.groupdict() and m.group(group) is not None:
                    found.append((name, kind, m.group(group)))
    return found, problems


def check_consistency(found, problems):
    """Return a list of reasons the version is not consistent (empty = consistent)."""
    reasons = list(problems)
    def where(kind):
        by_value = {}
        for name, k, v in found:
            if k == kind:
                by_value.setdefault(v, [])
                if name not in by_value[v]:
                    by_value[v].append(name)
        return by_value

    numbers, strings = where("number"), where("string")
    for label, by_value in (("numbers", numbers), ("strings", strings)):
        if len(by_value) > 1:
            parts = [f"{v} ({', '.join(files)})" for v, files in by_value.items()]
            reasons.append(f"version {label} differ: " + " vs ".join(parts))
    if len(numbers) == 1 and len(strings) == 1:
        number, string = next(iter(numbers)), next(iter(strings))
        if string.split(".")[-1] != number:
            reasons.append(f'version string "{string}" does not end in the version number {number}')
    return reasons


def print_table(found):
    for where, kind, value in found:
        print(f"    {where:20} {kind:7} {value}", file=sys.stderr)


def current_from_cmake(root):
    text = (root / "CMakeLists.txt").read_text()
    s = re.search(rf'^set\(PROJECT_VER "({VER})"\)', text, re.MULTILINE)
    n = re.search(r"^set\(PROJECT_VER_NUMBER (\d+)\)", text, re.MULTILINE)
    if not s or not n:
        sys.exit("CMakeLists.txt: cannot read PROJECT_VER / PROJECT_VER_NUMBER even with --force")
    return s.group(1), int(n.group(1))


def replace_groups(text, rx, values):
    """Replace the named groups of every match of rx with values[name]."""
    def sub(m):
        out, pos, base = [], 0, m.start()
        spans = sorted((m.span(g), g) for g in values if g in m.groupdict() and m.group(g) is not None)
        for (a, b), g in spans:
            out.append(m.group(0)[pos:a - base])
            out.append(values[g])
            pos = b - base
        out.append(m.group(0)[pos:])
        return "".join(out)
    return re.sub(rx, sub, text, flags=re.MULTILINE)


def bump(root, force, reset=False):
    found, problems = read_versions(root)
    reasons = check_consistency(found, problems)
    if reasons and not force and not reset:
        print("The current version is not consistent, nothing was changed:", file=sys.stderr)
        for r in reasons:
            print(f"  - {r}", file=sys.stderr)
        print("  values found:", file=sys.stderr)
        print_table(found)
        print("Fix the files by hand, `reset`, or re-run `bump --force` to rewrite everything from CMakeLists.txt.",
              file=sys.stderr)
        return 1
    if reasons:
        why = "reset" if reset and not force else "--force"
        print(f"NOTE: version was not consistent, continuing because of {why}:")
        for r in reasons:
            print(f"  - {r}")

    try:
        old_string, old_number = current_from_cmake(root)
    except SystemExit:
        if not reset:
            raise
        old_string, old_number = "?", "?"
    if reset:
        new_number, new_string = 0, "1.0"
    else:
        new_number = old_number + 1
        new_string = f"{old_string.rsplit('.', 1)[0]}.{new_number}"

    # Compute every new file content first, write only if all of that worked.
    new_texts = {}
    for name, optional, rx in SPECS:
        path = root / name
        if not path.exists():
            continue
        text = new_texts.get(name, path.read_text())
        new_texts[name] = replace_groups(text, rx, {"s": new_string, "n": str(new_number)})
    for name, text in new_texts.items():
        (root / name).write_text(text)

    print(f"Version {old_string} (number {old_number}) -> {new_string} (number {new_number})"
          + (" [reset]" if reset else ""))
    for name in new_texts:
        print(f"  updated {name}")
    print("Next: build, then `python3 tools/version.py pack` for the .ota image.")
    return 0


def kconfig_value(root, key):
    for name in ("sdkconfig", "sdkconfig.defaults"):
        path = root / name
        if path.exists():
            m = re.search(rf"^{key}=(\S+)", path.read_text(), re.MULTILINE)
            if m:
                return m.group(1).strip('"')
    return None


def app_version_in_bin(path):
    """The version string PROJECT_VER put into the image's esp_app_desc_t, or None."""
    with open(path, "rb") as f:
        head = f.read(96)
    # 24 byte image header + 8 byte first segment header, then esp_app_desc_t:
    # magic(4) secure_version(4) reserved(8) version[32].
    if len(head) < 80 or struct.unpack_from("<I", head, 32)[0] != 0xABCD5432:
        return None
    return head[48:80].split(b"\0", 1)[0].decode("ascii", "replace")


def pack(root, force, tool, output):
    found, problems = read_versions(root)
    reasons = check_consistency(found, problems)
    if reasons and not force:
        print("The current version is not consistent, no image was packed:", file=sys.stderr)
        for r in reasons:
            print(f"  - {r}", file=sys.stderr)
        print_table(found)
        print("Fix the files, or re-run with `pack --force` to use CMakeLists.txt's values.", file=sys.stderr)
        return 1

    string, number = current_from_cmake(root)
    product = kconfig_value(root, "CONFIG_DEVICE_PRODUCT_ID")
    if not product:
        print("CONFIG_DEVICE_PRODUCT_ID not found in sdkconfig / sdkconfig.defaults", file=sys.stderr)
        return 2
    vendor = kconfig_value(root, "CONFIG_DEVICE_VENDOR_ID") or DEFAULT_VENDOR

    m = re.search(r"^project\(([^)\s]+)\)", (root / "CMakeLists.txt").read_text(), re.MULTILINE)
    binary = root / "build" / f"{m.group(1) if m else 'water-level-sensor'}.bin"
    if not binary.exists():
        print(f"{binary} not found - build first (idf.py build)", file=sys.stderr)
        return 2
    built = app_version_in_bin(binary)
    if built != string:
        msg = (f"{binary.name} carries version {built!r}, the files say {string!r} - "
               "it looks like a stale build (rebuild after bumping)")
        if not force:
            print(msg + ". Use `pack --force` to wrap it anyway.", file=sys.stderr)
            return 1
        print("WARNING: " + msg)

    tool = tool or os.environ.get("OTA_IMAGE_TOOL") or DEFAULT_OTA_TOOL
    if not Path(tool).exists():
        print(f"ota_image_tool.py not found at {tool}\n"
              "It lives inside the esp-matter container; run this there, or pass --ota-tool / set OTA_IMAGE_TOOL.",
              file=sys.stderr)
        return 2

    out = Path(output) if output else root / f"{OTA_NAME_PREFIX}-v{string}.ota"
    cmd = [sys.executable, tool, "create", "-v", vendor, "-p", product, "-vn", str(number),
           "-vs", string, "-da", "sha256", str(binary), str(out)]
    print("Running:", " ".join(cmd))
    return subprocess.run(cmd).returncode


def show(root, short):
    found, problems = read_versions(root)
    reasons = check_consistency(found, problems)
    strings = {v for _, k, v in found if k == "string"}
    numbers = {v for _, k, v in found if k == "number"}
    if short:
        if reasons:
            print("inconsistent: " + "; ".join(reasons), file=sys.stderr)
            return 1
        print(f"{next(iter(strings))} ({next(iter(numbers))})")
        return 0
    if not reasons:
        print(f"Version {next(iter(strings))} (number {next(iter(numbers))}) - consistent in all files")
    else:
        print("Version is NOT consistent:")
        for r in reasons:
            print(f"  - {r}")
    print("  values found:")
    for where, kind, value in found:
        print(f"    {where:20} {kind:7} {value}")
    return 1 if reasons else 0


def main():
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--root", default=argparse.SUPPRESS,
                        help="project root (default: the directory above tools/)")

    ap = argparse.ArgumentParser(prog="version.py", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", help="project root (default: the directory above tools/)")
    sub = ap.add_subparsers(dest="verb", metavar="{reset,bump,pack,show}")

    p_show = sub.add_parser("show", aliases=["check", "status"], parents=[common],
                            help="print the current version and whether all files agree (default)")
    p_show.add_argument("--short", action="store_true", help='print just "1.1 (1)"; exit 1 if inconsistent')

    p_bump = sub.add_parser("bump", parents=[common], help="increase the version in every file")
    p_bump.add_argument("--force", action="store_true",
                        help="proceed even if the version is not consistent (CMakeLists.txt wins)")

    sub.add_parser("reset", parents=[common], help="set the version to 1.0 (number 0) everywhere")

    p_pack = sub.add_parser("pack", parents=[common],
                              help="run ota_image_tool.py on build/<project>.bin for the current version")
    p_pack.add_argument("--force", action="store_true",
                          help="proceed even if the version is inconsistent or the build looks stale")
    p_pack.add_argument("--ota-tool",
                          help=f"path to ota_image_tool.py (default: $OTA_IMAGE_TOOL or {DEFAULT_OTA_TOOL})")
    p_pack.add_argument("--output", help="output .ota path (default: <root>/water-level-sensor-v<version>.ota)")

    args = ap.parse_args()
    verb = {"check": "show", "status": "show"}.get(args.verb, args.verb) or "show"
    root = find_root(getattr(args, "root", None))

    if verb == "show":
        sys.exit(show(root, getattr(args, "short", False)))
    if verb == "bump":
        sys.exit(bump(root, args.force))
    if verb == "reset":
        sys.exit(bump(root, False, reset=True))
    sys.exit(pack(root, args.force, args.ota_tool, args.output))


if __name__ == "__main__":
    main()
