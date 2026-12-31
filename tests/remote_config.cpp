#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "countly.hpp"
#include "doctest.h"
#include "nlohmann/json.hpp"
#include "test_utils.hpp"
#ifdef COUNTLY_USE_SQLITE
#include "sqlite3.h"
#endif

using namespace cly;
using namespace test_utils;
using json = nlohmann::json;

namespace {
/**
 * A request the fake server received.
 */
struct ServerRequest {
  std::string url;
  std::string body;
  std::map<std::string, std::string> params;
};

std::mutex rc_mutex;
std::vector<ServerRequest> server_requests;
// Answers a request instead of the default answers when it is set
std::function<HTTPResponse(const ServerRequest &)> server_answer;
std::atomic<bool> hold_rc_answers{false};
std::atomic<int> rc_answer_number{0};

/**
 * Records the requests, and answers a remote config download with a value telling which download it was. Holds the
 * answers to downloads back while hold_rc_answers is set.
 */
HTTPResponse remoteConfigClient(bool use_post, const std::string &url, const std::string &data) {
  ServerRequest request;
  request.url = url;
  request.body = data;
  std::string::size_type start = 0;
  while (start < data.size()) {
    std::string::size_type end = data.find('&', start);
    if (end == std::string::npos) {
      end = data.size();
    }
    const std::string pair = data.substr(start, end - start);
    const std::string::size_type equals = pair.find('=');
    std::string value = equals == std::string::npos ? std::string() : pair.substr(equals + 1);
    decodeURL(value);
    request.params[pair.substr(0, equals)] = value;
    start = end + 1;
  }
  std::function<HTTPResponse(const ServerRequest &)> answer;
  {
    std::lock_guard<std::mutex> lock(rc_mutex);
    server_requests.push_back(request);
    answer = server_answer;
  }
  const bool download = request.params["method"] == "rc";
  const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (download && hold_rc_answers.load() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  if (answer) {
    return answer(request);
  }
  if (download) {
    const int number = ++rc_answer_number;
    return HTTPResponse{true, json({{"color", "red"}, {"download", number}}), 200, ""};
  }
  if (request.params["method"] == "ab") {
    return HTTPResponse{true, json({{"result", "Successfully enrolled in ab tests"}}), 200, ""};
  }
  return fakeSendHTTP(use_post, url, data);
}

/**
 * Sets what the server answers from now on.
 */
void answerWith(std::function<HTTPResponse(const ServerRequest &)> answer) {
  std::lock_guard<std::mutex> lock(rc_mutex);
  server_answer = answer;
}

/**
 * The requests with the method that the server received, in their order.
 */
std::vector<ServerRequest> requestsOf(const std::string &method) {
  std::lock_guard<std::mutex> lock(rc_mutex);
  std::vector<ServerRequest> found;
  std::copy_if(server_requests.begin(), server_requests.end(), std::back_inserter(found), [&method](const ServerRequest &request) { return request.params.count("method") && request.params.at("method") == method; });
  return found;
}

std::vector<std::map<std::string, std::string>> rcRequests() {
  std::vector<std::map<std::string, std::string>> params;
  for (const ServerRequest &request : requestsOf("rc")) {
    params.push_back(request.params);
  }
  return params;
}

bool waitUntilTrue(std::function<bool()> condition) {
  const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    if (condition()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return condition();
}

/**
 * An SDK that talks to the fake server and is not started yet. It asks the server for its SDK behavior settings.
 *
 * @param next_start: true keeps the database, like the next start of the app
 */
Countly &prepareWithSettingsFetch(bool next_start = false) {
  if (next_start) {
    Countly::halt();
  } else {
    clearSDK();
  }
  {
    std::lock_guard<std::mutex> lock(rc_mutex);
    server_requests.clear();
    server_answer = nullptr;
  }
  hold_rc_answers = false;
  rc_answer_number = 0;
  Countly &countly = Countly::getInstance();
  countly.setHTTPClient(remoteConfigClient);
  countly.disableHealthCheck();
  countly.enableManualSessionControl();
  countly.enableImmediateRequestOnStop();
  countly.setUpdateInterval(600000);
  countly.setDeviceID(COUNTLY_TEST_DEVICE_ID);
  countly.SetPath(TEST_DATABASE_NAME);
  countly.setMetrics("", "", "", "", "", "2.0");
  return countly;
}

/**
 * Like prepareWithSettingsFetch(), without the requests for the settings.
 */
Countly &prepareRemoteConfig(bool next_start = false) {
  Countly &countly = prepareWithSettingsFetch(next_start);
  countly.disableSDKBehaviorSettingsUpdates();
  return countly;
}

void startRemoteConfig(Countly &countly) { countly.start(COUNTLY_TEST_APP_KEY, COUNTLY_TEST_HOST, COUNTLY_TEST_PORT); }
} // namespace

TEST_CASE("Remote config downloads use the rc method") {
  SUBCASE("with the device metrics, enrolling nobody in A/B tests by default") {
    Countly &countly = prepareRemoteConfig();
    startRemoteConfig(countly);
    countly.updateRemoteConfig();
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    std::map<std::string, std::string> request = rcRequests()[0];
    CHECK(request["method"] == "rc");
    CHECK_FALSE(request.count("oi"));
    CHECK_FALSE(request.count("keys"));
    json metrics = json::parse(request["metrics"]);
    CHECK(metrics["_app_version"] == "2.0");
    CHECK(metrics.contains("_os"));
    CHECK(request["t"] == "0");
  }

  SUBCASE("enrolling in A/B tests when the app asks for it") {
    Countly &countly = prepareRemoteConfig();
    countly.enrollABOnRCDownload();
    startRemoteConfig(countly);
    countly.updateRemoteConfig();
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    CHECK(rcRequests()[0]["oi"] == "1");
  }

  SUBCASE("asking for some keys, or for all but some") {
    Countly &countly = prepareRemoteConfig();
    startRemoteConfig(countly);
    std::string keys[] = {"color"};
    countly.updateRemoteConfigFor(keys, 1);
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    countly.updateRemoteConfigExcept(keys, 1);
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 2; }));
    CHECK(rcRequests()[0]["keys"] == "[\"color\"]");
    CHECK(rcRequests()[1]["omit_keys"] == "[\"color\"]");
  }
}

TEST_CASE("Remote config values belong to the user they were downloaded for") {
  SUBCASE("a device ID change without merge clears them") {
    Countly &countly = prepareRemoteConfig();
    startRemoteConfig(countly);
    countly.updateRemoteConfig();
    REQUIRE(waitUntilTrue([&countly] { return countly.getRemoteConfigValue("color") == "red"; }));
    countly.setDeviceID("second-user", false);
    CHECK(countly.getRemoteConfigValue("color").is_null());
  }

  SUBCASE("a device ID change with merge clears them") {
    Countly &countly = prepareRemoteConfig();
    startRemoteConfig(countly);
    countly.updateRemoteConfig();
    REQUIRE(waitUntilTrue([&countly] { return countly.getRemoteConfigValue("color") == "red"; }));
    countly.setDeviceID("merged-user", true);
    CHECK(countly.getRemoteConfigValue("color").is_null());
  }

  SUBCASE("an answer that arrives after a device ID change is discarded") {
    Countly &countly = prepareRemoteConfig();
    startRemoteConfig(countly);
    hold_rc_answers = true;
    countly.updateRemoteConfig();
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    countly.setDeviceID("second-user", false);
    hold_rc_answers = false;
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    CHECK(countly.getRemoteConfigValue("color").is_null());
  }
}

