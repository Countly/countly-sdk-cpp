// What public SDK calls cost the thread that makes them, called as an app calls them.
//
// Each benchmark runs its body BENCH_ITERATIONS times (10 by default; CI drops the first as warm-up) and prints one
// "COUNTLY_BENCH {json}" line per iteration, per call: the wall time across the body and, where the machine counts
// them, the calling thread's instructions. Then it runs the body once more counting the calling thread's allocations,
// apart from the timed iterations because counting slows every allocation. The benchmark names are the ones every
// Countly SDK uses. Calls that only record and queue run offline; downloads and sends run online.
#include "benchmarks.hpp"
#include "support.hpp"

#include <cstdio>
#include <fstream>
#include <iostream>

using cly::Countly;
using cly::Event;

namespace {
const int FULL_QUEUE = 1000;

/**
 * Runs body, which makes the given number of calls, once per iteration between prepare and cleanup, both untimed,
 * and prints what one call cost; then once more, counting allocations.
 *
 * @param name: benchmark name
 * @param calls: calls the body makes
 * @param calling_thread: false for a body that waits for other threads, whose own allocations would measure the wait
 * @param prepare: untimed, before each run of the body
 * @param cleanup: untimed, after each run of the body
 * @param body: the timed calls
 */
void measure(const std::string &name, int calls, bool calling_thread, const std::function<void()> &prepare, const std::function<void()> &cleanup, const std::function<void()> &body) {
  const int counter = bench::instructions::startCounting();
  const bool counts_instructions = calling_thread && bench::instructions::countedSoFar(counter) > 0;
  const int iterations = bench::iterations();
  for (int iteration = 0; iteration < iterations; iteration++) {
    prepare();
    bench::pause(50);
    const uint64_t start = bench::nanoseconds();
    const uint64_t instructions_start = bench::instructions::countedSoFar(counter);
    body();
    const uint64_t instructions_end = bench::instructions::countedSoFar(counter);
    const uint64_t end = bench::nanoseconds();
    bench::settle();
    cleanup();
    nlohmann::json fields = {{"bench", name}, {"iteration", iteration}, {"time_ns", static_cast<double>(end - start) / calls}};
    if (counts_instructions) {
      fields["instructions"] = static_cast<double>(instructions_end - instructions_start) / calls;
    }
    bench::emit("COUNTLY_BENCH", fields);
  }
  bench::instructions::stopCounting(counter);
  if (!calling_thread || !bench::allocations::available()) {
    return;
  }
  prepare();
  bench::pause(50);
  bench::allocations::start();
  body();
  const long allocations = bench::allocations::stop();
  bench::settle();
  cleanup();
  bench::emit("COUNTLY_BENCH", {{"bench", name}, {"iteration", iterations}, {"allocations", static_cast<double>(allocations) / calls}});
}

/**
 * The same, for calls that need no preparation or cleanup.
 */
void measure(const std::string &name, int calls, const std::function<void()> &body) {
  measure(name, calls, true, [] {}, [] {}, body);
}

/**
 * Copies a file.
 *
 * @param from: the file to copy
 * @param to: the copy, replaced if it exists
 */
void copyFile(const std::string &from, const std::string &to) {
  std::ifstream in(from, std::ios::binary);
  std::ofstream out(to, std::ios::binary | std::ios::trunc);
  out << in.rdbuf();
  if (!in.good() || !out.good()) {
    std::cerr << "could not copy " << from << " to " << to << std::endl;
    std::exit(1);
  }
}

/**
 * Starts a new SDK instance on an empty store.
 *
 * @param offline: whether the network is off
 * @param requires_consent: whether consent is required
 * @return the started instance
 */
Countly &startNew(bool offline, bool requires_consent = false) {
  bench::halt();
  bench::removeDatabase();
  Countly &countly = Countly::getInstance();
  bench::configure(countly);
  countly.setRequiresConsent(requires_consent);
  bench::startQuietly(countly, offline);
  return countly;
}

/**
 * Makes a store holding the most requests the SDK keeps, queued while offline, and keeps a copy of it, so that each
 * benchmark that needs a full queue starts from the same one.
 *
 * @return the path of the copy
 */
std::string fullQueueStore() {
  const std::string copy = bench::path("countly-bench-full.db");
  Countly &countly = startNew(true);
  bench::queueRequests(countly, FULL_QUEUE, "stored");
  bench::halt();
  copyFile(bench::path("countly-bench.db"), copy);
  return copy;
}

/**
 * Starts a new SDK instance on a copy of the full store, offline, so that every request stays stored.
 *
 * @param store: the full store from fullQueueStore()
 * @return the started instance
 */
Countly &startOnFullQueue(const std::string &store) {
  bench::halt();
  bench::removeDatabase();
  copyFile(store, bench::path("countly-bench.db"));
  Countly &countly = Countly::getInstance();
  bench::configure(countly);
  bench::startQuietly(countly, true);
  return countly;
}

/**
 * Removes every queued event and request, untimed, so that the queues do not grow with the iteration count.
 */
void clearQueues() { Countly::getInstance().flushQueues(); }
} // namespace

