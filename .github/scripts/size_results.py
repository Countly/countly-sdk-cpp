#!/usr/bin/env python3
"""Measures what a built SDK library adds to an app and writes it in the result format perf_report.py reads."""
# For each ELF shared library: its size once every symbol is stripped, the size of its code, of its read-only data
# (log text and other constants), of its writable data, and of its exception and unwind tables, and how many
# functions and classes (vtables) it defines. Every value is exact and none depends on the folder the library was built
# in, so builds of the base and the head compare byte for byte. Needs binutils (strip, readelf, nm).
#
# usage: size_results.py --out FILE NAME=LIBRARY [NAME=LIBRARY ...]

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile

UNWIND_SECTIONS = (".eh_frame", ".eh_frame_hdr", ".gcc_except_table")


def run(*args):
    """Runs a command and returns its standard output."""
    return subprocess.run(args, check=True, capture_output=True, text=True).stdout


def sections(library):
    """Every allocated section of the library as {name: (size, flags, type)}."""
    found = {}
    lines = run("readelf", "-W", "-S", library).splitlines()
    pattern = re.compile(r"^\s*\[\s*\d+\]\s+(\S+)\s+(\S+)\s+[0-9a-f]+\s+[0-9a-f]+\s+([0-9a-f]+)\s+[0-9a-f]+\s+([A-Za-z]*)")
    for line in lines:
        match = pattern.match(line)
        if match:
            name, kind, size, flags = match.group(1), match.group(2), int(match.group(3), 16), match.group(4)
            if "A" in flags:
                found[name] = (size, flags, kind)
    return found


def measure(name, library):
    """The size entries of one library, named <name>.<metric>."""
    with tempfile.TemporaryDirectory() as work:
        stripped = os.path.join(work, "stripped")
        subprocess.run(["strip", "--strip-all", "-o", stripped, library], check=True, capture_output=True)
        stripped_bytes = os.path.getsize(stripped)
    found = sections(library)
    if not found:
        sys.exit(f"size_results: no sections read from {library}")
    code = found.get(".text", (0, "", ""))[0]
    rodata = sum(size for section, (size, flags, _) in found.items()
                 if section.startswith(".rodata") and "W" not in flags)
    data = sum(size for section, (size, flags, kind) in found.items()
               if "W" in flags and kind != "NOBITS")
    unwind = sum(found.get(section, (0, "", ""))[0] for section in UNWIND_SECTIONS)
    symbols = run("nm", "-D", "--defined-only", library).splitlines()
    functions = sum(1 for line in symbols if re.search(r" [TW] ", line))
    classes = sum(1 for line in symbols if re.search(r" [VDdRr] _ZTV", line))

    def entry(metric, unit, value):
        """One exact count, lower is better."""
        return {"metric": f"{name}.{metric}", "unit": unit, "better": "lower", "value": value}

    return [
        entry("binary_bytes", "bytes", stripped_bytes),
        entry("code_bytes", "bytes", code),
        entry("rodata_bytes", "bytes", rodata),
        entry("data_bytes", "bytes", data),
        entry("unwind_bytes", "bytes", unwind),
        entry("functions", "", functions),
        entry("classes", "", classes),
    ]


def main():
    """Parses the arguments and writes the entries of every library to the output file."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, help="result file to write")
    parser.add_argument("libraries", nargs="+", metavar="NAME=LIBRARY", help="a name for the entries and the library")
    args = parser.parse_args()
    entries = []
    for pair in args.libraries:
        name, sep, library = pair.partition("=")
        if not sep or not os.path.isfile(library):
            sys.exit(f"size_results: expected NAME=LIBRARY with an existing library, got {pair}")
        entries += measure(name, library)
    with open(args.out, "w", encoding="utf-8") as fh:
        json.dump(entries, fh, indent=2)
    return 0


if __name__ == "__main__":
    sys.exit(main())