TEST_CASE("Automatic remote config downloads") {
  SUBCASE("happen at the end of start(), not at every session start") {
    Countly &countly = prepareRemoteConfig();
    countly.enableRemoteConfig();
    startRemoteConfig(countly);
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    countly.beginSession();
    countly.endSession();
    countly.beginSession();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(rcRequests().size() == 1);
  }

  SUBCASE("follow a device ID change without merge, also when a download for the previous user is running") {
    Countly &countly = prepareRemoteConfig();
    countly.enableRemoteConfig();
    hold_rc_answers = true;
    startRemoteConfig(countly);
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    countly.setDeviceID("second-user", false);
    hold_rc_answers = false;
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 2; }));
    CHECK(rcRequests()[1]["device_id"] == "second-user");
    CHECK(waitUntilTrue([&countly] { return countly.getRemoteConfigValue("download") == 2; }));
  }

  SUBCASE("follow a device ID change with merge once the merge request was sent") {
    Countly &countly = prepareRemoteConfig();
    countly.enableRemoteConfig();
    startRemoteConfig(countly);
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    countly.setDeviceID("merged-user", true);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(rcRequests().size() == 1);
    countly.processRQDebug();
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 2; }));
    CHECK(rcRequests()[1]["device_id"] == "merged-user");
  }
}

TEST_CASE("A remote config download asked for while another one runs is made after it") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  hold_rc_answers = true;
  countly.updateRemoteConfig();
  REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
  std::string keys[] = {"color"};
  countly.updateRemoteConfigFor(keys, 1);
  countly.updateRemoteConfigExcept(keys, 1);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(rcRequests().size() == 1);

  hold_rc_answers = false;
  REQUIRE(waitUntilTrue([] { return rcRequests().size() == 3; }));
  CHECK(rcRequests()[1].count("keys") == 1);
  CHECK(rcRequests()[2].count("omit_keys") == 1);
  CHECK(waitUntilTrue([&countly] { return countly.getRemoteConfigValue("download") == 3; }));
}

TEST_CASE("A remote config download that waits is not sent after the consent was removed") {
  Countly &countly = prepareRemoteConfig();
  countly.setRequiresConsent(true);
  countly.setConsentEnabled({"remote-config", "events"});
  countly.enableRemoteConfig();
  hold_rc_answers = true;
  startRemoteConfig(countly);
  REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
  // this change asks for another download, which waits for the one that is running
  countly.changeServerUrl("http://second.countly.notarealdomain", 0);
  countly.removeConsent({"remote-config"});
  hold_rc_answers = false;
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  CHECK(rcRequests().size() == 1);
}

#ifdef COUNTLY_USE_SQLITE
TEST_CASE("Remote config values are there at the next start, before a download") {
  {
    Countly &countly = prepareRemoteConfig();
    startRemoteConfig(countly);
    countly.updateRemoteConfig();
    REQUIRE(waitUntilTrue([&countly] { return countly.getRemoteConfigValue("color") == "red"; }));
  }

  SUBCASE("for the same user") {
    Countly &countly = prepareRemoteConfig(true);
    startRemoteConfig(countly);
    CHECK(countly.getRemoteConfigValue("color") == "red");
    CHECK(countly.getRemoteConfigValue("download") == 1);
    CHECK(rcRequests().empty());
  }

  SUBCASE("not for another user") {
    Countly &countly = prepareRemoteConfig(true);
    countly.setDeviceID("second-user");
    startRemoteConfig(countly);
    CHECK(countly.getRemoteConfigValue("color").is_null());
  }

  SUBCASE("not for another app") {
    Countly &countly = prepareRemoteConfig(true);
    countly.start("SECOND_APP_KEY", COUNTLY_TEST_HOST, COUNTLY_TEST_PORT);
    CHECK(countly.getRemoteConfigValue("color").is_null());
  }
}
#endif

namespace {
/**
 * What the download callbacks got, in the order of the calls. Shared with the callbacks, so that a late one is harmless.
 */
struct Downloads {
  struct Result {
    std::string callback;
    RequestResult result;
    std::string error;
    bool full;
    std::map<std::string, RCData> values;
    std::thread::id thread;
  };

  std::mutex mutex;
  std::vector<Result> results;

  static RCDownloadCallback callback(const std::shared_ptr<Downloads> &downloads, const std::string &name) {
    return [downloads, name](RequestResult result, const std::string &error, bool full, const std::map<std::string, RCData> &values) {
      std::lock_guard<std::mutex> lock(downloads->mutex);
      downloads->results.push_back({name, result, error, full, values, std::this_thread::get_id()});
    };
  }

  size_t count() {
    std::lock_guard<std::mutex> lock(mutex);
    return results.size();
  }

  /**
   * Waits for the result with the given place in the order.
   */
  Result at(size_t index) {
    REQUIRE(waitUntilTrue([this, index] { return count() > index; }));
    std::lock_guard<std::mutex> lock(mutex);
    return results[index];
  }

  std::vector<std::string> names() {
    std::lock_guard<std::mutex> lock(mutex);
    std::vector<std::string> names;
    std::transform(results.begin(), results.end(), std::back_inserter(names), [](const Result &result) { return result.callback; });
    return names;
  }
};

/**
 * What the callback of a request for testing A/B tests got.
 */
struct Answer {
  std::mutex mutex;
  bool arrived = false;
  RequestResult result = RequestResult::OTHER_ERROR;
  std::string error;

  static RCVariantCallback callback(const std::shared_ptr<Answer> &answer) {
    return [answer](RequestResult result, const std::string &error) {
      std::lock_guard<std::mutex> lock(answer->mutex);
      answer->result = result;
      answer->error = error;
      answer->arrived = true;
    };
  }

  bool wait() {
    return waitUntilTrue([this] {
      std::lock_guard<std::mutex> lock(mutex);
      return arrived;
    });
  }
};

HTTPResponse answerOf(const json &data) { return HTTPResponse{true, data, 200, ""}; }

int logCode(Countly &countly, const std::string &code) {
  const json codes = countly.debugHealthCheck()->snapshot()["lc"];
  return codes.contains(code) ? codes[code].get<int>() : 0;
}

/**
 * Starts the SDK with SDK behavior settings of the server.
 */
Countly &startWithSettings(const json &settings) {
  Countly &countly = prepareRemoteConfig();
  countly.setSDKBehaviorSettings(json({{"v", 1}, {"t", 1700000000000}, {"c", settings}}).dump());
  startRemoteConfig(countly);
  return countly;
}
} // namespace

