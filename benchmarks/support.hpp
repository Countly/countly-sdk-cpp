#ifndef COUNTLY_BENCHMARKS_SUPPORT_HPP_
#define COUNTLY_BENCHMARKS_SUPPORT_HPP_

#include "countly.hpp"
#include "nlohmann/json.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define COUNTLY_BENCH_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define COUNTLY_BENCH_SANITIZER 1
#endif
#endif

namespace bench {

/**
 * The server every benchmark talks to: an HTTP client given to the SDK with setHTTPClient() that answers at once, as
 * every Countly SDK's benchmarks answer. Remote config gets {"benchmark_key":"value","benchmark_flag":true}, the SDK
 * behavior settings {}, every other request {"result":"Success"}. While offline every request fails as if no answer
 * arrived, so queued requests stay queued.
 */
namespace server {

/**
 * Answers one request of the SDK.
 *
 * @param use_post: whether the SDK sends it as POST
 * @param url: the URL the SDK sends it to, with the query of a GET request
 * @param data: the body of a POST request
 * @return the answer
 */
cly::HTTPResponse answer(bool use_post, const std::string &url, const std::string &data);

/**
 * Turns the network off, so that every request fails, or on again.
 *
 * @param offline: true to fail every request
 */
void setOffline(bool offline);

/**
 * How many requests of a kind were answered since the start of the process, failed ones included.
 *
 * @param kind: "rc" for remote config, "sc" for the SDK behavior settings, "hc" for the health check, "i" for every
 *              other request
 * @return the count
 */
long answered(const std::string &kind);

/**
 * How many requests were answered with success since the start of the process.
 *
 * @return the count
 */
long delivered();

/**
 * How many requests the SDK is sending at this moment.
 *
 * @return the count
 */
long inFlight();
} // namespace server

/**
 * Exact counts of the work the SDK does, taken from SQLite on every connection the SDK opens: rows it writes to its
 * store and their text, requests it adds to the request queue and their text, and requests the server answered.
 * Bytes are those of the text with percent-encoding undone and each run of digits, hexadecimal address or UUID
 * counted as one byte, so timestamps, durations, generated IDs and memory addresses do not move them.
 */
namespace work {

/**
 * The counts of one scenario.
 */
struct Counts {
  long storage_writes = 0;
  long storage_bytes = 0;
  long requests_queued = 0;
  long request_bytes = 0;
  long requests_sent = 0;
};

/**
 * Registers the SQLite hooks for every connection opened from now on. Call it once, before the SDK starts.
 */
void install();

/**
 * Starts counting from zero.
 */
void reset();

/**
 * The counts since the last reset().
 *
 * @return the counts
 */
Counts counts();

/**
 * The bytes a text counts for: percent-encoding undone, each run of digits, hexadecimal address or UUID one byte.
 *
 * @param text: request or stored text
 * @return the byte count
 */
long normalizedBytes(const std::string &text);
} // namespace work

/**
 * Counts the allocations of the calling thread, C++ allocations and SQLite's, while counting is on. Off in builds
 * with a sanitizer, which brings its own allocator.
 */
namespace allocations {

/**
 * Routes SQLite's allocations through the counter. Call it once, before SQLite is first used.
 */
void install();

/**
 * Whether this build counts allocations.
 *
 * @return false in a sanitizer build
 */
bool available();

/**
 * Starts counting the calling thread's allocations from zero.
 */
void start();

/**
 * Stops counting.
 *
 * @return the calling thread's allocations since start()
 */
long stop();
} // namespace allocations

/**
 * The calling thread's count of CPU instructions retired in user space, where the machine lets a process read its
 * performance counters (Linux with perf events; not on most virtual machines). Implemented per platform in
 * instruction_counter.cpp.
 */
namespace instructions {

/**
 * Opens the calling thread's instruction counter.
 *
 * @return its descriptor, -1 where there is none
 */
int open();

/**
 * Closes a counter open() opened.
 *
 * @param descriptor: the counter, or -1
 */
void close(int descriptor);

/**
 * Reads a counter.
 *
 * @param descriptor: the counter, or -1
 * @return the instructions retired since it was opened, 0 when it cannot be read
 */
uint64_t count(int descriptor);
} // namespace instructions

/**
 * The calling thread's instruction counter, open while the object lives.
 */
class InstructionCounter {
public:
  InstructionCounter();
  ~InstructionCounter();
  InstructionCounter(const InstructionCounter &) = delete;
  InstructionCounter &operator=(const InstructionCounter &) = delete;

  /**
   * Whether the counter works on this machine.
   *
   * @return true when count() returns counts
   */
  bool available() const;

  /**
   * The instructions retired since the counter was opened.
   *
   * @return the count, 0 when not available
   */
  uint64_t count() const;

private:
  int descriptor;
};

/**
 * Prints one result line, "<tag> <json>", and flushes it.
 *
 * @param tag: COUNTLY_BENCH or COUNTLY_WORK
 * @param fields: the result fields
 */
void emit(const std::string &tag, const nlohmann::json &fields);

/**
 * Sleeps.
 *
 * @param milliseconds: how long
 */
void pause(int milliseconds);

/**
 * Waits until the condition holds, checking every millisecond.
 *
 * @param condition: what to wait for
 * @param limit_ms: the longest wait
 * @return whether the condition held in time
 */
bool waitFor(const std::function<bool()> &condition, int limit_ms = 30000);

/**
 * Waits until the SDK has no request in flight, then a little longer, so that work it handed to its threads ends.
 */
void settle();

/**
 * A path in the benchmark's working folder.
 *
 * @param name: file name
 * @return the path
 */
std::string path(const std::string &name);

/**
 * Removes the SDK's database, so that the next start finds an empty store.
 */
void removeDatabase();

/**
 * Destroys every SDK instance, waiting for their threads to end.
 */
void halt();

/**
 * Configures the default SDK instance as every benchmark does, before start(): the benchmark server, a fixed device
 * ID and metrics, the database in the working folder, manual sessions, and an update loop that ticks only once a
 * minute and wakes at once on stop, so that halting an instance does not wait out its sleep. With BENCH_LOG set, the
 * SDK's log goes to standard error.
 *
 * @param countly: the SDK instance
 */
void configure(cly::Countly &countly);

/**
 * Starts the SDK configured by configure(), and waits until the update loop has sent its health check and the SDK
 * is idle, so that what follows is not mixed with the start.
 *
 * @param countly: the SDK instance
 * @param offline: whether the network is off from the start
 */
void startQuietly(cly::Countly &countly, bool offline);

/**
 * Queues requests with one call each, a user property change, while the network is off; the requests stay queued.
 *
 * @param countly: the started SDK instance
 * @param count: how many
 * @param label: a value that tells these requests apart
 */
void queueRequests(cly::Countly &countly, int count, const std::string &label);

/**
 * The number of iterations of each timed benchmark, BENCH_ITERATIONS or 10.
 *
 * @return the count
 */
int iterations();

/**
 * Nanoseconds of a monotonic clock.
 *
 * @return the time
 */
inline uint64_t nanoseconds() { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

} // namespace bench

#endif
