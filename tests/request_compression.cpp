#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "countly.hpp"
#include "countly/request_builder.hpp"
#include "countly/request_module.hpp"
#include "countly/storage_module_memory.hpp"
#include "doctest.h"
#include "nlohmann/json.hpp"
#include "test_utils.hpp"

#ifdef COUNTLY_USE_ZLIB
#include <zlib.h>
#endif

using namespace cly;
using namespace test_utils;
using json = nlohmann::json;

namespace {
#ifdef COUNTLY_USE_ZLIB
const char *const COMPRESSED_PATH = "/i?content_encoding=gzip";
#endif

struct SentRequest {
  std::string path;
  std::string body;
};

/**
 * A server as the fake HTTP client plays it: it answers the behavior settings fetches with 'settings', keeps the body
 * of every request as it arrived, and answers compressed requests with 'compressedAnswer' when that has a status code.
 */
struct CompressionServer {
  std::mutex mutex;
  json settings;
  HTTPResponse compressedAnswer;
  std::vector<std::string> settingsFetches;
  std::vector<SentRequest> requests;

  void reset(const json &settingsAnswer) {
    std::lock_guard<std::mutex> lock(mutex);
    settings = settingsAnswer;
    compressedAnswer = HTTPResponse{true, json(), 0, ""};
    settingsFetches.clear();
    requests.clear();
  }

  void answerSettingsWith(const json &settingsAnswer) {
    std::lock_guard<std::mutex> lock(mutex);
    settings = settingsAnswer;
  }

  void answerCompressedWith(const HTTPResponse &answer) {
    std::lock_guard<std::mutex> lock(mutex);
    compressedAnswer = answer;
  }

  size_t fetchCount() {
    std::lock_guard<std::mutex> lock(mutex);
    return settingsFetches.size();
  }

  std::string fetch(size_t index) {
    std::lock_guard<std::mutex> lock(mutex);
    return settingsFetches.at(index);
  }

  std::vector<SentRequest> sent() {
    std::lock_guard<std::mutex> lock(mutex);
    return requests;
  }

