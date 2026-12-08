// How much work each SDK scenario does: the rows it writes to its SQLite store and their bytes, and the requests it
// queues and sends. The counts are exact, so CI compares them with the base branch and checks that every round gives
// the same counts.
//
// Every Countly SDK runs the same scenarios, one per public feature. Those that only record and queue run offline, as
// in every SDK's request records: nothing is delivered, so their counts are what the calls cost to record and queue
// (parity, views, crash, consent, device-id, events, user-profile, location). Those that fetch from the server run
// online, every request answered as a server would: start, remote-config, and queue_drain, which sends what was queued
// offline. Request bytes are those of each request as it is queued; requests sent are those the server answered.
// The five request record scenarios make the calls tests/request_scenarios.cpp makes. This SDK has no feedback,
// content, APM, attribution, push or direct request feature, so those scenarios are left out.
// Each scenario prints one "COUNTLY_WORK {json}" line.
#include "benchmarks.hpp"
#include "support.hpp"

#include <iostream>
#include <limits>
#include <thread>

using cly::Countly;
using cly::Event;

namespace {

/**
 * Prints the counts since the last reset as the scenario's result.
 *
 * @param scenario: the scenario name
 */
void report(const std::string &scenario) {
  const bench::work::Counts counts = bench::work::counts();
  bench::emit("COUNTLY_WORK", {{"scenario", scenario},
                               {"storage_writes", counts.storage_writes},
                               {"storage_bytes", counts.storage_bytes},
                               {"requests_queued", counts.requests_queued},
                               {"request_bytes", counts.request_bytes},
                               {"requests_sent", counts.requests_sent}});
}

/**
 * Starts a new SDK instance on an empty store, counts what the calls do, and prints the counts. The events the calls
 * recorded are moved into the request queue before counting ends, as the next tick of the SDK would.
 *
 * @param scenario: the scenario name
 * @param offline: whether the network is off
 * @param requires_consent: whether the SDK starts with consent required
 * @param calls: the calls, given the SDK
 * @param before: calls made before counting starts, given the SDK
 */
void count(const std::string &scenario, bool offline, bool requires_consent, const std::function<void(Countly &)> &calls, const std::function<void(Countly &)> &before = [](Countly &) {}) {
  bench::halt();
  bench::removeDatabase();
  Countly &countly = Countly::getInstance();
  bench::configure(countly);
  countly.setRequiresConsent(requires_consent);
  // the settings are fetched on a thread of their own, whose requests would come between the counted ones at random
  countly.disableSDKBehaviorSettingsUpdates();
  bench::startQuietly(countly, offline);
  before(countly);
  bench::settle();
  bench::work::reset();
  calls(countly);
  countly.flushEvents();
  bench::settle();
  report(scenario);
  bench::halt();
}

/**
 * An event with every type of segmentation value, as the parity request record has it.
 *
 * @return the event
 */
Event parityEvent() {
  const int max_int = 2147483647;
  Event event("purchase", 2, 9.99, 5);
  event.addSegmentation("nar", "uto");
  event.addSegmentation("sasuke", max_int);
  event.addSegmentation("sakura", false);
  event.addSegmentation("itachi", std::numeric_limits<double>::max());
  event.addSegmentation("kakaski", std::numeric_limits<double>::denorm_min());
  event.addSegmentation("hashirama", -max_int);
  event.addSegmentation("tobi", nlohmann::json({{"obito", "uchiha"}, {"zetsu", "white"}}));
  event.addSegmentation("stringList", std::vector<std::string>{"value1", "value2", "value3"});
  event.addSegmentation("intList", std::vector<int>{1, 2, 3});
  event.addSegmentation("doubleList", std::vector<double>{1.1, 2.2, 3.3});
  event.addSegmentation("boolList", std::vector<bool>{true, false, true});
  event.addSegmentation("mixedList", nlohmann::json::array({"value1", 2, 3.3, true}));
  event.addSegmentation("mapList", nlohmann::json::array({nlohmann::json({{"key1", "value1"}, {"key2", 2}}), nlohmann::json({{"key1", "value2"}, {"key2", 3}}), nlohmann::json({{"key1", "value3"}, {"key2", 4}})}));
  return event;
}

/**
 * Starts the SDK on an empty store with the network on, counting everything until it is idle again.
 */
void countStart() {
  bench::halt();
  bench::removeDatabase();
  bench::server::setOffline(false);
  Countly &countly = Countly::getInstance();
  bench::configure(countly);
  const long settings = bench::server::answered("sc");
  const long health_checks = bench::server::answered("hc");
  bench::work::reset();
  countly.start("benchmark-app-key", "https://benchmark.example", 443, false);
  const bool answered = bench::waitFor([settings, health_checks] { return bench::server::answered("sc") > settings && bench::server::answered("hc") > health_checks; });
  if (!answered) {
    std::cerr << "start: the SDK never fetched its settings or sent its health check" << std::endl;
    std::exit(1);
  }
  bench::settle();
  report("start");
  bench::halt();
}

/**
 * Queues 100 requests while offline, then counts sending them all.
 */
void countQueueDrain() {
  bench::halt();
  bench::removeDatabase();
  Countly &countly = Countly::getInstance();
  bench::configure(countly);
  countly.disableSDKBehaviorSettingsUpdates();
  bench::startQuietly(countly, true);
  bench::queueRequests(countly, 100, "queued");
  bench::server::setOffline(false);
  bench::work::reset();
  for (int attempt = 0; attempt < 10 && countly.checkRQSize() > 0; attempt++) {
    countly.attemptToSendStoredRequests();
  }
  bench::settle();
  if (countly.checkRQSize() > 0) {
    std::cerr << "queue_drain: the queue was not sent" << std::endl;
    std::exit(1);
  }
  report("queue_drain");
  bench::halt();
}

/**
 * Downloads every remote config value and reads two of them, counting what that does.
 */
void countRemoteConfig() {
  bench::halt();
  bench::removeDatabase();
  Countly &countly = Countly::getInstance();
  bench::configure(countly);
  countly.disableSDKBehaviorSettingsUpdates();
  bench::startQuietly(countly, false);
  bench::work::reset();
  const long fetched = bench::server::answered("rc");
  countly.updateRemoteConfig();
  const bool downloaded = bench::waitFor([&countly, fetched] { return bench::server::answered("rc") > fetched && countly.getRemoteConfigValue("benchmark_key") == "value"; });
  if (!downloaded) {
    std::cerr << "remote-config: the download never completed" << std::endl;
    std::exit(1);
  }
  bench::settle();
  countly.getRemoteConfigValue("benchmark_key");
  countly.getRemoteConfigValue("benchmark_flag");
  bench::settle();
  report("remote-config");
  bench::halt();
}
} // namespace