namespace bench {

void runCallCosts(const std::string &only) {
  const auto selected = [&only](const std::string &name) { return only.empty() || only == name; };
  std::string full_store;
  const auto fullStore = [&full_store] {
    if (full_store.empty()) {
      full_store = fullQueueStore();
    }
    return full_store;
  };

  // start() on an empty store: what the SDK adds to the app's launch.
  if (selected("init")) {
    measure(
        "init", 1, true,
        [] {
          halt();
          removeDatabase();
          server::setOffline(true);
          configure(Countly::getInstance());
        },
        [] {}, [] { Countly::getInstance().start("benchmark-app-key", "https://benchmark.example", 443, false); });
  }

  // start() on a store holding 1000 requests from a long time offline.
  if (selected("initWithFullQueue")) {
    const std::string store = fullStore();
    measure(
        "initWithFullQueue", 1, true,
        [&store] {
          halt();
          removeDatabase();
          copyFile(store, path("countly-bench.db"));
          server::setOffline(true);
          configure(Countly::getInstance());
        },
        [] {}, [] { Countly::getInstance().start("benchmark-app-key", "https://benchmark.example", 443, false); });
  }

  // 20 manual sessions begun, updated and ended.
  if (selected("sessionBeginUpdateEnd")) {
    Countly &countly = startNew(true);
    measure("sessionBeginUpdateEnd", 20, true, [] {}, clearQueues, [&countly] {
      for (int session = 0; session < 20; session++) {
        countly.beginSession();
        countly.updateSession();
        countly.endSession();
      }
    });
  }

  // 20 device ID changes that merge the data under the new ID.
  if (selected("deviceIdChangeWithMerge")) {
    Countly &countly = startNew(true);
    int round = 0;
    measure("deviceIdChangeWithMerge", 20, true, [] {}, clearQueues, [&countly, &round] {
      round++;
      for (int change = 0; change < 20; change++) {
        countly.setDeviceID("merged-" + std::to_string(round) + "-" + std::to_string(change), true);
      }
    });
  }

  // 20 device ID changes that start a new user.
  if (selected("deviceIdChangeWithoutMerge")) {
    Countly &countly = startNew(true);
    int round = 0;
    measure("deviceIdChangeWithoutMerge", 20, true, [] {}, clearQueues, [&countly, &round] {
      round++;
      for (int change = 0; change < 20; change++) {
        countly.setDeviceID("new-" + std::to_string(round) + "-" + std::to_string(change), false);
      }
    });
  }

  // Consent to every feature given at once, while consent is required.
  if (selected("consentGiveAll")) {
    Countly &countly = startNew(true, true);
    measure(
        "consentGiveAll", 1, true, [&countly] { countly.removeConsentAll(); }, clearQueues, [&countly] { countly.giveConsentAll(); });
  }

  // Consent to every feature removed at once.
  if (selected("consentRemoveAll")) {
    Countly &countly = startNew(true, true);
    measure(
        "consentRemoveAll", 1, true, [&countly] { countly.giveConsentAll(); }, clearQueues, [&countly] { countly.removeConsentAll(); });
  }

  // 500 events with a segmentation value.
  if (selected("recordEvent")) {
    Countly &countly = startNew(true);
    measure("recordEvent", 500, true, [] {}, clearQueues, [&countly] {
      for (int event = 0; event < 500; event++) {
        countly.RecordEvent("benchmark_event", {{"tier", "gold"}}, 1);
      }
    });
  }

  // 100 timed events, each started, ended and recorded.
  if (selected("recordEventTimed")) {
    Countly &countly = startNew(true);
    measure("recordEventTimed", 100, true, [] {}, clearQueues, [&countly] {
      for (int event = 0; event < 100; event++) {
        Event timed("benchmark_timed", 1);
        timed.startTimer();
        timed.stopTimer();
        countly.addEvent(timed);
      }
    });
  }

  // 100 views started and stopped, the calls each screen change makes.
  if (selected("startAndStopView")) {
    Countly &countly = startNew(true);
    measure("startAndStopView", 100, true, [] {}, clearQueues, [&countly] {
      for (int view = 0; view < 100; view++) {
        const std::string id = countly.views().openView("benchmark_view");
        countly.views().closeViewWithID(id);
      }
    });
  }

  // 20 handled exceptions recorded with crash metrics and segmentation.
  if (selected("crashRecordHandled")) {
    Countly &countly = startNew(true);
    measure("crashRecordHandled", 20, true, [] {}, clearQueues, [&countly] {
      for (int crash = 0; crash < 20; crash++) {
        countly.crash().recordException("benchmark crash", "benchmark crash\n  at the benchmark", false, {{"_os", "bench-os"}, {"_app_version", "1.0"}}, {{"tier", "gold"}});
      }
    });
  }

  // 100 breadcrumbs.
  if (selected("crashAddBreadcrumb")) {
    Countly &countly = startNew(true);
    measure(
        "crashAddBreadcrumb", 100, true, [] {}, [&countly] { countly.crash().clearBreadcrumbs(); },
        [&countly] {
          for (int breadcrumb = 0; breadcrumb < 100; breadcrumb++) {
            countly.crash().addBreadcrumb("benchmark breadcrumb");
          }
        });
  }

  // 50 user property changes, each of which queues a request.
  if (selected("userProfileSave")) {
    Countly &countly = startNew(true);
    measure("userProfileSave", 50, true, [] {}, clearQueues, [&countly] {
      for (int visit = 0; visit < 50; visit++) {
        countly.setCustomUserDetails({{"tier", "gold"}, {"visits", std::to_string(visit)}});
      }
    });
  }

  // 50 locations set in a running session, each of which queues a request.
  if (selected("locationSet")) {
    Countly &countly = startNew(true);
    countly.beginSession();
    measure("locationSet", 50, true, [] {}, clearQueues, [&countly] {
      for (int location = 0; location < 50; location++) {
        countly.setLocation("TR", "Istanbul", "41.0082,28.9784", "10.0.0.1");
      }
    });
  }

  // One download of every remote config value, until the server answered and the value can be read.
  if (selected("remoteConfigDownload")) {
    Countly &countly = startNew(false);
    measure(
        "remoteConfigDownload", 1, false, [] {}, [] {},
        [&countly] {
          const long fetched = server::answered("rc");
          countly.updateRemoteConfig();
          if (!waitFor([&countly, fetched] { return server::answered("rc") > fetched && countly.getRemoteConfigValue("benchmark_key") == "value"; })) {
            std::cerr << "remoteConfigDownload: the download never completed" << std::endl;
            std::exit(1);
          }
        });
  }

  // 500 reads of both remote config values, after a download.
  if (selected("remoteConfigGetValues")) {
    Countly &countly = startNew(false);
    countly.updateRemoteConfig();
    if (!waitFor([&countly] { return countly.getRemoteConfigValue("benchmark_key") == "value"; })) {
      std::cerr << "remoteConfigGetValues: the download never completed" << std::endl;
      std::exit(1);
    }
    measure("remoteConfigGetValues", 500, [&countly] {
      for (int read = 0; read < 500; read++) {
        countly.getRemoteConfigValue("benchmark_key");
        countly.getRemoteConfigValue("benchmark_flag");
      }
    });
  }

  // 100 requests added to a queue that already holds the 1000 the SDK keeps at most, while offline.
  if (selected("addRequestToFullQueue")) {
    Countly &countly = startOnFullQueue(fullStore());
    measure("addRequestToFullQueue", 100, [&countly] {
      for (int request = 0; request < 100; request++) {
        countly.setCustomUserDetails({{"benchmark", "added"}, {"index", std::to_string(request)}});
      }
    });
  }

  // 100 requests queued while offline, sent once the connection is back; the SDK sends them on the calling thread.
  if (selected("queueDrain")) {
    Countly &countly = startNew(true);
    measure(
        "queueDrain", 100, true,
        [&countly] {
          queueRequests(countly, 100, "queued");
          server::setOffline(false);
        },
        clearQueues,
        [&countly] {
          for (int attempt = 0; attempt < 10 && countly.checkRQSize() > 0; attempt++) {
            countly.attemptToSendStoredRequests();
          }
        });
  }

  // What one tick of the SDK's update loop does with 10 events waiting: they become a request, which is sent.
  if (selected("timerTick")) {
    Countly &countly = startNew(false);
    measure(
        "timerTick", 1, true,
        [&countly] {
          for (int event = 0; event < 10; event++) {
            countly.RecordEvent("benchmark_event", 1);
          }
        },
        clearQueues, [&countly] { countly.attemptToSendStoredRequests(); });
  }

  halt();
}

} // namespace bench
