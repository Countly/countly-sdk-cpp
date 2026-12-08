#ifndef COUNTLY_TEST_UTILS_HPP_
#define COUNTLY_TEST_UTILS_HPP_

#include "countly.hpp"
#include "doctest.h"
#include "nlohmann/json.hpp"
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

using namespace cly;

namespace test_utils {
#define COUNTLY_TEST_APP_KEY "a32cb06789a6e99958d628378ee66bf8583a454f"
#define COUNTLY_TEST_DEVICE_ID "11732aa3-19a6-4272-9057-e3411f1938be"
#define COUNTLY_TEST_HOST "http://test.countly.notarealdomain"
#define COUNTLY_TEST_PORT 8080
#define TEST_DATABASE_NAME "test-countly.db"

struct HTTPCall {
  bool use_post;
  std::string url;
  std::map<std::string, std::string> data;
};

// Thread-safe wrapper around the HTTP call queue.
// The SDK's background threads (SBS config fetch, updateLoop) call fakeSendHTTP
// which pushes to this queue, while the test thread reads/clears it.
struct ThreadSafeHTTPCallQueue {
  mutable std::mutex mtx;
  std::deque<HTTPCall> queue;

  void push_back(const HTTPCall &call) { std::lock_guard<std::mutex> lock(mtx); queue.push_back(call); }
  void clear() { std::lock_guard<std::mutex> lock(mtx); queue.clear(); }
  bool empty() const { std::lock_guard<std::mutex> lock(mtx); return queue.empty(); }
  size_t size() const { std::lock_guard<std::mutex> lock(mtx); return queue.size(); }
  HTTPCall front() const { std::lock_guard<std::mutex> lock(mtx); return queue.front(); }
  void pop_front() { std::lock_guard<std::mutex> lock(mtx); queue.pop_front(); }
  HTTPCall at(size_t idx) const { std::lock_guard<std::mutex> lock(mtx); return queue.at(idx); }
};

static ThreadSafeHTTPCallQueue http_call_queue;

// Health check requests the fake client received. Kept apart from http_call_queue, so the tests that
// assert the order of the queued requests do not see the health check sent at start.
static ThreadSafeHTTPCallQueue health_check_call_queue;

// Countly::setLogger takes a plain function pointer, so captured messages live in these statics.
static std::mutex captured_log_mutex;
static std::vector<std::string> captured_log_messages;

/**
 * Logger that keeps every message, for tests that assert what the SDK logged.
 */
static void captureLog(LogLevel level, const std::string &message) {
  (void)level;
  std::lock_guard<std::mutex> lock(captured_log_mutex);
  captured_log_messages.push_back(message);
}

/**
 * Forgets the messages captured so far.
 */
static void clearCapturedLogs() {
  std::lock_guard<std::mutex> lock(captured_log_mutex);
  captured_log_messages.clear();
}

/**
 * Whether any captured message contains the given text.
 */
static bool capturedLogContains(const std::string &text) {
  std::lock_guard<std::mutex> lock(captured_log_mutex);
  for (const std::string &message : captured_log_messages) {
    if (message.find(text) != std::string::npos) {
      return true;
    }
  }
  return false;
}

static void clearSDK() {
  cly::Countly::halt();
  remove(TEST_DATABASE_NAME);
  http_call_queue.clear();
  health_check_call_queue.clear();
}

/**
 * Generates click events for the given countly instance
 */
static void generateEvents(int events, cly::Countly &countly) {
  for (int i = 0; i < events; i++) {
    cly::Event event("click", i); // TODO: the key name should be settable too
    countly.addEvent(event);
  }
}

/*
 * Checks the RQ, takes the top request and checks the 'events' key's value (which is an array of events) and returns the amount of events in that array
 */
static void checkTopRequestEventSize(int size, cly::Countly &countly) {
  // process the RQ so that the events are sent to the local HTTP request queue
  countly.processRQDebug();

  // check that the local HTTP request queue has atleast 1 event
  REQUIRE(!http_call_queue.empty());
  // get the oldest event
  HTTPCall oldest_call = http_call_queue.front();
  // remove the oldest event from the queue
  http_call_queue.pop_front();
  HTTPCall http_call = oldest_call;

  // check that the events are in the request
  nlohmann::json events = nlohmann::json::parse(http_call.data["events"]);
  CHECK(events.size() == size);
}

static void storageModuleNotInitialized(std::shared_ptr<StorageModuleBase> storageModule) {
  CHECK(storageModule->RQCount() == -1);
  CHECK(storageModule->RQPeekAll().size() == 0);

  storageModule->RQInsertAtEnd("request");
  CHECK(storageModule->RQCount() == -1);
  CHECK(storageModule->RQPeekAll().size() == 0);

  storageModule->RQClearAll();
  CHECK(storageModule->RQCount() == -1);
  CHECK(storageModule->RQPeekAll().size() == 0);

  std::shared_ptr<DataEntry> entry = storageModule->RQPeekFront();
  CHECK(entry->getId() == -1);
  CHECK(entry->getData() == "");

  CHECK(storageModule->RQCount() == -1);
  CHECK(storageModule->RQPeekAll().size() == 0);
}

static void decodeURL(std::string &encoded) {
  // one pass into a new string: replacing each escape in place moves the rest of a multi-megabyte request every time
  std::string decoded;
  decoded.reserve(encoded.size());
  for (size_t index = 0; index < encoded.size(); index++) {
    if (encoded[index] != '%') {
      decoded.push_back(encoded[index]);
      continue;
    }
    const std::string hex_string = encoded.substr(index + 1, 2);
    decoded.push_back(static_cast<char>(std::strtol(hex_string.c_str(), nullptr, 16)));
    index += hex_string.size();
  }
  encoded.swap(decoded);
}

static long long getUnixTimestamp() {
  const std::chrono::system_clock::time_point now = Countly::getTimestamp();
  const auto timestamp = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch());
  return timestamp.count();
}

