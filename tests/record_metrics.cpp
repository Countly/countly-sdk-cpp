#include <map>
#include <string>
#include <vector>

#include "doctest.h"
#include "nlohmann/json.hpp"
#include "test_utils.hpp"

using namespace cly;
using namespace test_utils;
using json = nlohmann::json;

namespace {
/**
 * An instance that is not started yet. It sends nothing by itself except the first session.
 */
Countly &freshCountly() {
  clearSDK();
  http_call_queue.clear();
  Countly &countly = Countly::getInstance();
  countly.disableSDKBehaviorSettingsUpdates();
  countly.disableHealthCheck();
  countly.setHTTPClient(test_utils::fakeSendHTTP);
  countly.setDeviceID(COUNTLY_TEST_DEVICE_ID);
  countly.SetPath(TEST_DATABASE_NAME);
  countly.enableManualSessionControl();
  return countly;
}

/**
 * The captured requests that carry metrics, oldest first.
 */
std::vector<HTTPCall> metricRequests(Countly &countly) {
  countly.processRQDebug();
  std::vector<HTTPCall> calls;
  for (size_t index = 0; index < http_call_queue.size(); index++) {
    const HTTPCall call = http_call_queue.at(index);
    if (call.data.find("metrics") != call.data.end()) {
      calls.push_back(call);
    }
  }
  return calls;
}
} // namespace

TEST_CASE("recordMetrics sends the device metrics without a session") {
  Countly &countly = freshCountly();
  countly.setMetrics("Windows", "10", "PC", "1920x1080", "", "2.4.1");
  countly.start(COUNTLY_TEST_APP_KEY, COUNTLY_TEST_HOST, COUNTLY_TEST_PORT, false);

  countly.recordMetrics();
  countly.recordMetrics({{"_app_version", "2.5.0"}, {"_locale", "en_US"}, {"_device", ""}, {"", "no key"}});
  countly.recordMetrics();

  const json metrics = {{"_os", "Windows"}, {"_os_version", "10"}, {"_device", "PC"}, {"_resolution", "1920x1080"}, {"_app_version", "2.4.1"}};
  json changed = metrics;
  changed["_app_version"] = "2.5.0";
  changed["_locale"] = "en_US";
  const std::vector<HTTPCall> requests = metricRequests(countly);
  REQUIRE(requests.size() == 3);
  CHECK(json::parse(requests[0].data.at("metrics")) == metrics);
  CHECK(json::parse(requests[1].data.at("metrics")) == changed);
  CHECK(json::parse(requests[2].data.at("metrics")) == metrics);
  for (const HTTPCall &request : requests) {
    CHECK(request.url == "/i");
    CHECK(request.data.at("device_id") == COUNTLY_TEST_DEVICE_ID);
    CHECK(request.data.at("app_key") == COUNTLY_TEST_APP_KEY);
    CHECK(request.data.find("begin_session") == request.data.end());
  }
  clearSDK();
}

TEST_CASE("recordMetrics before start is ignored") {
  Countly &countly = freshCountly();
  countly.recordMetrics({{"_device", "too early"}});
  countly.start(COUNTLY_TEST_APP_KEY, COUNTLY_TEST_HOST, COUNTLY_TEST_PORT, false);
  countly.recordMetrics({{"_device", "in time"}});

  const std::vector<HTTPCall> requests = metricRequests(countly);
  REQUIRE(requests.size() == 1);
  CHECK(json::parse(requests[0].data.at("metrics")).at("_device") == "in time");
  clearSDK();
}

TEST_CASE("recordMetrics needs the metrics consent while consent is required") {
  Countly &countly = freshCountly();
  countly.setRequiresConsent(true);
  countly.setConsentEnabled({cly::consent::SESSIONS});
  countly.start(COUNTLY_TEST_APP_KEY, COUNTLY_TEST_HOST, COUNTLY_TEST_PORT, false);

  countly.recordMetrics({{"_device", "without consent"}});
  countly.giveConsent({cly::consent::METRICS});
  countly.recordMetrics({{"_device", "with consent"}});

  const std::vector<HTTPCall> requests = metricRequests(countly);
  REQUIRE(requests.size() == 1);
  CHECK(json::parse(requests[0].data.at("metrics")).at("_device") == "with consent");
  clearSDK();
}