TEST_CASE("Remote config: a download tells the registered callbacks and then its own one") {
  Countly &countly = prepareRemoteConfig();
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "first registered"));
  startRemoteConfig(countly);
  countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "second registered"));
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "own"));

  downloads->at(2);
  CHECK(downloads->names() == std::vector<std::string>{"first registered", "second registered", "own"});
  for (size_t index = 0; index < 3; index++) {
    const Downloads::Result result = downloads->at(index);
    CHECK(result.result == RequestResult::SUCCESS);
    CHECK(result.error == "");
    CHECK(result.full);
    REQUIRE(result.values.size() == 2);
    CHECK(result.values.at("color").value == "red");
    CHECK(result.values.at("color").isCurrentUsersData);
    CHECK(result.thread != std::this_thread::get_id());
  }
  CHECK(countly.remoteConfig().getValue("color").value == "red");
}

TEST_CASE("Remote config: the download at start() tells a callback registered before it") {
  Countly &countly = prepareRemoteConfig();
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "registered"));
  countly.enableRemoteConfig();
  startRemoteConfig(countly);
  CHECK(downloads->at(0).result == RequestResult::SUCCESS);
  CHECK(countly.remoteConfig().getValues().size() == 2);
}

TEST_CASE("Remote config: a partial download replaces only the keys it returns") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  answerWith([](const ServerRequest &) { return answerOf({{"a", 1}, {"b", "old"}, {"c", json::array({1, 2})}}); });
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all"));
  REQUIRE(downloads->at(0).result == RequestResult::SUCCESS);
  answerWith([](const ServerRequest &) { return answerOf({{"b", json({{"deep", true}})}}); });

  SUBCASE("downloadSpecificKeys") {
    countly.remoteConfig().downloadSpecificKeys({"b", "", "c", "not on the server"}, Downloads::callback(downloads, "some"));
    const Downloads::Result result = downloads->at(1);
    CHECK(rcRequests()[1]["keys"] == "[\"b\",\"c\",\"not on the server\"]");
    CHECK_FALSE(rcRequests()[1].count("omit_keys"));
    CHECK(logCode(countly, "w700") == 1);
    CHECK(result.result == RequestResult::SUCCESS);
    CHECK_FALSE(result.full);
    CHECK(result.values.size() == 1);
  }

  SUBCASE("downloadOmittingKeys") {
    countly.remoteConfig().downloadOmittingKeys({"a", "c"}, Downloads::callback(downloads, "some"));
    const Downloads::Result result = downloads->at(1);
    CHECK(rcRequests()[1]["omit_keys"] == "[\"a\",\"c\"]");
    CHECK_FALSE(rcRequests()[1].count("keys"));
    CHECK_FALSE(result.full);
    CHECK(result.values.size() == 1);
  }

  const std::map<std::string, RCData> values = countly.remoteConfig().getValues();
  REQUIRE(values.size() == 3);
  CHECK(values.at("a").value == 1);
  CHECK(values.at("b").value["deep"] == true);
  CHECK(values.at("c").value == json::array({1, 2}));
}

TEST_CASE("Remote config: a full download replaces all values, also when it is asked for without a valid key") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  answerWith([](const ServerRequest &) { return answerOf({{"a", 1}}); });
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all"));
  downloads->at(0);
  answerWith([](const ServerRequest &) { return answerOf({{"b", 2}}); });

  SUBCASE("downloadAllKeys") { countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all")); }
  SUBCASE("downloadSpecificKeys with an empty key") { countly.remoteConfig().downloadSpecificKeys({""}, Downloads::callback(downloads, "all")); }
  SUBCASE("downloadOmittingKeys without a key") { countly.remoteConfig().downloadOmittingKeys({}, Downloads::callback(downloads, "all")); }

  CHECK(downloads->at(1).full);
  CHECK_FALSE(rcRequests()[1].count("keys"));
  CHECK_FALSE(rcRequests()[1].count("omit_keys"));
  CHECK(countly.remoteConfig().getValues().size() == 1);
  CHECK(countly.remoteConfig().getValue("b").value == 2);
}

TEST_CASE("Remote config: a download that fails tells why, and the stored values stay") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "good"));
  REQUIRE(downloads->at(0).result == RequestResult::SUCCESS);
  RequestResult expected = RequestResult::OTHER_ERROR;
  std::string reason;

  SUBCASE("the server can't be reached") {
    answerWith([](const ServerRequest &) { return HTTPResponse{false, json(), 0, ""}; });
    expected = RequestResult::NETWORK_ISSUE;
    reason = "could not be reached";
  }
  SUBCASE("the server refuses the request") {
    answerWith([](const ServerRequest &) { return HTTPResponse{false, json({{"result", "App does not exist"}}), 400, ""}; });
    reason = "400: App does not exist";
  }
  SUBCASE("the answer is not a JSON object") {
    answerWith([](const ServerRequest &) { return answerOf(json::array({1})); });
    reason = "not the expected one";
  }
  SUBCASE("the server refuses the request, and its reason is only in the text of the answer") {
    answerWith([](const ServerRequest &) { return HTTPResponse{false, json(), 400, "{\"result\":\"App does not exist\"}"}; });
    reason = "400: App does not exist";
  }
  SUBCASE("the server refuses the request, and the HTTP client of the app leaves out the status code") {
    answerWith([](const ServerRequest &) { return HTTPResponse{false, json({{"result", "App does not exist"}}), 0, ""}; });
    reason = "App does not exist";
  }
  SUBCASE("the HTTP client of the app throws") {
    answerWith([](const ServerRequest &) -> HTTPResponse { throw std::runtime_error("no network card"); });
    reason = "no network card";
  }

  countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "registered"));
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "own"));
  for (size_t index : {1, 2}) {
    const Downloads::Result result = downloads->at(index);
    CHECK(result.result == expected);
    CHECK(result.error.find(reason) != std::string::npos);
    CHECK(result.full);
    CHECK(result.values.empty());
  }
  CHECK(countly.remoteConfig().getValue("color").value == "red");

  answerWith(nullptr);
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "next"));
  CHECK(downloads->at(4).result == RequestResult::SUCCESS);
}