static HTTPResponse fakeSendHTTPInto(ThreadSafeHTTPCallQueue &queue, bool use_post, const std::string &url, const std::string &data) {
  HTTPCall http_call({use_post, url, {}});

  std::string::size_type startIndex = 0;
  for (auto seperatorIndex = data.find('&'); seperatorIndex != std::string::npos;) {
    auto assignmentIndex = data.find('=', startIndex);
    if (assignmentIndex == std::string::npos || assignmentIndex >= seperatorIndex) {
      http_call.data[data.substr(startIndex, assignmentIndex - startIndex)] = "";
    } else {
      http_call.data[data.substr(startIndex, assignmentIndex - startIndex)] = data.substr(assignmentIndex + 1, seperatorIndex - assignmentIndex - (seperatorIndex == (data.length() - 1) ? 0 : 1));
      decodeURL(http_call.data[data.substr(startIndex, assignmentIndex - startIndex)]);
    }

    if (seperatorIndex != (data.length() - 1)) {
      startIndex = seperatorIndex + 1;
      seperatorIndex = data.find('&', startIndex);

      if (seperatorIndex == std::string::npos) {
        seperatorIndex = data.length() - 1;
      }
    } else {
      seperatorIndex = std::string::npos;
    }
  }

  if (http_call.data.find("hc") != http_call.data.end()) {
    health_check_call_queue.push_back(http_call);
    return HTTPResponse{true, nlohmann::json({{"result", "Success"}}), 200};
  }

  queue.push_back(http_call);

  HTTPResponse response{false, nlohmann::json::object()};

  if (http_call.url == "/i") {
    response.success = true;
    response.data = {{"result", "Success"}};
  } else if ((http_call.url == "/o/sdk") && (http_call.data["method"] == "rc")) {
    nlohmann::json remote_config = {{"color", "#FF9900"}, {"playerQueueTimeout", 32}, {"isChristmas", true}};

    response.success = true;

    if (http_call.data.find("keys") != http_call.data.end()) {
      auto keys = nlohmann::json::parse(http_call.data["keys"]);

      if (keys.is_array() && keys.size() > 0) {
        for (const auto &key : keys.get<std::vector<std::string>>()) {
          if (remote_config.find(key) != remote_config.end()) {
            response.data[key] = remote_config.at(key);
          }
        }
      }
    } else if (http_call.data.find("keys") != http_call.data.end()) {
      nlohmann::json omit_keys = nlohmann::json::parse(http_call.data["omit_keys"]);

      for (const auto &element : remote_config.items()) {
        if (omit_keys.find(element.key()) == omit_keys.end()) {
          response.data[element.key()] = element.value();
        }
      }
    }
  }

  return response;
}

// Every existing test drives HTTP through the one global queue; multi-instance
// tests pass their own queue instead so each instance can be inspected alone.
static HTTPResponse fakeSendHTTP(bool use_post, const std::string &url, const std::string &data) { return fakeSendHTTPInto(http_call_queue, use_post, url, data); }

// Search http_call_queue for a request containing a specific key=value pair
static bool httpQueueContains(const std::string &key, const std::string &value) {
  size_t n = http_call_queue.size();
  for (size_t i = 0; i < n; i++) {
    HTTPCall call = http_call_queue.at(i);
    auto it = call.data.find(key);
    if (it != call.data.end() && it->second == value) {
      return true;
    }
  }
  return false;
}

