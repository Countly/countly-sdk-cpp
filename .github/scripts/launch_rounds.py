#!/usr/bin/env python3
"""Launches the App impact app's builds in turns and keeps what each launch reports."""
# One launch of each build per round, the order turning every round, so each build sees the same machine state. Each
# build keeps its data folder from launch to launch, as an installed app does, and is launched once first without
# keeping the result. The time to the first screen is measured from just before the process is started to the moment
# the app reports its first screen ready, both on the system clock, the one clock two processes read alike on every
# system. Each kept launch's output goes to <out>/<build>/<round>.log, with a COUNTLY_BENCH line that
# benchmark_results.py reads (bench coldStart).
#
# usage: launch_rounds.py OUT ROUNDS NAME=BINARY [NAME=BINARY ...]

import json
import os
import subprocess
import sys
import tempfile
import time

LIMIT_SECONDS = 120


def launch(binary, folder):
    """Launches the app once and returns its output and its report as one COUNTLY_BENCH entry."""
    started = time.time_ns()
    result = subprocess.run([binary, folder], capture_output=True, text=True, timeout=LIMIT_SECONDS)
    if result.returncode != 0:
        raise RuntimeError(f"{binary} ended with {result.returncode}:\n{result.stdout}{result.stderr}")
    fields = {}
    for line in result.stdout.splitlines():
        if line.startswith("COUNTLY_LAUNCH "):
            fields.update(json.loads(line[len("COUNTLY_LAUNCH "):]))
    if "ready_ns" not in fields or "residentSizeLast_kb" not in fields:
        raise RuntimeError(f"{binary} did not report:\n{result.stdout}{result.stderr}")
    entry = {"bench": "coldStart", "iteration": 1, "timeToInitialDisplay_ms": (fields["ready_ns"] - started) / 1e6,
             "sdkInit_ms": fields["sdkInit_ms"]}
    for key in ("residentSizeLast_kb", "residentSizePeak_kb"):
        if fields.get(key, -1) >= 0:
            entry[key] = fields[key]
    return result.stdout + result.stderr, entry


def main():
    """Launches every build once to set it up, then once per round, and writes the logs."""
    if len(sys.argv) < 4:
        sys.exit("usage: launch_rounds.py OUT ROUNDS NAME=BINARY [NAME=BINARY ...]")
    out, rounds = sys.argv[1], int(sys.argv[2])
    builds = [pair.split("=", 1) for pair in sys.argv[3:]]
    folders = {name: tempfile.mkdtemp(prefix=f"launch-{name}-") for name, _ in builds}
    for name, binary in builds:
        launch(binary, folders[name])
        os.makedirs(os.path.join(out, name), exist_ok=True)
    for round_number in range(1, rounds + 1):
        turn = (round_number - 1) % len(builds)
        for name, binary in builds[turn:] + builds[:turn]:
            output, entry = launch(binary, folders[name])
            with open(os.path.join(out, name, f"{round_number}.log"), "w", encoding="utf-8") as fh:
                fh.write(output)
                fh.write(f"COUNTLY_BENCH {json.dumps(entry)}\n")
        print(f"round {round_number} of {rounds}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