TEST_CASE("Remote config: a download that must not start sends nothing and tells why") {
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  std::string reason;

  SUBCASE("before start()") {
    Countly &countly = prepareRemoteConfig();
    countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "registered"));
    countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "own"));
    CHECK(logCode(countly, "w101") == 1);
    reason = "not started";
  }
  SUBCASE("without the consent") {
    Countly &countly = prepareRemoteConfig();
    countly.setRequiresConsent(true);
    startRemoteConfig(countly);
    countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "registered"));
    countly.remoteConfig().downloadSpecificKeys({"color"}, Downloads::callback(downloads, "own"));
    reason = "consent is not given";
  }
  SUBCASE("while the user has not decided about the consent") {
    Countly &countly = prepareRemoteConfig();
    countly.setRequiresConsent(true);
    countly.enableTempConsentMode();
    startRemoteConfig(countly);
    countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "registered"));
    countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "own"));
    reason = "consent is not given";
  }
  SUBCASE("while the server turned networking off") {
    Countly &countly = startWithSettings({{"networking", false}});
    countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "registered"));
    countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "own"));
    reason = "networking off";
  }

  for (size_t index : {0, 1}) {
    const Downloads::Result result = downloads->at(index);
    CHECK(result.result == RequestResult::OTHER_ERROR);
    CHECK(result.error.find(reason) != std::string::npos);
    CHECK(result.values.empty());
    CHECK(result.thread != std::this_thread::get_id());
  }
  CHECK(rcRequests().empty());
}

TEST_CASE("Remote config: an answer for the previous user or app is not used, and its callback gets an error") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  hold_rc_answers = true;
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "running"));
  countly.remoteConfig().downloadSpecificKeys({"color"}, Downloads::callback(downloads, "waiting"));
  REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
  std::string parameter = "device_id";
  std::string value = "second-user";

  SUBCASE("a device ID change without merge") { countly.setDeviceID("second-user", false); }
  SUBCASE("a device ID change with merge") { countly.setDeviceID("second-user", true); }
  SUBCASE("an app key change") {
    countly.changeAppKey("SECOND_APP_KEY");
    parameter = "app_key";
    value = "SECOND_APP_KEY";
    // the request for the new app does not wait for the one that is on its way
    CHECK(waitUntilTrue([] { return rcRequests().size() == 2; }));
  }
  hold_rc_answers = false;

  downloads->at(1);
  for (size_t index : {0, 1}) {
    const Downloads::Result result = downloads->at(index);
    if (result.callback == "running") {
      CHECK(result.result == RequestResult::OTHER_ERROR);
      CHECK(result.error.find("changed before the answer arrived") != std::string::npos);
      CHECK(result.values.empty());
    } else {
      CHECK(result.result == RequestResult::SUCCESS);
    }
  }
  REQUIRE(rcRequests().size() == 2);
  CHECK(rcRequests()[1][parameter] == value);
  CHECK(countly.remoteConfig().getValue("color").value == "red");
}

TEST_CASE("Remote config: callbacks can call the SDK") {
  Countly &countly = prepareRemoteConfig();
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  startRemoteConfig(countly);
  std::atomic<unsigned long long> own_id{0};
  std::atomic<int> calls{0};
  own_id = countly.remoteConfig().registerDownloadCallback([&countly, &own_id, &calls, downloads](RequestResult, const std::string &, bool, const std::map<std::string, RCData> &) {
    calls++;
    CHECK(countly.remoteConfig().getValue("color").value == "red");
    countly.remoteConfig().removeDownloadCallback(own_id);
    countly.setDeviceID("second-user", false);
    countly.RecordEvent("values arrived", 1);
    countly.remoteConfig().enrollIntoABTestsForKeys({"color"});
    countly.remoteConfig().downloadSpecificKeys({"color"}, Downloads::callback(downloads, "from the callback"));
  });
  countly.remoteConfig().downloadAllKeys();

  CHECK(downloads->at(0).result == RequestResult::SUCCESS);
  CHECK(calls == 1);
  CHECK(countly.getDeviceID() == "second-user");
}

TEST_CASE("Remote config: a removed callback is not called, and an exception of a callback ends nothing") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  std::atomic<unsigned long long> third{0};
  countly.remoteConfig().registerDownloadCallback([&countly, &third](RequestResult, const std::string &, bool, const std::map<std::string, RCData> &) {
    countly.remoteConfig().removeDownloadCallback(third);
    throw std::runtime_error("a mistake of the app");
  });
  const unsigned long long second = countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "second"));
  third = countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "third"));
  CHECK(second != third);
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "own"));
  downloads->at(1);
  CHECK(downloads->names() == std::vector<std::string>{"second", "own"});

  countly.remoteConfig().removeDownloadCallback(second);
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "own"));
  downloads->at(2);
  CHECK(downloads->names() == std::vector<std::string>{"second", "own", "own"});

  CHECK(countly.remoteConfig().registerDownloadCallback(nullptr) == 0);
  CHECK(logCode(countly, "w700") == 1);
}

TEST_CASE("Remote config: what a callback holds can call the SDK when it is destroyed") {
  struct Screen {
    Countly &countly;
    const unsigned long long id;
    Screen(Countly &sdk, unsigned long long callback) : countly(sdk), id(callback) {}
    Screen(const Screen &) = delete;
    Screen &operator=(const Screen &) = delete;
    ~Screen() { countly.remoteConfig().removeDownloadCallback(id); }
  };
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  hold_rc_answers = true;
  {
    const unsigned long long id = countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "registered"));
    const std::shared_ptr<Screen> screen = std::make_shared<Screen>(countly, id);
    countly.remoteConfig().downloadAllKeys([screen](RequestResult, const std::string &, bool, const std::map<std::string, RCData> &) {});
  }
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "own"));
  hold_rc_answers = false;
  downloads->at(1);
  // the first download ended and took its screen with it, so only its own callback gets the second one
  CHECK(downloads->names() == std::vector<std::string>{"registered", "own"});
}

TEST_CASE("Remote config: a registered callback keeps its own state between the downloads") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  const std::shared_ptr<std::atomic<int>> counted = std::make_shared<std::atomic<int>>(0);
  int calls = 0;
  countly.remoteConfig().registerDownloadCallback([calls, counted](RequestResult, const std::string &, bool, const std::map<std::string, RCData> &) mutable { *counted = ++calls; });
  countly.remoteConfig().downloadSpecificKeys({"a"});
  countly.remoteConfig().downloadSpecificKeys({"b"});
  countly.remoteConfig().downloadSpecificKeys({"c"}, Downloads::callback(downloads, "last"));
  downloads->at(0);
  CHECK(*counted == 3);
}

TEST_CASE("Remote config: calls for the same values share one download while they wait") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  hold_rc_answers = true;
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "running"));
  REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
  for (int call = 0; call < 20; call++) {
    countly.updateRemoteConfig();
    countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all"));
    countly.remoteConfig().downloadSpecificKeys({"color"}, Downloads::callback(downloads, "some"));
  }
  hold_rc_answers = false;
  downloads->at(40);
  CHECK(rcRequests().size() == 3);
  std::vector<std::string> expected = {"running"};
  expected.insert(expected.end(), 20, "all");
  expected.insert(expected.end(), 20, "some");
  CHECK(downloads->names() == expected);
  CHECK(downloads->at(20).values.at("download").value == 2);
}