  void forgetRequests() {
    std::lock_guard<std::mutex> lock(mutex);
    requests.clear();
  }
};

CompressionServer server;

const json SETTINGS_WITH_GZIP = {{"v", 2}, {"t", 1}, {"c", json::object()}, {"gzip", true}};
const json SETTINGS_WITHOUT_GZIP = {{"v", 2}, {"t", 1}, {"c", json::object()}};

HTTPResponse compressionClient(bool use_post, const std::string &path, const std::string &data) {
  (void)use_post;
  std::lock_guard<std::mutex> lock(server.mutex);
  if (path == "/o/sdk" && data.find("method=sc") != std::string::npos) {
    server.settingsFetches.push_back(data);
    return HTTPResponse{true, server.settings, 200, server.settings.dump()};
  }
  server.requests.push_back(SentRequest{path, data});
  if (path.find("content_encoding=gzip") != std::string::npos && server.compressedAnswer.status_code != 0) {
    return server.compressedAnswer;
  }
  return HTTPResponse{true, json({{"result", "Success"}}), 200, "{\"result\":\"Success\"}"};
}

bool waitFor(std::function<bool()> condition) {
  const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    if (condition()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return condition();
}

#ifdef COUNTLY_USE_CUSTOM_SHA256
std::string fakeSha256(const std::string &data) {
  (void)data;
  return std::string(64, '0');
}
#endif

bool isGzip(const std::string &body) { return body.size() > 2 && static_cast<unsigned char>(body[0]) == 0x1f && static_cast<unsigned char>(body[1]) == 0x8b; }

Countly &prepareCompression(const json &settingsAnswer) {
  clearSDK();
  clearCapturedLogs();
  server.reset(settingsAnswer);
  Countly &countly = Countly::getInstance();
  countly.setLogger(captureLog);
  countly.setHTTPClient(compressionClient);
  countly.disableHealthCheck();
  countly.enableManualSessionControl();
  countly.enableImmediateRequestOnStop();
  countly.setUpdateInterval(600000);
  countly.setFailedRequestCooldown(1);
  countly.setDeviceID(COUNTLY_TEST_DEVICE_ID);
  countly.SetPath(TEST_DATABASE_NAME);
#ifdef COUNTLY_USE_CUSTOM_SHA256
  countly.setSha256(fakeSha256);
#endif
  return countly;
}

/**
 * Starts the SDK and waits until the answer of the behavior settings fetch at start was handled.
 */
void startAndWaitForSettings(Countly &countly) {
  countly.start(COUNTLY_TEST_APP_KEY, COUNTLY_TEST_HOST, COUNTLY_TEST_PORT);
  REQUIRE(waitFor([] { return capturedLogContains("_fetchConfigFromServerHTTP, SDK config"); }));
}

/**
 * Records enough events for a request body over 1 KB and sends them; returns the request as the server got it.
 */
SentRequest sendLargeRequest(Countly &countly) {
  server.forgetRequests();
  for (int index = 0; index < 30; index++) {
    countly.RecordEvent("compression_probe_event_" + std::to_string(index), 1);
  }
  countly.flushEvents();
  countly.processRQDebug();
  const std::vector<SentRequest> sent = server.sent();
  REQUIRE(sent.size() == 1);
  return sent[0];
}

#ifdef COUNTLY_USE_ZLIB
std::string gunzip(const std::string &compressed) {
  z_stream stream = z_stream();
  REQUIRE(inflateInit2(&stream, 15 + 16) == Z_OK);
  std::string plain(4 * 1024 * 1024, '\0');
  stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(compressed.data()));
  stream.avail_in = static_cast<uInt>(compressed.size());
  stream.next_out = reinterpret_cast<Bytef *>(&plain[0]);
  stream.avail_out = static_cast<uInt>(plain.size());
  const int result = inflate(&stream, Z_FINISH);
  const uLong written = stream.total_out;
  inflateEnd(&stream);
  REQUIRE(result == Z_STREAM_END);
  plain.resize(written);
  return plain;
}

/**
 * A request module of its own, with compression on and an HTTP client that keeps what it is given.
 */
struct ModuleFixture {
  std::shared_ptr<CountlyConfiguration> configuration = std::make_shared<CountlyConfiguration>(COUNTLY_TEST_APP_KEY, COUNTLY_TEST_HOST);
  std::shared_ptr<LoggerModule> logger = std::make_shared<LoggerModule>();
  std::shared_ptr<RequestBuilder> requestBuilder = std::make_shared<RequestBuilder>(configuration, logger);
  std::shared_ptr<StorageModuleMemory> storageModule = std::make_shared<StorageModuleMemory>(configuration, logger);
  std::vector<SentRequest> sent;
  HTTPResponse answer{true, json({{"result", "Success"}}), 200, "{\"result\":\"Success\"}"};
  std::shared_ptr<RequestModule> requestModule;

  ModuleFixture() {
    configuration->requestCompressionEnabled = true;
#ifdef COUNTLY_USE_CUSTOM_SHA256
    configuration->sha256_function = fakeSha256;
#endif
    configuration->http_client_function = [this](bool, const std::string &path, const std::string &data) {
      sent.push_back(SentRequest{path, data});
      return answer;
    };
    storageModule->init();
    requestModule = std::make_shared<RequestModule>(configuration, logger, requestBuilder, storageModule);
    requestModule->setCompressedBodiesAccepted(true, requestModule->currentServer());
  }

  /**
   * Hands over the requests the HTTP client got since the last call.
   */
  std::vector<SentRequest> takeSent() {
    std::vector<SentRequest> taken;
    taken.swap(sent);
    return taken;
  }

  SentRequest send(const std::string &body, const std::string &path = "/i") {
    takeSent();
    requestModule->sendHTTP(path, body);
    const std::vector<SentRequest> requests = takeSent();
    REQUIRE(requests.size() == 1);
    return requests[0];
  }
};

std::string formBody(size_t size) { return "events=" + std::string(size - 7, 'a'); }
#endif
} // namespace

TEST_CASE("Request compression is off by default") {
  Countly &countly = prepareCompression(SETTINGS_WITH_GZIP);
  startAndWaitForSettings(countly);

  CHECK(server.fetch(0).find("gzip=") == std::string::npos);
  const SentRequest request = sendLargeRequest(countly);
  CHECK(request.body.size() >= 1024);
  CHECK(request.path == "/i");
  CHECK(request.body.find("app_key=") != std::string::npos);
}

#ifdef COUNTLY_USE_ZLIB
TEST_CASE("With request compression on, the behavior settings fetch asks whether the server reads compressed bodies") {
  Countly &countly = prepareCompression(SETTINGS_WITH_GZIP);
  countly.enableRequestCompression();
  startAndWaitForSettings(countly);

  const std::string fetch = server.fetch(0);
  CHECK((fetch.find("&gzip=1&") != std::string::npos || fetch.compare(0, 7, "gzip=1&") == 0));
}

