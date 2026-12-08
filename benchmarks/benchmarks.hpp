#ifndef COUNTLY_BENCHMARKS_HPP_
#define COUNTLY_BENCHMARKS_HPP_

#include <string>

namespace bench {

/**
 * Runs the work count scenarios, printing one COUNTLY_WORK line each.
 *
 * @param only: the one scenario to run, or empty for all
 */
void runWorkCounts(const std::string &only);

/**
 * Runs the call cost benchmarks, printing one COUNTLY_BENCH line per iteration.
 *
 * @param only: the one benchmark to run, or empty for all
 */
void runCallCosts(const std::string &only);

} // namespace bench

#endif
