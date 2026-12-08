#!/usr/bin/env bash
# Runs the benchmarks built against the base SDK and against the head SDK, interleaved, so that each round of the two
# sees the same machine at the same minute. The order flips every round, so neither side always runs first. Each run
# starts in an empty folder of its own and its output goes to <out>/<side>/<round>.log.
#   $1 the base build's countly-benchmarks binary, or "-" to run the head alone
#   $2 the head build's countly-benchmarks binary
#   $3 output directory
#   $4 number of rounds
# BENCH_ITERATIONS is passed on to the benchmarks. WORK_ROUNDS is how many rounds count work as well (every round when
# unset); the counts are exact, so later rounds only time the calls. RUN_LIMIT is the seconds one run may take (900 when
# unset). SANITIZER_RUN set to 1 keeps the output of a run that ends with a sanitizer's exit status instead of retrying.
set -euo pipefail
base_build=$1
head_build=$2
out=$3
rounds=$4

# Runs one side once in a new empty folder and keeps its output in <out>/<side>/<round>.log. A run that fails or times
# out is tried once more; a sanitizer run's output is kept as it is.
#   $1 side name, $2 binary, $3 round number
run_side() {
  local log="$out/$1/$3.log"
  local what=all
  if [ -n "${WORK_ROUNDS:-}" ] && [ "$3" -gt "$WORK_ROUNDS" ]; then what=calls; fi
  mkdir -p "$out/$1"
  for attempt in 1 2; do
    local folder
    folder=$(mktemp -d)
    local status=0
    (cd "$folder" && BENCH_WORK_DIR="$folder" timeout "${RUN_LIMIT:-900}" "$2" "$what") > "$log" 2>&1 || status=$?
    rm -rf "$folder"
    if [ "$status" -eq 0 ] || { [ "${SANITIZER_RUN:-0}" = 1 ] && [ "$status" -ne 124 ]; }; then
      echo "round $3 $1: $(grep -c 'COUNTLY_BENCH' "$log") timings, $(grep -c 'COUNTLY_WORK' "$log") work counts, exit $status"
      return 0
    fi
    tail -n 20 "$log"
    echo "::warning::The $1 benchmarks did not finish in round $3, attempt $attempt (exit $status)"
  done
  echo "::error::The $1 benchmarks failed twice in round $3"
  exit 1
}

for round in $(seq 1 "$rounds"); do
  if [ "$base_build" = "-" ]; then
    run_side head "$head_build" "$round"
  elif [ $((round % 2)) -eq 1 ]; then
    run_side base "$base_build" "$round"
    run_side head "$head_build" "$round"
  else
    run_side head "$head_build" "$round"
    run_side base "$base_build" "$round"
  fi
done