TEST_CASE("A large request goes compressed after the server said that it reads compressed bodies") {
  Countly &countly = prepareCompression(SETTINGS_WITH_GZIP);
  countly.enableRequestCompression();

  SUBCASE("the body is the gzip data of the plain body, and the path carries the marker") {
    startAndWaitForSettings(countly);
    const SentRequest request = sendLargeRequest(countly);
    CHECK(request.path == COMPRESSED_PATH);
    REQUIRE(isGzip(request.body));
    const std::string plain = gunzip(request.body);
    CHECK(request.body.size() < plain.size());
    CHECK(plain.find("app_key=" COUNTLY_TEST_APP_KEY) != std::string::npos);
    CHECK(plain.find("compression_probe_event_29") != std::string::npos);
    CHECK(plain.find("&rr=0") != std::string::npos);
    CHECK(countly.checkRQSize() == 0);
  }

  SUBCASE("the checksum is part of the plain body that is compressed") {
    countly.setSalt("test-salt");
    startAndWaitForSettings(countly);
    const SentRequest request = sendLargeRequest(countly);
    CHECK(request.path == COMPRESSED_PATH);
    REQUIRE(isGzip(request.body));
    const std::string plain = gunzip(request.body);
    const std::string::size_type checksum = plain.find("&checksum256=");
    REQUIRE(checksum != std::string::npos);
    CHECK(plain.size() - checksum == 13 + 64);
  }

  SUBCASE("a request under 1 KB stays plain") {
    startAndWaitForSettings(countly);
    server.forgetRequests();
    countly.RecordEvent("small", 1);
    countly.flushEvents();
    countly.processRQDebug();
    const std::vector<SentRequest> sent = server.sent();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].body.size() < 1024);
    CHECK(sent[0].path == "/i");
    CHECK(!isGzip(sent[0].body));
  }
}

TEST_CASE("Requests stay plain while the behavior settings answer does not carry gzip true") {
  json settings = SETTINGS_WITHOUT_GZIP;
  SUBCASE("no gzip key") {}
  SUBCASE("gzip false") { settings["gzip"] = false; }
  SUBCASE("gzip as the text true") { settings["gzip"] = "true"; }
  SUBCASE("gzip as the number 1") { settings["gzip"] = 1; }
  SUBCASE("gzip inside the settings object") { settings["c"]["gzip"] = true; }

  Countly &countly = prepareCompression(settings);
  countly.enableRequestCompression();
  startAndWaitForSettings(countly);

  const SentRequest request = sendLargeRequest(countly);
  CHECK(request.path == "/i");
  CHECK(!isGzip(request.body));
}

TEST_CASE("A compressed request that the server refuses goes plain on its next try, and compression stops") {
  Countly &countly = prepareCompression(SETTINGS_WITH_GZIP);
  countly.enableRequestCompression();
  startAndWaitForSettings(countly);

  server.answerCompressedWith(HTTPResponse{false, json({{"result", "Invalid gzip body"}}), 400, "{\"result\":\"Invalid gzip body\"}"});
  const SentRequest refused = sendLargeRequest(countly);
  REQUIRE(refused.path == COMPRESSED_PATH);
  CHECK(countly.checkRQSize() == 1);

  server.forgetRequests();
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  countly.processRQDebug();
  std::vector<SentRequest> sent = server.sent();
  REQUIRE(sent.size() == 1);
  CHECK(sent[0].path == "/i");
  CHECK(sent[0].body == gunzip(refused.body));
  CHECK(countly.checkRQSize() == 0);

  const SentRequest later = sendLargeRequest(countly);
  CHECK(later.path == "/i");
  CHECK(!isGzip(later.body));

  SUBCASE("the next behavior settings answer with gzip true starts compression again") {
    server.answerCompressedWith(HTTPResponse{true, json(), 0, ""});
    clearCapturedLogs();
    countly.setDeviceID("second-user", false);
    REQUIRE(waitFor([] { return capturedLogContains("_fetchConfigFromServerHTTP, SDK config"); }));
    countly.processRQDebug();

    const SentRequest again = sendLargeRequest(countly);
    CHECK(again.path == COMPRESSED_PATH);
    CHECK(isGzip(again.body));
  }

  SUBCASE("a behavior settings answer without gzip keeps requests plain") {
    server.answerSettingsWith(SETTINGS_WITHOUT_GZIP);
    clearCapturedLogs();
    countly.setDeviceID("second-user", false);
    REQUIRE(waitFor([] { return capturedLogContains("_fetchConfigFromServerHTTP, SDK config"); }));
    countly.processRQDebug();

    const SentRequest still = sendLargeRequest(countly);
    CHECK(still.path == "/i");
  }
}

