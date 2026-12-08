#include "support.hpp"

#if defined(__linux__)
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace bench {
namespace instructions {

#if defined(__linux__)
int startCounting() {
  perf_event_attr attributes = perf_event_attr();
  attributes.type = PERF_TYPE_HARDWARE;
  attributes.size = sizeof(attributes);
  attributes.config = PERF_COUNT_HW_INSTRUCTIONS;
  attributes.exclude_kernel = 1;
  attributes.exclude_hv = 1;
  return static_cast<int>(syscall(__NR_perf_event_open, &attributes, 0, -1, -1, 0));
}

void stopCounting(int counter) {
  if (counter >= 0) {
    close(counter);
  }
}

uint64_t countedSoFar(int counter) {
  uint64_t value = 0;
  // the counter is read whole, eight bytes, or not at all
  if (counter < 0 || read(counter, &value, sizeof(value)) != static_cast<ssize_t>(sizeof(value))) { // Flawfinder: ignore
    return 0;
  }
  return value;
}
#else
int startCounting() { return -1; }

void stopCounting(int counter) { (void)counter; }

uint64_t countedSoFar(int counter) {
  (void)counter;
  return 0;
}
#endif

} // namespace instructions
} // namespace bench