TEST_CASE("Remote config: a download that waits is not sent after the server turned networking off") {
  Countly &countly = prepareWithSettingsFetch();
  startRemoteConfig(countly);
  REQUIRE(waitUntilTrue([] { return requestsOf("sc").size() == 1; }));
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  hold_rc_answers = true;
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "running"));
  REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "waiting"));
  answerWith([](const ServerRequest &request) { return request.params.at("method") == "sc" ? answerOf({{"v", 1}, {"t", 1700000000001}, {"c", json({{"networking", false}})}}) : answerOf({{"color", "red"}}); });
  // the SDK asks the new server for its settings, and they turn networking off
  countly.changeServerUrl("http://second.countly.notarealdomain", 0);
  REQUIRE(waitUntilTrue([] { return requestsOf("sc").size() == 2; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  hold_rc_answers = false;
  CHECK(downloads->at(1).result == RequestResult::OTHER_ERROR);
  CHECK(downloads->at(1).error.find("networking off") != std::string::npos);
  CHECK(rcRequests().size() == 1);
}

TEST_CASE("Remote config: what the callbacks hold is destroyed before the instance is") {
  prepareRemoteConfig();
  static std::atomic<int> destroyed{0};
  destroyed = 0;
  struct Held {
    ~Held() { destroyed++; }
  };
  std::shared_ptr<Countly> sdk = std::make_shared<Countly>();
  sdk->setHTTPClient(remoteConfigClient);
  sdk->disableHealthCheck();
  sdk->disableSDKBehaviorSettingsUpdates();
  sdk->enableImmediateRequestOnStop();
  sdk->setDeviceID(COUNTLY_TEST_DEVICE_ID);
  startRemoteConfig(*sdk);
  hold_rc_answers = true;
  for (int call = 0; call < 3; call++) {
    const std::shared_ptr<Held> held = std::make_shared<Held>();
    const RCDownloadCallback callback = [held](RequestResult, const std::string &, bool, const std::map<std::string, RCData> &) {};
    if (call == 0) {
      sdk->remoteConfig().registerDownloadCallback(callback);
    } else {
      // the first one is on its way, the second one waits
      sdk->remoteConfig().downloadAllKeys(callback);
      REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    }
  }
  CHECK(destroyed == 0);
  sdk.reset();
  CHECK(destroyed == 3);
  hold_rc_answers = false;
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
}

TEST_CASE("Remote config: a device ID change with merge") {
  Countly &countly = prepareRemoteConfig();
  countly.enableRemoteConfig();

  SUBCASE("keeps an automatic download that waits from going out before the merge request") {
    hold_rc_answers = true;
    startRemoteConfig(countly);
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    countly.changeServerUrl("http://second.countly.notarealdomain", 0);
    countly.setDeviceID("merged-user", true);
    hold_rc_answers = false;
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(rcRequests().size() == 1);
    countly.processRQDebug();
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 2; }));
    CHECK(rcRequests()[1]["device_id"] == "merged-user");
  }

  SUBCASE("is followed by a download also when the server turned tracking off, so that no merge request is sent") {
    countly.setSDKBehaviorSettings("{\"v\":1,\"t\":1700000000000,\"c\":{\"tracking\":false}}");
    startRemoteConfig(countly);
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    countly.setDeviceID("merged-user", true);
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 2; }));
    CHECK(rcRequests()[1]["device_id"] == "merged-user");
  }

  SUBCASE("is followed by a download also when the app deletes the merge request with flushQueues") {
    startRemoteConfig(countly);
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    countly.setDeviceID("merged-user", true);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK(rcRequests().size() == 1);
    countly.flushQueues();
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 2; }));
    CHECK(rcRequests()[1]["device_id"] == "merged-user");
  }
}

TEST_CASE("Remote config: the log names the request that was not sent") {
  Countly &countly = prepareRemoteConfig();
  clearCapturedLogs();
  countly.setLogger(captureLog);
  countly.setRequiresConsent(true);
  startRemoteConfig(countly);
  countly.remoteConfig().downloadAllKeys();
  CHECK(waitUntilTrue([] { return capturedLogContains("The request [rc] was not successful"); }));
}

TEST_CASE("Remote config: no callback starts after stop()") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  hold_rc_answers = true;
  countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "registered"));
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "running"));
  REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "waiting"));
  countly.stop();
  hold_rc_answers = false;
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "after stop"));
  CHECK(countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "registered after stop")) == 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK(downloads->count() == 0);
  CHECK(rcRequests().size() == 1);
}

TEST_CASE("Remote config: the values can still be read and deleted after stop()") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all"));
  downloads->at(0);
  countly.stop();
  CHECK(countly.remoteConfig().getValue("color").value == "red");
  countly.remoteConfig().clearAll();
  CHECK(countly.remoteConfig().getValues().empty());
#ifdef COUNTLY_USE_SQLITE
  Countly &next = prepareRemoteConfig(true);
  startRemoteConfig(next);
  CHECK(next.remoteConfig().getValues().empty());
#endif
}

TEST_CASE("Remote config: a download that waits carries no metrics after their consent was removed") {
  Countly &countly = prepareRemoteConfig();
  countly.setRequiresConsent(true);
  countly.setConsentEnabled({"remote-config", "metrics"});
  startRemoteConfig(countly);
  hold_rc_answers = true;
  countly.remoteConfig().downloadAllKeys();
  REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
  countly.remoteConfig().downloadAllKeys();
  countly.removeConsent({"metrics"});
  hold_rc_answers = false;
  REQUIRE(waitUntilTrue([] { return rcRequests().size() == 2; }));
  CHECK(rcRequests()[0].count("metrics") == 1);
  CHECK(rcRequests()[1].count("metrics") == 0);
}