namespace bench {

void runWorkCounts(const std::string &only) {
  const auto selected = [&only](const std::string &name) { return only.empty() || only == name; };

  if (selected("parity")) {
    count("parity", true, false, [](Countly &countly) {
      countly.beginSession();
      countly.addEvent(parityEvent());
      countly.setUserDetails({{"name", "John Doe"}, {"username", "john_d"}, {"email", "john@example.com"}, {"organization", "Countly"}, {"phone", "1234567890"}, {"picture", "https://example.com/picture.jpg"}, {"gender", "M"}, {"byear", "1980"}});
      countly.setCustomUserDetails({{"tier", "gold"}, {"age", "30"}});
      // a session update reports elapsed seconds, so at least one has to pass for it to be sent
      pause(1100);
      countly.updateSession();
      countly.endSession();
    });
  }
  if (selected("views")) {
    count("views", true, false, [](Countly &countly) {
      countly.beginSession();
      countly.views().openView("Home", {{"source", "scenario"}});
      countly.views().closeViewWithName("Home");
      countly.views().openView("Settings");
      countly.endSession();
    });
  }
  if (selected("crash")) {
    count("crash", true, false, [](Countly &countly) {
      countly.crash().addBreadcrumb("breadcrumb one");
      countly.crash().recordException("parity crash", "parity crash\n  at the scenario", false, {{"_os", "parity-os"}, {"_app_version", "1.0"}}, {{"tier", "gold"}});
    });
  }
  if (selected("consent")) {
    count("consent", true, true, [](Countly &countly) {
      countly.giveConsent({"sessions", "events"});
      countly.beginSession();
      countly.RecordEvent("consented", 1);
      countly.flushEvents();
      countly.removeConsent({"events"});
      countly.RecordEvent("not_consented", 1);
      countly.endSession();
    });
  }
  if (selected("device-id")) {
    count("device-id", true, false, [](Countly &countly) {
      countly.beginSession();
      countly.setDeviceID("parity-device-002", true);
      countly.RecordEvent("after_merge", 1);
      countly.flushEvents();
      countly.setDeviceID("parity-device-003", false);
      countly.RecordEvent("after_new_id", 1);
      countly.endSession();
    });
  }
  if (selected("start")) {
    countStart();
  }
  if (selected("events")) {
    count("events", true, false, [](Countly &countly) {
      countly.beginSession();
      countly.RecordEvent("plain", {{"tier", "gold"}}, 1, 2.5);
      Event timed("timed", 1);
      timed.startTimer();
      // a duration of tens of milliseconds keeps the same number of digits on every machine
      pause(50);
      timed.stopTimer();
      timed.addSegmentation("step", "checkout");
      countly.addEvent(timed);
      countly.endSession();
    });
  }
  if (selected("user-profile")) {
    count("user-profile", true, false, [](Countly &countly) {
      countly.setUserDetails({{"name", "Jane Doe"}, {"email", "jane@example.com"}});
      countly.setCustomUserDetails({{"tier", "gold"}, {"plan", "pro"}});
      countly.multiplyCustomUserDetail("score", 2);
    });
  }
  if (selected("location")) {
    // in a running session the SDK sends a location at once, in a request of its own
    count(
        "location", true, false,
        [](Countly &countly) {
          countly.setLocation("TR", "Istanbul", "41.0082,28.9784", "10.0.0.1");
          countly.disableLocation();
        },
        [](Countly &countly) { countly.beginSession(); });
  }
  if (selected("remote-config")) {
    countRemoteConfig();
  }
  if (selected("queue_drain")) {
    countQueueDrain();
  }
}

} // namespace bench
