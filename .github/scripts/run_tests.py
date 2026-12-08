#!/usr/bin/env python3
"""Runs every test case of the doctest binary in a process of its own, several at a time."""
# Most of the suite's time is spent waiting: a test that stops the SDK waits for its update loop to wake. Running the
# cases side by side cuts the wall time without touching the tests. Each case runs in an empty folder of its own beside
# the binary, so the databases the tests write under fixed names never meet, on the disk the tests always used: on
# Windows runners the system's temporary folder is on a slower disk, where some cases fail even alone. Ports are chosen
# by the system. A case that fails beside the
# others runs again alone, as the whole suite used to run: some cases count on the SDK's update loop not ticking while
# they record, which a loaded machine with slow storage breaks. A case that passes alone is named in a warning; one that
# fails alone fails the run, its output printed whole.
#
# usage: run_tests.py BINARY [--jobs N] [doctest options for every case]
# Exit status: 1 when a case failed or none were found, 0 otherwise.

import argparse
import concurrent.futures
import os
import shutil
import subprocess
import sys
import tempfile
import time

RULE = "=" * 79


def list_cases(binary, extra):
    """The names of the binary's test cases, in the order doctest lists them, each once."""
    output = subprocess.run([binary, "--list-test-cases", "--no-colors=true", *extra], check=True,
                            capture_output=True, text=True).stdout
    lines = output.splitlines()
    heading = next((index for index, line in enumerate(lines) if "listing all test case names" in line), None)
    rules = [index for index, line in enumerate(lines) if line.rstrip() == RULE and heading is not None and index > heading]
    if len(rules) < 2:
        sys.exit(f"run_tests: no test case list in the output of {binary}:\n{output}")
    names = []
    for name in lines[rules[0] + 1:rules[1]]:
        if name not in names:
            names.append(name)
    return names


def escaped(name):
    """The name as a doctest filter, whose commas and backslashes must be escaped."""
    return name.replace("\\", "\\\\").replace(",", "\\,")


def run_case(binary, name, extra):
    """Runs one test case in a folder of its own beside the binary; returns (name, passed, seconds, output)."""
    runs = os.path.join(os.path.dirname(binary), "test-runs")
    os.makedirs(runs, exist_ok=True)
    folder = tempfile.mkdtemp(prefix="case-", dir=runs)
    started = time.monotonic()
    try:
        result = subprocess.run([binary, f"--test-case={escaped(name)}", "--no-colors=true", *extra], cwd=folder,
                                capture_output=True, text=True, errors="replace")
        output = result.stdout + result.stderr
        passed = result.returncode == 0 and "test cases: 0 " not in output
    finally:
        shutil.rmtree(folder, ignore_errors=True)
    return name, passed, time.monotonic() - started, output


def main():
    """Lists the cases, runs them side by side and reports."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", help="the doctest test binary")
    parser.add_argument("--jobs", type=int, default=2 * (os.cpu_count() or 2), help="cases run at the same time")
    args, extra = parser.parse_known_args()
    binary = os.path.abspath(args.binary)
    names = list_cases(binary, extra)
    if not names:
        print("run_tests: no test cases found")
        return 1
    print(f"Running {len(names)} test cases, {args.jobs} at a time", flush=True)
    started = time.monotonic()
    failed = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as pool:
        futures = [pool.submit(run_case, binary, name, extra) for name in names]
        for future in concurrent.futures.as_completed(futures):
            name, passed, seconds, output = future.result()
            print(f"{'passed' if passed else 'FAILED'} {seconds:6.1f} s  {name}", flush=True)
            if not passed:
                failed.append((name, output))
    still_failed = []
    for name, first_output in failed:
        _, passed, seconds, output = run_case(binary, name, extra)
        if passed:
            print(f"::warning::Test case failed beside the others and passed alone in {seconds:.1f} s: {name}")
            continue
        still_failed.append(name)
        print(f"::group::Output of the failed test case: {name}")
        print(first_output)
        print("----- run again alone -----")
        print(output)
        print("::endgroup::")
        print(f"::error::Test case failed, also alone: {name}")
    print(f"{len(names) - len(still_failed)} of {len(names)} test cases passed in {time.monotonic() - started:.0f} s"
          f" ({len(failed) - len(still_failed)} only when run alone)")
    return 1 if still_failed else 0


if __name__ == "__main__":
    sys.exit(main())