TEST_CASE("Remote config: destroying an instance waits for a callback that is running") {
  clearSDK();
  prepareRemoteConfig();
  std::shared_ptr<Countly> sdk = std::make_shared<Countly>();
  sdk->setHTTPClient(remoteConfigClient);
  sdk->disableHealthCheck();
  sdk->disableSDKBehaviorSettingsUpdates();
  sdk->enableImmediateRequestOnStop();
  sdk->setDeviceID(COUNTLY_TEST_DEVICE_ID);
  startRemoteConfig(*sdk);
  static std::atomic<bool> entered{false};
  static std::atomic<bool> left{false};
  entered = false;
  left = false;

  SUBCASE("on another thread") {
    Countly *instance = sdk.get();
    sdk->remoteConfig().downloadAllKeys([instance](RequestResult, const std::string &, bool, const std::map<std::string, RCData> &) {
      entered = true;
      std::this_thread::sleep_for(std::chrono::milliseconds(300));
      // the instance is still whole for the callback
      CHECK(instance->remoteConfig().getValue("color").value == "red");
      left = true;
    });
    REQUIRE(waitUntilTrue([] { return entered.load(); }));
    sdk.reset();
    CHECK(left.load());
  }

  SUBCASE("but not when the callback itself destroys it") {
    sdk->remoteConfig().downloadAllKeys([&sdk](RequestResult, const std::string &, bool, const std::map<std::string, RCData> &) {
      sdk.reset();
      left = true;
    });
    CHECK(waitUntilTrue([] { return left.load(); }));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
}

TEST_CASE("Remote config: reading and deleting the stored values") {
  Countly &countly = prepareRemoteConfig();
  CHECK(countly.remoteConfig().getValues().empty());
  CHECK(countly.remoteConfig().getValue("color").value.is_null());
  CHECK(logCode(countly, "w101") == 2);
  startRemoteConfig(countly);
  answerWith([](const ServerRequest &) { return answerOf({{"text", "red"}, {"number", 1.5}, {"flag", false}, {"nothing", nullptr}, {"list", json::array({1, "two"})}, {"object", json({{"a", 1}})}}); });
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all"));
  REQUIRE(downloads->at(0).result == RequestResult::SUCCESS);

  CHECK(countly.remoteConfig().getValues().size() == 6);
  CHECK(countly.remoteConfig().getValue("text").value == "red");
  CHECK(countly.remoteConfig().getValue("number").value == 1.5);
  CHECK(countly.remoteConfig().getValue("flag").value == false);
  CHECK(countly.remoteConfig().getValue("list").value.size() == 2);
  CHECK(countly.remoteConfig().getValue("object").value["a"] == 1);
  const RCData missing = countly.remoteConfig().getValue("not there");
  CHECK(missing.value.is_null());
  CHECK(missing.isCurrentUsersData);
  CHECK(countly.remoteConfig().getValues().size() == 6);

  countly.remoteConfig().clearAll();
  CHECK(countly.remoteConfig().getValues().empty());
#ifdef COUNTLY_USE_SQLITE
  Countly &next = prepareRemoteConfig(true);
  startRemoteConfig(next);
  CHECK(next.remoteConfig().getValues().empty());
#endif
}

TEST_CASE("Remote config: value caching keeps the values of the previous user, marked") {
  Countly &countly = prepareRemoteConfig();
  countly.enableRemoteConfigValueCaching();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all"));
  downloads->at(0);
  CHECK(countly.remoteConfig().getValue("color").isCurrentUsersData);

  SUBCASE("a device ID change without merge") { countly.setDeviceID("second-user", false); }
  SUBCASE("a device ID change with merge") { countly.setDeviceID("second-user", true); }
  CHECK(countly.remoteConfig().getValue("color").value == "red");
  CHECK_FALSE(countly.remoteConfig().getValue("color").isCurrentUsersData);
  CHECK_FALSE(countly.remoteConfig().getValue("download").isCurrentUsersData);

  answerWith([](const ServerRequest &) { return answerOf({{"color", "blue"}}); });
  countly.remoteConfig().downloadSpecificKeys({"color"}, Downloads::callback(downloads, "some"));
  downloads->at(1);
  CHECK(countly.remoteConfig().getValue("color").value == "blue");
  CHECK(countly.remoteConfig().getValue("color").isCurrentUsersData);
  CHECK_FALSE(countly.remoteConfig().getValue("download").isCurrentUsersData);

  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all"));
  downloads->at(2);
  CHECK(countly.remoteConfig().getValues().size() == 1);

  countly.changeAppKey("SECOND_APP_KEY");
  CHECK(countly.remoteConfig().getValue("color").value == "blue");
  CHECK_FALSE(countly.remoteConfig().getValue("color").isCurrentUsersData);
}

#ifdef COUNTLY_USE_SQLITE
TEST_CASE("Remote config: value caching at the next start") {
  Countly &first = prepareRemoteConfig();
  first.enableRemoteConfigValueCaching();
  startRemoteConfig(first);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  first.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all"));
  downloads->at(0);

  Countly &second = prepareRemoteConfig(true);
  second.enableRemoteConfigValueCaching();
  second.setDeviceID("second-user");
  startRemoteConfig(second);
  CHECK(second.remoteConfig().getValue("color").value == "red");
  CHECK_FALSE(second.remoteConfig().getValue("color").isCurrentUsersData);

  // still the value of another user, also when this user comes back
  Countly &third = prepareRemoteConfig(true);
  third.enableRemoteConfigValueCaching();
  third.setDeviceID("second-user");
  startRemoteConfig(third);
  CHECK(third.remoteConfig().getValue("color").value == "red");
  CHECK_FALSE(third.remoteConfig().getValue("color").isCurrentUsersData);
}

TEST_CASE("Remote config: stored values that can't be read are deleted") {
  Countly &first = prepareRemoteConfig();
  startRemoteConfig(first);
  Countly::halt();
  sqlite3 *database = nullptr;
  REQUIRE(sqlite3_open(TEST_DATABASE_NAME, &database) == SQLITE_OK);
  REQUIRE(sqlite3_exec(database, "INSERT OR REPLACE INTO RemoteConfig (Key, StateData) VALUES (1, '{\"values\": [1');", nullptr, nullptr, nullptr) == SQLITE_OK);
  sqlite3_close(database);

  Countly &second = prepareRemoteConfig(true);
  startRemoteConfig(second);
  CHECK(second.remoteConfig().getValues().empty());
  CHECK(logCode(second, "e503") == 1);

  // the count of the run before is still there, and this start finds nothing unreadable any more
  Countly &third = prepareRemoteConfig(true);
  startRemoteConfig(third);
  CHECK(logCode(third, "e503") == 1);
}
#endif

TEST_CASE("A/B tests: enrolling and leaving go through the request queue") {
  Countly &countly = prepareRemoteConfig();
  countly.setSalt("test-salt");
  startRemoteConfig(countly);

  SUBCASE("enrollIntoABTestsForKeys goes to /o/sdk") {
    countly.remoteConfig().enrollIntoABTestsForKeys({"color", "", "a&b=c"});
    CHECK(countly.checkRQSize() == 1);
    CHECK(requestsOf("ab").empty());
    countly.processRQDebug();
    REQUIRE(requestsOf("ab").size() == 1);
    const ServerRequest request = requestsOf("ab")[0];
    CHECK(request.url == "/o/sdk");
    CHECK(json::parse(request.params.at("keys")) == json::array({"color", "a&b=c"}));
    CHECK(request.params.at("device_id") == COUNTLY_TEST_DEVICE_ID);
    CHECK(request.params.at("rr") == "0");
    CHECK(request.body.find("new_end_point") == std::string::npos);
    const std::string::size_type checksum = request.body.find("&checksum256=");
    REQUIRE(checksum != std::string::npos);
    CHECK(countly.calculateChecksum("test-salt", request.body.substr(0, checksum)) == request.params.at("checksum256"));
    CHECK(countly.checkRQSize() == 0);
  }

  SUBCASE("exitABTestsForKeys goes to /i, with the keys or for all A/B tests") {
    countly.remoteConfig().exitABTestsForKeys({"color"});
    countly.remoteConfig().exitABTestsForKeys();
    countly.processRQDebug();
    const std::vector<ServerRequest> requests = requestsOf("ab_opt_out");
    REQUIRE(requests.size() == 2);
    CHECK(requests[0].url == "/i");
    CHECK(requests[0].params.at("keys") == "[\"color\"]");
    CHECK(requests[1].url == "/i");
    CHECK_FALSE(requests[1].params.count("keys"));
  }

  SUBCASE("a call without a valid key is ignored") {
    countly.remoteConfig().enrollIntoABTestsForKeys({});
    countly.remoteConfig().enrollIntoABTestsForKeys({""});
    countly.remoteConfig().exitABTestsForKeys({"", ""});
    CHECK(countly.checkRQSize() == 0);
    CHECK(logCode(countly, "w700") == 6);
  }
}

#ifdef COUNTLY_USE_SQLITE
TEST_CASE("A/B tests: an enroll request that is sent at the next start still goes to /o/sdk") {
  Countly &first = prepareRemoteConfig();
  startRemoteConfig(first);
  first.remoteConfig().enrollIntoABTestsForKeys({"color"});
  Countly &second = prepareRemoteConfig(true);
  startRemoteConfig(second);
  second.processRQDebug();
  REQUIRE(requestsOf("ab").size() == 1);
  CHECK(requestsOf("ab")[0].url == "/o/sdk");
}
#endif

TEST_CASE("A/B tests: calls that must not record anything are ignored") {
  SUBCASE("before start()") {
    Countly &countly = prepareRemoteConfig();
    countly.remoteConfig().enrollIntoABTestsForKeys({"color"});
    countly.remoteConfig().exitABTestsForKeys();
    CHECK(logCode(countly, "w101") == 2);
    startRemoteConfig(countly);
    CHECK(countly.checkRQSize() == 0);
  }
  SUBCASE("without the consent") {
    Countly &countly = prepareRemoteConfig();
    countly.setRequiresConsent(true);
    startRemoteConfig(countly);
    const int queued = countly.checkRQSize();
    countly.remoteConfig().enrollIntoABTestsForKeys({"color"});
    countly.remoteConfig().exitABTestsForKeys();
    CHECK(countly.checkRQSize() == queued);
  }
  SUBCASE("while the server turned tracking off") {
    Countly &countly = startWithSettings({{"tracking", false}});
    countly.remoteConfig().enrollIntoABTestsForKeys({"color"});
    CHECK(countly.checkRQSize() == 0);
    const std::shared_ptr<Answer> answer = std::make_shared<Answer>();
    countly.remoteConfig().testingEnrollIntoVariant("color", "A", Answer::callback(answer));
    REQUIRE(answer->wait());
    CHECK(answer->result == RequestResult::OTHER_ERROR);
    CHECK(requestsOf("ab_enroll_variant").empty());
  }
  SUBCASE("a download enrolls nobody while the server turned tracking off") {
    Countly &countly = prepareRemoteConfig();
    countly.enrollABOnRCDownload();
    countly.setSDKBehaviorSettings("{\"v\":1,\"t\":1700000000000,\"c\":{\"tracking\":false}}");
    startRemoteConfig(countly);
    countly.remoteConfig().downloadAllKeys();
    REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
    CHECK_FALSE(rcRequests()[0].count("oi"));
  }
}

TEST_CASE("A/B tests: reading a value enrolls the user only when there is one") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  CHECK(countly.remoteConfig().getAllValuesAndEnroll().empty());
  CHECK(countly.checkRQSize() == 0);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all"));
  downloads->at(0);

  CHECK(countly.remoteConfig().getValueAndEnroll("not there").value.is_null());
  CHECK(countly.checkRQSize() == 0);
  CHECK(countly.remoteConfig().getValueAndEnroll("color").value == "red");
  CHECK(countly.remoteConfig().getAllValuesAndEnroll().size() == 2);
  countly.processRQDebug();
  REQUIRE(requestsOf("ab").size() == 2);
  CHECK(requestsOf("ab")[0].params.at("keys") == "[\"color\"]");
  CHECK(requestsOf("ab")[1].params.at("keys") == "[\"color\",\"download\"]");
}

