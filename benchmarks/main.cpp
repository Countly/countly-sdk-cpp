// The C++ SDK's benchmarks: work counts and call costs, printed as COUNTLY_WORK and COUNTLY_BENCH lines that
// .github/scripts/benchmark_results.py reads.
//
// usage: countly-benchmarks [work|calls|all] [NAME]
//   work   the work count scenarios
//   calls  the call cost benchmarks
//   all    both, the default
//   NAME   only the scenario or benchmark of that name
// BENCH_ITERATIONS sets the iterations of each call cost benchmark (10 by default), BENCH_WORK_DIR the folder of the
// SDK's database (the working folder by default).
#include "benchmarks.hpp"
#include "support.hpp"

#include <iostream>

/**
 * Runs the benchmarks the arguments name.
 */
int main(int argc, char **argv) {
  const std::string what = argc > 1 ? argv[1] : "all";
  const std::string only = argc > 2 ? argv[2] : "";
  if (what != "work" && what != "calls" && what != "all") {
    std::cerr << "usage: countly-benchmarks [work|calls|all] [NAME]" << std::endl;
    return 2;
  }
  // SQLite's allocator can only be replaced before SQLite starts, and registering the hooks starts it
  bench::allocations::install();
  bench::work::install();
  if (what != "calls") {
    bench::runWorkCounts(only);
  }
  if (what != "work") {
    bench::runCallCosts(only);
  }
  bench::halt();
  return 0;
}