// Search http_call_queue for a request containing a specific event key
static bool httpQueueContainsEvent(const std::string &event_key) {
  size_t n = http_call_queue.size();
  for (size_t i = 0; i < n; i++) {
    HTTPCall call = http_call_queue.at(i);
    auto it = call.data.find("events");
    if (it != call.data.end()) {
      try {
        nlohmann::json events = nlohmann::json::parse(it->second);
        for (const auto &e : events) {
          if (e["key"].get<std::string>() == event_key) {
            return true;
          }
        }
      } catch (const nlohmann::json::exception &) {
        // Malformed events JSON — skip this entry
      }
    }
  }
  return false;
}

static void initCountlyWithFakeNetworking(bool clearInitialNetworkingState, cly::Countly &countly) {
  // set the HTTP client to the fake one which just stores the HTTP calls in a queue
  countly.setHTTPClient(fakeSendHTTP);

  // set the device ID to the test device ID and path to the test database
  countly.setDeviceID(COUNTLY_TEST_DEVICE_ID);
  countly.SetPath(TEST_DATABASE_NAME);
  CHECK(countly.checkEQSize() == -1);

  // start the Countly SDK
  countly.start(COUNTLY_TEST_APP_KEY, COUNTLY_TEST_HOST, COUNTLY_TEST_PORT, false);
  // Wait for the async SBS config fetch thread to complete
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(countly.checkEQSize() == 0);

  // Process the RQ so that thing will be at the http call queue
  countly.processRQDebug();
  if (clearInitialNetworkingState) {
    countly.clearRequestQueue(); // request queue contains session begin request
    http_call_queue.clear();     // cl+ear local HTTP request queue.
  }
}

/**
 * Owns one Countly instance together with its own HTTP capture queue and its
 * own database file, so a test can assert that two instances never see each
 * other's data.
 *
 * Not copyable or movable: the HTTP client lambda captures `this`.
 */
struct InstanceFixture {
  ThreadSafeHTTPCallQueue calls;
  std::shared_ptr<cly::Countly> sdk;
  std::string appKey;
  std::string dbPath;

  InstanceFixture(const std::string &app_key, const std::string &db_path, const std::string &device_id = COUNTLY_TEST_DEVICE_ID) : appKey(app_key), dbPath(db_path) {
    remove(dbPath.c_str());
    sdk = std::make_shared<cly::Countly>();
    sdk->setHTTPClient([this](bool use_post, const std::string &url, const std::string &data) { return fakeSendHTTPInto(calls, use_post, url, data); });
    sdk->setDeviceID(device_id);
    sdk->SetPath(dbPath);
    sdk->start(appKey, COUNTLY_TEST_HOST, COUNTLY_TEST_PORT, false);
    // The SBS config fetch runs on its own thread; give it time to land so it
    // does not interleave with the assertions.
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
  }

  ~InstanceFixture() {
    sdk.reset();
    remove(dbPath.c_str());
  }

  InstanceFixture(const InstanceFixture &) = delete;
  InstanceFixture &operator=(const InstanceFixture &) = delete;

  /**
   * checkEQSize() returns -1 before the SDK is initialized in both the SQLite
   * and the in-memory build (src/countly.cpp:1196-1206), which makes it a
   * reliable proxy for "did start() succeed".
   */
  bool initialized() const { return sdk && sdk->checkEQSize() >= 0; }

  /** Drains the request queue into `calls`. */
  void flush() { sdk->processRQDebug(); }

  /** Drops the request queue and everything captured so far. */
  void clearCalls() {
    sdk->clearRequestQueue();
    calls.clear();
  }

  bool sawKeyValue(const std::string &key, const std::string &value) {
    const size_t count = calls.size();
    for (size_t index = 0; index < count; index++) {
      HTTPCall call = calls.at(index);
      std::map<std::string, std::string>::const_iterator found = call.data.find(key);
      if (found != call.data.end() && found->second == value) {
        return true;
      }
    }
    return false;
  }

  bool sawEvent(const std::string &event_key) {
    const size_t count = calls.size();
    for (size_t index = 0; index < count; index++) {
      HTTPCall call = calls.at(index);
      std::map<std::string, std::string>::const_iterator found = call.data.find("events");
      if (found == call.data.end()) {
        continue;
      }
      try {
        nlohmann::json events = nlohmann::json::parse(found->second);
        for (nlohmann::json::const_iterator event = events.begin(); event != events.end(); ++event) {
          if ((*event)["key"].get<std::string>() == event_key) {
            return true;
          }
        }
      } catch (const nlohmann::json::exception &) {
        // Malformed events JSON -- skip this entry
      }
    }
    return false;
  }
};
} // namespace test_utils

#endif