TEST_CASE("A/B tests: variants and experiments for testing") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  answerWith([](const ServerRequest &request) {
    if (request.params.at("method") == "ab_fetch_variants") {
      return answerOf(json::parse(R"({"color": [{"name": "Control", "value": "red"}, {"name": "A", "value": "blue"}, 5], "size": []})"));
    }
    return answerOf(json::parse(R"([{"id": "1", "name": "Colors", "description": "Which one", "currentVariant": "A", "variants": {"Control": {"color": "red"}, "A": {"color": "blue", "size": 2}}},
                                    {"id": "2", "name": "Sizes", "description": null, "currentVariant": null, "variants": {}}, {"name": "without an ID"}])"));
  });
  CHECK(countly.remoteConfig().testingGetAllVariants().empty());
  CHECK(countly.remoteConfig().testingGetAllExperimentInfo().empty());

  const std::shared_ptr<Answer> variants = std::make_shared<Answer>();
  countly.remoteConfig().testingDownloadVariantInformation(Answer::callback(variants));
  REQUIRE(variants->wait());
  CHECK(variants->result == RequestResult::SUCCESS);
  CHECK(variants->error == "");
  CHECK(requestsOf("ab_fetch_variants")[0].url == "/o/sdk");
  CHECK(countly.remoteConfig().testingGetVariantsForKey("color") == std::vector<std::string>{"Control", "A"});
  CHECK(countly.remoteConfig().testingGetVariantsForKey("size").empty());
  CHECK(countly.remoteConfig().testingGetAllVariants().size() == 1);

  const std::shared_ptr<Answer> experiments = std::make_shared<Answer>();
  countly.remoteConfig().testingDownloadExperimentInformation(Answer::callback(experiments));
  REQUIRE(experiments->wait());
  CHECK(experiments->result == RequestResult::SUCCESS);
  const std::map<std::string, ExperimentInformation> tests = countly.remoteConfig().testingGetAllExperimentInfo();
  REQUIRE(tests.size() == 2);
  CHECK(tests.at("1").experimentName == "Colors");
  CHECK(tests.at("1").experimentDescription == "Which one");
  CHECK(tests.at("1").currentVariant == "A");
  CHECK(tests.at("1").variants.at("A").at("size") == 2);
  CHECK(tests.at("2").experimentID == "2");
  CHECK(tests.at("2").currentVariant == "");

  answerWith([](const ServerRequest &) { return HTTPResponse{false, json(), 0, ""}; });
  const std::shared_ptr<Answer> failed = std::make_shared<Answer>();
  countly.remoteConfig().testingDownloadVariantInformation(Answer::callback(failed));
  REQUIRE(failed->wait());
  CHECK(failed->result == RequestResult::NETWORK_ISSUE);
  CHECK(countly.remoteConfig().testingGetAllVariants().size() == 1);

  SUBCASE("a device ID change deletes them") { countly.setDeviceID("second-user", false); }
  SUBCASE("an app key change deletes them") { countly.changeAppKey("SECOND_APP_KEY"); }
  CHECK(countly.remoteConfig().testingGetAllVariants().empty());
  CHECK(countly.remoteConfig().testingGetAllExperimentInfo().empty());
}