TEST_CASE("A later behavior settings answer without gzip stops compression") {
  Countly &countly = prepareCompression(SETTINGS_WITH_GZIP);
  countly.enableRequestCompression();
  startAndWaitForSettings(countly);
  REQUIRE(sendLargeRequest(countly).path == COMPRESSED_PATH);

  server.answerSettingsWith(SETTINGS_WITHOUT_GZIP);
  clearCapturedLogs();
  countly.setDeviceID("second-user", false);
  REQUIRE(waitFor([] { return capturedLogContains("_fetchConfigFromServerHTTP, SDK config"); }));
  countly.processRQDebug();

  CHECK(sendLargeRequest(countly).path == "/i");
}

TEST_CASE("After a server URL change requests stay plain until the new server says that it reads compressed bodies") {
  Countly &countly = prepareCompression(SETTINGS_WITH_GZIP);
  countly.enableRequestCompression();
  startAndWaitForSettings(countly);
  REQUIRE(sendLargeRequest(countly).path == COMPRESSED_PATH);

  SUBCASE("a new server without gzip gets plain requests") {
    server.answerSettingsWith(SETTINGS_WITHOUT_GZIP);
    clearCapturedLogs();
    countly.changeServerUrl("http://other.countly.notarealdomain");
    REQUIRE(waitFor([] { return capturedLogContains("_fetchConfigFromServerHTTP, SDK config"); }));
    CHECK(sendLargeRequest(countly).path == "/i");
  }

  SUBCASE("a new server with gzip gets compressed requests") {
    clearCapturedLogs();
    countly.changeServerUrl("http://other.countly.notarealdomain");
    REQUIRE(waitFor([] { return capturedLogContains("_fetchConfigFromServerHTTP, SDK config"); }));
    CHECK(sendLargeRequest(countly).path == COMPRESSED_PATH);
  }
}

TEST_CASE("Provided behavior settings cannot turn request compression on") {
  Countly &countly = prepareCompression(SETTINGS_WITH_GZIP);
  countly.enableRequestCompression();
  countly.setSDKBehaviorSettings("{\"v\":2,\"t\":1,\"c\":{},\"gzip\":true}");
  countly.disableSDKBehaviorSettingsUpdates();
  countly.start(COUNTLY_TEST_APP_KEY, COUNTLY_TEST_HOST, COUNTLY_TEST_PORT);
  std::this_thread::sleep_for(std::chrono::milliseconds(300));

  CHECK(server.fetchCount() == 0);
  CHECK(sendLargeRequest(countly).path == "/i");
}

TEST_CASE("enableRequestCompression after start has no effect") {
  Countly &countly = prepareCompression(SETTINGS_WITH_GZIP);
  startAndWaitForSettings(countly);

  countly.enableRequestCompression();
  CHECK(capturedLogContains("enableRequestCompression, This method can't be called after SDK initialization"));

  clearCapturedLogs();
  countly.setDeviceID("second-user", false);
  REQUIRE(waitFor([] { return capturedLogContains("_fetchConfigFromServerHTTP, SDK config"); }));
  countly.processRQDebug();
  CHECK(server.fetch(1).find("gzip=") == std::string::npos);
  CHECK(sendLargeRequest(countly).path == "/i");
}

