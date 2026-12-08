#!/usr/bin/env python3
"""Compares the sanitizer reports of runs of the base and the head and writes a Markdown report."""
# Reads the reports of Thread Sanitizer (data races and other thread errors), AddressSanitizer (memory errors) and
# LeakSanitizer (leaks). Each report is named by its kind and, for each of its first two stacks, the first SDK function
# on it (namespace cly), so the same report keeps its name when line numbers move. Which reports a run prints depends on
# how its threads met, so each side runs more than once: a report fails the head only when every head run printed it
# and no base run did. Without base runs the head's reports are listed and nothing fails.
#
# usage: sanitizer_report.py --title TITLE [--base LOG [LOG ...]] --head LOG [LOG ...]
# Exit status: 1 when the head has a report that every head run printed and no base run did; 0 otherwise.

import argparse
import re
import sys

ESCAPES = re.compile(r"\x1b\[[0-9;]*m")
TSAN = re.compile(r"WARNING: ThreadSanitizer: (.+?)(?: \(pid=\d+\))?\s*$")
ASAN = re.compile(r"ERROR: AddressSanitizer: (\S+)")
LEAK = re.compile(r"^(Direct|Indirect) leak of \d+ byte\(s\) in \d+ object\(s\) allocated from:")
TSAN_STACK = re.compile(r"^\s{2}\S.*:\s*$")
TSAN_FRAME = re.compile(r"^\s+#\d+ (.+) \S+ \([^()]*\)\s*$")
ASAN_FRAME = re.compile(r"^\s+#\d+ 0x[0-9a-f]+ in (.+?)(?: \S+)?$")
SDK_FUNCTION = re.compile(r"\bcly::")


def frame_of(frames):
    """The stack's first SDK function, else its first frame mentioning countly, else its first frame."""
    for pattern in (SDK_FUNCTION, re.compile("countly", re.IGNORECASE)):
        for frame in frames:
            if pattern.search(frame):
                return frame
    return frames[0] if frames else "unknown"


def reports(path):
    """The names of the sanitizer reports in one run's output."""
    names = set()
    kind = None
    stacks = []
    frame_pattern = TSAN_FRAME

    def close():
        """Names the report being read, if any."""
        if kind is not None:
            places = sorted({frame_of(frames) for frames in stacks[:2] if frames}) or ["unknown"]
            names.add(f"{kind}: {' / '.join(places)}")

    with open(path, encoding="utf-8", errors="replace") as fh:
        for raw in fh:
            line = ESCAPES.sub("", raw.rstrip("\r\n"))
            tsan, asan, leak = TSAN.search(line), ASAN.search(line), LEAK.match(line)
            if tsan or asan or leak:
                close()
                if tsan:
                    kind, frame_pattern, stacks = tsan.group(1), TSAN_FRAME, []
                elif asan:
                    kind, frame_pattern, stacks = asan.group(1), ASAN_FRAME, [[]]
                else:
                    kind, frame_pattern, stacks = f"{leak.group(1).lower()} leak", ASAN_FRAME, [[]]
                continue
            if kind is None:
                continue
            if line.startswith("SUMMARY: ") or line.startswith("=="):
                close()
                kind = None
            elif frame_pattern is TSAN_FRAME and TSAN_STACK.match(line):
                stacks.append([])
            elif frame_pattern is ASAN_FRAME and not line.strip() and stacks and stacks[-1]:
                stacks.append([])
            elif stacks:
                frame = frame_pattern.match(line)
                if frame:
                    stacks[-1].append(frame.group(1))
    close()
    return names


def main():
    """Reads every run of both sides, prints the report and returns the exit status."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--title", required=True, help="the report's heading")
    parser.add_argument("--base", nargs="*", default=[], help="output of each base run")
    parser.add_argument("--head", nargs="+", required=True, help="output of each head run")
    args = parser.parse_args()
    base = [reports(path) for path in args.base]
    head = [reports(path) for path in args.head]
    new = sorted(set.intersection(*head) - set.union(*base)) if base else []
    lines = [f"#### {args.title}" if base else f"#### {args.title}, head alone", ""]
    names = sorted(set.union(*base, *head))
    if names:
        lines += ["| Report | Base runs | Head runs |", "| --- | --- | --- |"]
        for name in names:
            in_base = f"{sum(name in run for run in base)} of {len(base)}" if base else "not run"
            in_head = sum(name in run for run in head)
            mark = " **new**" if name in new else ""
            lines.append(f"| {name.replace('|', '/')}{mark} | {in_base} | {in_head} of {len(head)} |")
        lines.append("")
    if new:
        lines.append(f"{len(new)} new: printed by every head run and by no base run.")
    elif base:
        lines.append("No report the base does not have.")
    else:
        lines.append("The base was not run, so nothing is compared.")
    print("\n".join(lines))
    return 1 if new else 0


if __name__ == "__main__":
    sys.exit(main())