TEST_CASE("A/B tests: a variant is only taken for the user of the call") {
  Countly &countly = prepareRemoteConfig();
  startRemoteConfig(countly);
  hold_rc_answers = true;
  countly.remoteConfig().downloadAllKeys();
  REQUIRE(waitUntilTrue([] { return rcRequests().size() == 1; }));
  const std::shared_ptr<Answer> first = std::make_shared<Answer>();
  countly.remoteConfig().testingEnrollIntoVariant("color", "A", Answer::callback(first));

  SUBCASE("not for the next one") {
    countly.setDeviceID("second-user", false);
    hold_rc_answers = false;
    REQUIRE(first->wait());
    CHECK(first->result == RequestResult::OTHER_ERROR);
    CHECK(requestsOf("ab_enroll_variant").empty());
  }

  SUBCASE("two calls for the same user both go out") {
    const std::shared_ptr<Answer> second = std::make_shared<Answer>();
    countly.remoteConfig().testingEnrollIntoVariant("size", "B", Answer::callback(second));
    hold_rc_answers = false;
    REQUIRE(second->wait());
    CHECK(first->result == RequestResult::SUCCESS);
    CHECK(second->result == RequestResult::SUCCESS);
    CHECK(requestsOf("ab_enroll_variant").size() == 2);
  }
}

TEST_CASE("A/B tests: an enroll call during a user change is never recorded for the next user, who gave no consent") {
  Countly &countly = prepareRemoteConfig();
  countly.setRequiresConsent(true);
  startRemoteConfig(countly);
  const int users = 150;
  for (int user = 0; user < users; user++) {
    countly.giveConsent({"remote-config"});
    std::atomic<bool> go{false};
    std::thread enroll([&countly, &go, user] {
      while (!go) {
      }
      countly.remoteConfig().enrollIntoABTestsForKeys({"user-" + std::to_string(user)});
    });
    go = true;
    countly.setDeviceID("user-" + std::to_string(user + 1), false);
    enroll.join();
  }
  while (countly.checkRQSize() > 0) {
    countly.processRQDebug();
  }
  for (const ServerRequest &request : requestsOf("ab")) {
    const std::string user = request.params.at("device_id");
    CHECK(request.params.at("keys") == "[\"" + (user == COUNTLY_TEST_DEVICE_ID ? "user-0" : user) + "\"]");
  }
}

TEST_CASE("A/B tests: taking a variant for testing") {
  Countly &countly = prepareRemoteConfig();
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  const std::shared_ptr<Answer> answer = std::make_shared<Answer>();

  SUBCASE("deletes the values, which belong to the earlier variant") {
    startRemoteConfig(countly);
    countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all"));
    downloads->at(0);
    countly.remoteConfig().testingEnrollIntoVariant("color", "A", Answer::callback(answer));
    REQUIRE(answer->wait());
    CHECK(answer->result == RequestResult::SUCCESS);
    REQUIRE(requestsOf("ab_enroll_variant").size() == 1);
    CHECK(requestsOf("ab_enroll_variant")[0].url == "/i");
    CHECK(requestsOf("ab_enroll_variant")[0].params.at("key") == "color");
    CHECK(requestsOf("ab_enroll_variant")[0].params.at("variant") == "A");
    CHECK(countly.remoteConfig().getValues().empty());
    CHECK(rcRequests().size() == 1);
  }

  SUBCASE("marks the values with value caching, and downloads them again with automatic downloads") {
    countly.enableRemoteConfig();
    countly.enableRemoteConfigValueCaching();
    countly.remoteConfig().registerDownloadCallback(Downloads::callback(downloads, "registered"));
    startRemoteConfig(countly);
    downloads->at(0);
    hold_rc_answers = true;
    countly.remoteConfig().testingEnrollIntoVariant("color", "A", Answer::callback(answer));
    REQUIRE(answer->wait());
    CHECK(countly.remoteConfig().getValue("color").value == "red");
    CHECK_FALSE(countly.remoteConfig().getValue("color").isCurrentUsersData);
    hold_rc_answers = false;
    CHECK(downloads->at(1).result == RequestResult::SUCCESS);
    CHECK(countly.remoteConfig().getValue("color").isCurrentUsersData);
  }

  SUBCASE("changes nothing when the server refuses it") {
    startRemoteConfig(countly);
    countly.remoteConfig().downloadAllKeys(Downloads::callback(downloads, "all"));
    downloads->at(0);
    answerWith([](const ServerRequest &) { return HTTPResponse{false, json({{"result", "Variant not found"}}), 400, ""}; });
    countly.remoteConfig().testingEnrollIntoVariant("color", "B", Answer::callback(answer));
    REQUIRE(answer->wait());
    CHECK(answer->result == RequestResult::OTHER_ERROR);
    CHECK(answer->error.find("Variant not found") != std::string::npos);
    CHECK(countly.remoteConfig().getValue("color").value == "red");
  }

  SUBCASE("needs a key and a variant") {
    startRemoteConfig(countly);
    countly.remoteConfig().testingEnrollIntoVariant("color", "", Answer::callback(answer));
    REQUIRE(answer->wait());
    CHECK(answer->result == RequestResult::OTHER_ERROR);
    CHECK(requestsOf("ab_enroll_variant").empty());
    CHECK(logCode(countly, "w700") == 1);
  }
}

TEST_CASE("Remote config: calls from several threads while the user changes") {
  Countly &countly = prepareRemoteConfig();
  countly.enableRemoteConfig();
  countly.enableRemoteConfigValueCaching();
  startRemoteConfig(countly);
  const std::shared_ptr<Downloads> downloads = std::make_shared<Downloads>();
  std::vector<std::thread> threads;
  for (int number = 0; number < 4; number++) {
    threads.emplace_back([&countly, downloads, number] {
      for (int round = 0; round < 25; round++) {
        const unsigned long long id = countly.remoteConfig().registerDownloadCallback([](RequestResult, const std::string &, bool, const std::map<std::string, RCData> &) {});
        countly.remoteConfig().downloadSpecificKeys({"color"}, Downloads::callback(downloads, "own"));
        countly.remoteConfig().getValues();
        countly.remoteConfig().getValueAndEnroll("color");
        if (number == 0) {
          countly.setDeviceID("user-" + std::to_string(round), round % 2 == 0);
        }
        if (number == 1 && round % 5 == 0) {
          countly.changeAppKey("APP_KEY_" + std::to_string(round));
          countly.remoteConfig().clearAll();
        }
        countly.remoteConfig().removeDownloadCallback(id);
      }
    });
  }
  for (std::thread &thread : threads) {
    thread.join();
  }
  CHECK(waitUntilTrue([downloads] { return downloads->count() == 100; }));
}