TEST_CASE("The size limits of a compressed body") {
  ModuleFixture fixture;

  SUBCASE("1,023 bytes stay plain") {
    const SentRequest request = fixture.send(formBody(1023));
    CHECK(request.path == "/i");
    CHECK(request.body.size() == 1023);
  }

  SUBCASE("1,024 bytes go compressed") {
    const SentRequest request = fixture.send(formBody(1024));
    CHECK(request.path == COMPRESSED_PATH);
    CHECK(gunzip(request.body) == formBody(1024));
  }

  SUBCASE("1 MB goes compressed") {
    const SentRequest request = fixture.send(formBody(1048576));
    CHECK(request.path == COMPRESSED_PATH);
    CHECK(gunzip(request.body) == formBody(1048576));
  }

  SUBCASE("one byte over 1 MB stays plain") {
    const SentRequest request = fixture.send(formBody(1048577));
    CHECK(request.path == "/i");
    CHECK(request.body.size() == 1048577);
  }

  SUBCASE("the size counts with the checksum") {
    fixture.configuration->salt = "test-salt";
    const std::string body = formBody(1024 - 13 - 64);
    const SentRequest request = fixture.send(body);
    CHECK(request.path == COMPRESSED_PATH);
    const std::string plain = gunzip(request.body);
    CHECK(plain.size() == 1024);
    CHECK(plain.compare(0, body.size() + 13, body + "&checksum256=") == 0);
  }

  SUBCASE("a body that gzip does not make smaller stays plain") {
    std::mt19937 generator(7);
    std::string body = "events=";
    while (body.size() < 4096) {
      body += static_cast<char>(generator() & 0xff);
    }
    const SentRequest request = fixture.send(body);
    CHECK(request.path == "/i");
    CHECK(request.body == body);
  }

  SUBCASE("a path that has a query stays plain") {
    const SentRequest request = fixture.send(formBody(4096), "/i?preview=1");
    CHECK(request.path == "/i?preview=1");
    CHECK(request.body == formBody(4096));
  }
}

TEST_CASE("The answer of the server decides for one server only") {
  ModuleFixture fixture;
  const std::string first = fixture.requestModule->currentServer();
  REQUIRE(fixture.send(formBody(4096)).path == COMPRESSED_PATH);

  fixture.requestModule->setServerUrl("https://other.countly.notarealdomain", 0);
  CHECK(fixture.send(formBody(4096)).path == "/i");

  SUBCASE("the late answer of the server the SDK left changes nothing") {
    fixture.requestModule->setCompressedBodiesAccepted(true, first);
    CHECK(fixture.send(formBody(4096)).path == "/i");
  }

  SUBCASE("the answer of the new server turns compression on for it") {
    fixture.requestModule->setCompressedBodiesAccepted(true, fixture.requestModule->currentServer());
    CHECK(fixture.send(formBody(4096)).path == COMPRESSED_PATH);
  }

  SUBCASE("going back to the first server needs a new answer from it") {
    fixture.requestModule->setServerUrl(COUNTLY_TEST_HOST, 443);
    REQUIRE(fixture.requestModule->currentServer() == first);
    CHECK(fixture.send(formBody(4096)).path == "/i");
  }
}

TEST_CASE("An immediate compressed request that is not accepted stops compression") {
  ModuleFixture fixture;

  SUBCASE("an answer outside 2xx") { fixture.answer = HTTPResponse{false, json({{"result", "Invalid gzip body"}}), 400, "{\"result\":\"Invalid gzip body\"}"}; }
  SUBCASE("a 2xx answer that is not JSON") { fixture.answer = HTTPResponse{true, json(), 200, "<html></html>"}; }
  SUBCASE("a failure of an HTTP client that reports no status code") { fixture.answer = HTTPResponse{false, json(), 0, ""}; }

  REQUIRE(fixture.send(formBody(4096)).path == COMPRESSED_PATH);
  CHECK(fixture.send(formBody(4096)).path == "/i");

  fixture.requestModule->setCompressedBodiesAccepted(true, fixture.requestModule->currentServer());
  CHECK(fixture.send(formBody(4096)).path == COMPRESSED_PATH);
}

TEST_CASE("An accepted immediate compressed request keeps compression on") {
  ModuleFixture fixture;
  fixture.answer = HTTPResponse{true, json({{"color", "blue"}}), 200, "{\"color\":\"blue\"}"};

  REQUIRE(fixture.send(formBody(4096)).path == COMPRESSED_PATH);
  CHECK(fixture.send(formBody(4096)).path == COMPRESSED_PATH);
}

TEST_CASE("A request module without request compression turned on never compresses") {
  ModuleFixture fixture;
  fixture.configuration->requestCompressionEnabled = false;
  fixture.requestModule->setCompressedBodiesAccepted(true, fixture.requestModule->currentServer());

  CHECK(fixture.send(formBody(4096)).path == "/i");
}
#else
TEST_CASE("In a build without zlib, enableRequestCompression warns and requests stay plain") {
  Countly &countly = prepareCompression(SETTINGS_WITH_GZIP);
  countly.enableRequestCompression();
  CHECK(capturedLogContains("enableRequestCompression, This build of the SDK has no zlib"));
  startAndWaitForSettings(countly);

  CHECK(server.fetch(0).find("gzip=") == std::string::npos);
  const SentRequest request = sendLargeRequest(countly);
  CHECK(request.path == "/i");
  CHECK(!isGzip(request.body));
}
#endif
