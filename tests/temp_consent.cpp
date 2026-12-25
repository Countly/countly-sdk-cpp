// The temporary consent mode: until the user gives or removes the consent for all features, what is recorded waits in
// memory. The tests look at what leaves the SDK and at everything the database holds. They describe each request in a few
// words, in the order of its arrival: "begin", "events[+Shop start, opened_shop]" with "+" for the start of a view, " start"
// for the first view of a session and "-" for the end of a view, "consent given" and so on. The device ID stands in front
// when it is not "user-1".
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <functional>
#include <future>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <ostream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#else
#include <sys/stat.h>
#endif

#include "countly.hpp"
#include "doctest.h"
#include "native_crash.hpp"
#include "nlohmann/json.hpp"
#include "test_utils.hpp"

#ifdef COUNTLY_USE_SQLITE
#include "sqlite3.h"
#endif

using namespace cly;
using namespace test_utils;
using json = nlohmann::json;

namespace {
const std::vector<std::string> ALL_FEATURES = {"sessions", "events", "views", "location", "crashes", "users", "remote-config", "metrics", "feedback", "star-rating"};

/**
 * A list of short descriptions. A failed check prints it.
 */
struct Words {
  std::vector<std::string> list;

  Words() = default;
  Words(std::initializer_list<std::string> words) : list(words) {}

  bool operator==(const Words &other) const { return list == other.list; }
};

Words operator+(Words first, const Words &second) {
  first.list.insert(first.list.end(), second.list.begin(), second.list.end());
  return first;
}

std::ostream &operator<<(std::ostream &out, const Words &words) {
  if (words.list.empty()) {
    return out << "nothing";
  }
  for (size_t index = 0; index < words.list.size(); index++) {
    out << (index == 0 ? "" : " | ") << words.list[index];
  }
  return out;
}

/**
 * The words with the device ID in front, as requests of another device ID than "user-1" are described.
 */
Words ofUser(const std::string &deviceId, Words words) {
  for (std::string &word : words.list) {
    word = deviceId + ": " + word;
  }
  return words;
}

Words sorted(Words words) {
  std::sort(words.list.begin(), words.list.end());
  return words;
}

const Words NOTHING{};
const Words REFUSAL{"consent refused", "location erased"};

/**
 * A request that left the SDK, its parameters decoded.
 */
struct Request {
  std::string path;
  std::map<std::string, std::string> parameters;

  Request(const std::string &requestPath, const std::string &body) : path(requestPath) {
    std::string::size_type start = 0;
    while (start < body.size()) {
      const std::string::size_type end = std::min(body.find('&', start), body.size());
      const std::string pair = body.substr(start, end - start);
      const std::string::size_type equals = pair.find('=');
      std::string value = equals == std::string::npos ? std::string() : pair.substr(equals + 1);
      decodeURL(value);
      parameters[pair.substr(0, equals)] = value;
      start = end + 1;
    }
  }

  bool has(const std::string &name) const { return parameters.count(name) != 0; }
  std::string value(const std::string &name) const { return has(name) ? parameters.at(name) : std::string(); }
  json object(const std::string &name) const { return json::parse(value(name), nullptr, false); }
};

std::string describeEvent(const json &event) {
  const std::string key = event.value("key", "");
  if (key != "[CLY]_view") {
    return key;
  }
  const json segmentation = event.value("segmentation", json::object());
  const std::string name = segmentation.value("name", "");
  if (!segmentation.contains("visit")) {
    return "-" + name;
  }
  return "+" + name + (segmentation.contains("start") ? " start" : "");
}

std::string describeEvents(const json &events) {
  std::string words;
  for (const json &event : events) {
    words += (words.empty() ? "" : ", ") + describeEvent(event);
  }
  return "events[" + words + "]";
}

std::string describeCrash(const json &crash) {
  std::string words = crash.value("_nonfatal", true) ? "" : "fatal ";
  words += crash.contains("_native_cpp") ? "native crash" : "crash " + crash.value("_name", "");
  std::string breadcrumbs = crash.value("_logs", "");
  if (!breadcrumbs.empty()) {
    breadcrumbs.pop_back();
    std::replace(breadcrumbs.begin(), breadcrumbs.end(), '\n', ',');
    words += " after " + breadcrumbs;
  }
  return words;
}

std::string describeConsent(const json &state) {
  std::string given;
  size_t count = 0;
  for (const std::string &feature : ALL_FEATURES) {
    if (state.value(feature, false)) {
      given += " " + feature;
      count++;
    }
  }
  if (state.size() != ALL_FEATURES.size()) {
    return "consent " + state.dump();
  }
  if (count == 0) {
    return "consent refused";
  }
  return count == ALL_FEATURES.size() ? "consent given" : "consent for" + given;
}

/**
 * The country and the city of a request, or the given words for the empty location, which erases it on the server.
 */
std::string describeLocation(const Request &request, const std::string &empty) {
  if (request.has("country_code") || request.has("city")) {
    return " " + request.value("country_code") + "/" + request.value("city");
  }
  return request.has("location") && request.value("location").empty() ? empty : std::string();
}

/**
 * Whether the SDK sends the request right away, past the request queue.
 */
bool isDirect(const Request &request) { return request.path != "/i" || request.has("hc"); }

/**
 * What a request is for, whoever it belongs to.
 */
std::string describeContent(const Request &request) {
  if (request.path != "/i") {
    return request.value("method") == "sc" ? "settings fetch" : "remote config";
  }
  if (request.has("hc")) {
    return "health check";
  }
  if (request.has("begin_session")) {
    return "begin" + describeLocation(request, " without location") + (request.has("user_details") ? " user " + request.value("user_details") : "");
  }
  if (request.has("end_session")) {
    return "end";
  }
  if (request.has("session_duration")) {
    return "update";
  }
  if (request.has("events")) {
    return describeEvents(request.object("events"));
  }
  if (request.has("user_details")) {
    return "user " + request.value("user_details");
  }
  if (request.has("crash")) {
    return describeCrash(request.object("crash"));
  }
  if (request.has("consent")) {
    return describeConsent(request.object("consent"));
  }
  if (request.has("old_device_id")) {
    return "merge of " + request.value("old_device_id");
  }
  return "location" + describeLocation(request, " erased");
}

std::string describe(const Request &request) {
  const std::string deviceId = request.value("device_id");
  return deviceId == "user-1" ? describeContent(request) : deviceId + ": " + describeContent(request);
}

Words words(const std::vector<Request> &requests) {
  Words described;
  for (const Request &request : requests) {
    described.list.push_back(describe(request));
  }
  return described;
}

/**
 * The values that the requests have for a parameter, in order.
 */
Words valuesOf(const std::vector<Request> &requests, const std::string &parameter) {
  Words values;
  for (const Request &request : requests) {
    values.list.push_back(request.value(parameter));
  }
  return values;
}

/**
 * The first event with the key among the requests, null when there is none.
 */
json eventIn(const std::vector<Request> &requests, const std::string &key) {
  for (const Request &request : requests) {
    for (const json &event : request.has("events") ? request.object("events") : json::array()) {
      if (event.value("key", "") == key) {
        return event;
      }
    }
  }
  return json();
}

/**
 * The counters of the health check among the requests, empty when there is none.
 */
json healthCheckIn(const std::vector<Request> &requests) {
  for (const Request &request : requests) {
    if (request.has("hc")) {
      return request.object("hc");
    }
  }
  return json::object();
}

template <typename Condition> bool waitUntil(Condition condition) {
  const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!condition()) {
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

const char *const DUMP_DIRECTORY = "temp-consent-dumps";

/**
 * Deletes what the SDK has left on the device: the database and the native crash dumps.
 */
void clearDevice() {
  clearSDK();
#ifdef _WIN32
  _mkdir(DUMP_DIRECTORY);
#else
  mkdir(DUMP_DIRECTORY, S_IRWXU);
#endif
  for (const std::string &dump : native_crash::listDumpFiles(DUMP_DIRECTORY)) {
    native_crash::removeFile(dump);
  }
}

/**
 * Stands in for a Countly server behind the SDK's HTTP client, the one door through which requests leave. It keeps every
 * request in the order of arrival and answers as a server does. Each test starts with a cleared device, and at its end no
 * request may be left that the test has not looked at.
 */
class Server {
public:
  Server() : state(std::make_shared<State>()) { clearDevice(); }

  ~Server() {
    INFO("requests that the test does not expect");
    CHECK(left() == NOTHING);
  }

  Server(const Server &) = delete;
  Server &operator=(const Server &) = delete;

  HTTPClientFunction client() const {
    // the state outlives the server, because the SDK does not wait for a remote config download
    const std::shared_ptr<State> shared = state;
    return [shared](bool, const std::string &path, const std::string &body) { return shared->receive(Request(path, body)); };
  }

  /**
   * Sets the settings that every settings fetch gets from now on.
   */
  void answerSettings(const json &settings) const {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->settings = settings;
  }

  /**
   * Refuses the requests with this description from now on.
   */
  void refuse(const std::string &content) const {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->refused = content;
  }

  /**
   * Keeps a request with this description on its way: it arrives, but the SDK gets no answer until release().
   */
  void hold(const std::string &content) const {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->held = content;
    state->onItsWay = false;
  }

  void waitUntilHeld() const {
    std::unique_lock<std::mutex> lock(state->mutex);
    REQUIRE(state->changed.wait_for(lock, std::chrono::seconds(5), [this] { return state->onItsWay; }));
  }

  void release() const {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->held.clear();
    state->changed.notify_all();
  }

  /**
   * The requests of the request queue that arrived since the last look.
   */
  std::vector<Request> takeQueued() const {
    std::lock_guard<std::mutex> lock(state->mutex);
    std::vector<Request> taken;
    taken.swap(state->queued);
    return taken;
  }

  /**
   * The requests that arrived past the request queue since the last look, sorted, because they come from several threads.
   * Waits until there are 'count' of them.
   */
  std::vector<Request> takeDirect(size_t count) const {
    std::unique_lock<std::mutex> lock(state->mutex);
    state->changed.wait_for(lock, std::chrono::seconds(5), [this, count] { return state->direct.size() >= count; });
    std::vector<Request> taken;
    taken.swap(state->direct);
    std::sort(taken.begin(), taken.end(), [](const Request &first, const Request &second) { return describe(first) < describe(second); });
    return taken;
  }

  /**
   * Describes every request that left the SDK since the last look.
   */
  Words left() const { return words(takeQueued()) + words(takeDirect(0)); }

  /**
   * Describes the first request that arrived with the device ID, whichever way it came.
   */
  std::string firstOf(const std::string &deviceId) const {
    std::lock_guard<std::mutex> lock(state->mutex);
    for (const Request &request : state->all) {
      if (request.value("device_id") == deviceId) {
        return describeContent(request);
      }
    }
    return "no request";
  }

private:
  struct State {
    std::mutex mutex;
    std::condition_variable changed;
    json settings = json::object();
    std::string refused;
    std::string held;
    bool onItsWay = false;
    std::vector<Request> all;
    std::vector<Request> queued;
    std::vector<Request> direct;

    HTTPResponse receive(const Request &request) {
      const std::string content = describeContent(request);
      std::unique_lock<std::mutex> lock(mutex);
      all.push_back(request);
      (isDirect(request) ? direct : queued).push_back(request);
      changed.notify_all();
      if (content == held) {
        onItsWay = true;
        changed.notify_all();
        changed.wait_for(lock, std::chrono::seconds(20), [this, &content] { return held != content; });
      }
      if (content == refused) {
        return HTTPResponse{false, json({{"result", "Missing parameter"}}), 400, "{\"result\":\"Missing parameter\"}"};
      }
      if (content == "settings fetch") {
        const std::string answer = json({{"v", 2}, {"t", 1}, {"c", settings}}).dump();
        return HTTPResponse{true, json::parse(answer), 200, answer};
      }
      if (content == "remote config") {
        return HTTPResponse{true, json({{"color", "#FF9900"}}), 200, "{\"color\":\"#FF9900\"}"};
      }
      return HTTPResponse{true, json({{"result", "Success"}}), 200, "{\"result\":\"Success\"}"};
    }
  };

  std::shared_ptr<State> state;
};

/**
 * Listens to the log of the SDK. It keeps the lines, lets another thread act in the middle of a call, and makes the SDK's
 * update loop wait at the start of each pass until the test lets it go on. So a test decides without a sleep what is packed
 * and sent when, on the thread that does it in an app.
 */
class LogListener {
public:
  /**
   * Forgets the run before, and makes the loop of the next one wait at the start of its passes.
   */
  void reset() {
    std::lock_guard<std::mutex> lock(mutex);
    lines.clear();
    loopThread = std::thread::id();
    loopWaits = false;
    loopIsFree = false;
    passAllowed = false;
    checkAtEveryLine = nullptr;
  }

  void hear(const std::string &line) {
    std::function<void()> action;
    std::function<void()> check;
    {
      std::unique_lock<std::mutex> lock(mutex);
      lines.push_back(line);
      changed.notify_all();
      const std::thread::id thread = std::this_thread::get_id();
      if (line == "[Countly][updateLoop]") {
        loopThread = thread;
      } else if (thread == loopThread && line == "[Countly] checkEQSize, Start") {
        // the first line of each pass, written while the loop holds no lock
        loopWaits = true;
        changed.notify_all();
        changed.wait_for(lock, std::chrono::seconds(60), [this] { return loopIsFree || passAllowed; });
        loopWaits = false;
        passAllowed = false;
      } else if (thread == interruptedThread && line.find(interruptedLine) != std::string::npos) {
        interruptedThread = std::thread::id();
        action = interruption;
      }
      check = checkAtEveryLine;
    }
    if (check) {
      check();
    }
    if (action) {
      interruptionEnd = std::async(std::launch::async, action);
      // an SDK that lets the call end first keeps the other thread waiting, so this waits only for some time
      interruptionEnd.wait_for(interruptionLimit);
    }
  }

  /**
   * Waits until the loop is at the start of a pass, which is after everything it does at the start of the SDK.
   */
  bool waitForPassStart() {
    std::unique_lock<std::mutex> lock(mutex);
    return changed.wait_for(lock, std::chrono::seconds(20), [this] { return loopWaits; });
  }

  /**
   * Lets the loop make a pass without waiting for its end, for a pass during which a request stays on its way.
   */
  bool beginPass() {
    if (!waitForPassStart()) {
      return false;
    }
    std::lock_guard<std::mutex> lock(mutex);
    loopWaits = false;
    passAllowed = true;
    changed.notify_all();
    return true;
  }

  /**
   * Lets the loop make one pass and waits until it is at the start of the next one.
   */
  bool pass() { return beginPass() && waitForPassStart(); }

  /**
   * Lets the loop make its passes on its own from now on.
   */
  void freeLoop() {
    std::lock_guard<std::mutex> lock(mutex);
    loopIsFree = true;
    changed.notify_all();
  }

  /**
   * Makes the call, and when it writes a line with the text to the log, has another thread run the action in the middle of
   * the call. The call goes on when the action has ended, or after the limit. Returns whether that happened.
   */
  bool interrupt(const std::function<void()> &call, const std::string &line, const std::function<void()> &action, std::chrono::milliseconds limit = std::chrono::seconds(1)) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      interruptedThread = std::this_thread::get_id();
      interruptedLine = line;
      interruption = action;
      interruptionLimit = limit;
    }
    call();
    bool happened;
    {
      std::lock_guard<std::mutex> lock(mutex);
      happened = interruptedThread == std::thread::id();
      interruptedThread = std::thread::id();
    }
    if (happened) {
      interruptionEnd.get();
    }
    return happened;
  }

  /**
   * Makes the check for every line from now on, on the thread that writes the line. An empty check ends that.
   */
  void atEveryLine(const std::function<void()> &check) {
    std::lock_guard<std::mutex> lock(mutex);
    checkAtEveryLine = check;
  }

  /**
   * Waits until 'count' lines with the text were written since the start of the run.
   */
  bool waitFor(const std::string &text, size_t count = 1) {
    std::unique_lock<std::mutex> lock(mutex);
    return changed.wait_for(lock, std::chrono::seconds(5), [this, &text, count] { return static_cast<size_t>(std::count_if(lines.begin(), lines.end(), [&text](const std::string &line) { return line.find(text) != std::string::npos; })) >= count; });
  }

private:
  std::mutex mutex;
  std::condition_variable changed;
  std::vector<std::string> lines;
  std::thread::id loopThread;
  bool loopWaits = false;
  bool loopIsFree = false;
  bool passAllowed = false;
  std::function<void()> checkAtEveryLine;
  std::thread::id interruptedThread;
  std::string interruptedLine;
  std::function<void()> interruption;
  std::chrono::milliseconds interruptionLimit{0};
  std::future<void> interruptionEnd;
};

LogListener listener;

void listen(LogLevel, const std::string &line) { listener.hear(line); }

/**
 * The options an app gives before start(). By default consent is required, the temporary consent mode is on, and the app
 * gives the device ID "user-1".
 */
class App {
public:
  App withoutOption() const {
    App app = *this;
    app.tempConsentMode = false;
    return app;
  }

  App withoutRequirement() const {
    App app = *this;
    app.consentRequired = false;
    return app;
  }

  App withConsentForAll() const {
    return with([](Countly &sdk) { sdk.setConsentEnabled(cly::consent::allFeatures()); });
  }

  App as(const std::string &id) const {
    App app = *this;
    app.deviceId = id;
    return app;
  }

  App with(const std::function<void(Countly &)> &option) const {
    App app = *this;
    app.options.push_back(option);
    return app;
  }

  /**
   * An app whose update loop sleeps through the run, so that nothing is packed or sent when the run ends.
   */
  App withSleepingLoop() const {
    App app = *this;
    app.loopSleeps = true;
    return app;
  }

  bool hasSleepingLoop() const { return loopSleeps; }

  App withoutHealthCheck() const {
    return with([](Countly &sdk) { sdk.disableHealthCheck(); });
  }

  App withRemoteConfig() const {
    return with([](Countly &sdk) { sdk.enableRemoteConfig(); });
  }

  App withManualSessions() const {
    return with([](Countly &sdk) { sdk.enableManualSessionControl(); });
  }

  App withoutDirectRequests() const {
    return with([](Countly &sdk) {
      sdk.disableHealthCheck();
      sdk.disableSDKBehaviorSettingsUpdates();
    });
  }

  /**
   * An app whose stop() sends what is queued before it returns.
   */
  App thatClosesBySending() const {
    App app = *this;
    app.closesAtOnce = false;
    return app;
  }

  /**
   * Makes the calls before start().
   */
  void prepare(Countly &sdk, const Server &server, const std::string &databasePath = TEST_DATABASE_NAME) const {
    sdk.setHTTPClient(server.client());
    sdk.setMetrics("Windows", "10", "PC", "1920x1080", "", "2.4.1");
    if (!deviceId.empty()) {
      sdk.setDeviceID(deviceId);
    }
#ifdef COUNTLY_USE_SQLITE
    sdk.setDatabasePath(databasePath);
#else
    (void)databasePath;
#endif
    if (closesAtOnce) {
      sdk.enableImmediateRequestOnStop();
    }
    sdk.setUpdateInterval(loopSleeps ? 600000 : 1);
    sdk.setRequiresConsent(consentRequired);
    if (tempConsentMode) {
      sdk.enableTempConsentMode();
    }
    for (const std::function<void(Countly &)> &option : options) {
      option(sdk);
    }
  }

private:
  bool consentRequired = true;
  bool tempConsentMode = true;
  bool loopSleeps = false;
  bool closesAtOnce = true;
  std::string deviceId = "user-1";
  std::vector<std::function<void(Countly &)>> options;
};

void start(Countly &sdk) { sdk.start(COUNTLY_TEST_APP_KEY, COUNTLY_TEST_HOST, COUNTLY_TEST_PORT); }

Countly &newDefaultInstance() {
  Countly::halt();
  return Countly::getInstance();
}

/**
 * One run of an app, from the start of the SDK to the end of the process.
 */
class Run {
public:
  Countly &sdk;

  explicit Run(const Server &countlyServer, const App &app = App(), const std::function<void(Countly &)> &startSdk = start) : sdk(newDefaultInstance()), server(countlyServer), stepped(!app.hasSleepingLoop()) {
    listener.reset();
    sdk.setLogger(listen);
    app.prepare(sdk, server);
    startSdk(sdk);
    if (stepped && !listener.waitForPassStart()) {
      listener.freeLoop();
      FAIL("the update loop did not begin a pass");
    }
  }

  ~Run() { end(); }

  Run(const Run &) = delete;
  Run &operator=(const Run &) = delete;

  /**
   * Lets the update loop make a pass: it packs the events and sends the request queue.
   */
  void pass() const { REQUIRE(listener.pass()); }

  /**
   * Has the SDK pack and send what it can, and returns the requests of the request queue that arrived since the last look.
   */
  std::vector<Request> sent() const {
    send();
    return server.takeQueued();
  }

  /**
   * The requests that arrived past the request queue since the last look, sorted. Waits until there are 'count' of them.
   */
  std::vector<Request> direct(size_t count) const { return server.takeDirect(count); }

  /**
   * Has the SDK pack and send what it can, also with the call of an app, and describes everything that left it since the
   * last look.
   */
  Words left() const {
    sdk.attemptToSendStoredRequests();
    send();
    return server.left();
  }

  /**
   * Waits until 'count' settings answers have arrived in this run and are stored. They apply right after that.
   */
  void waitForSettings(size_t count = 1) const { REQUIRE(listener.waitFor("_fetchConfigFromServerHTTP, SDK config", count)); }

  /**
   * Stops the SDK. What it queues then is sent with the next look.
   */
  void stop() {
    // packed here already, so that the last pass of the loop and stop() don't pack the same events at the same time
    sdk.flushEvents();
    listener.freeLoop();
    sdk.stop();
    stepped = false;
  }

  /**
   * Ends the process: the memory of the SDK is gone, and the next run finds what the device has stored.
   */
  void end() {
    if (!ended) {
      ended = true;
      server.release();
      listener.freeLoop();
      Countly::halt();
    }
  }

private:
  const Server &server;
  bool stepped;
  bool ended = false;

  void send() const {
    if (stepped) {
      pass();
      pass();
    } else {
      sdk.attemptToSendStoredRequests();
    }
  }
};

#ifdef COUNTLY_USE_SQLITE
std::string describeRow(const std::string &table, const std::string &content) {
  if (table == "Requests") {
    return describe(Request("/i", content));
  }
  return table == "events" ? describeEvent(json::parse(content, nullptr, false)) : content;
}

/**
 * Runs the statement on the database and returns the text of each row, without its first column, the key, when there are more.
 */
std::vector<std::string> query(const std::string &sql) {
  sqlite3 *database = nullptr;
  REQUIRE(sqlite3_open(TEST_DATABASE_NAME, &database) == SQLITE_OK);
  sqlite3_busy_timeout(database, 5000);
  sqlite3_stmt *statement = nullptr;
  REQUIRE(sqlite3_prepare_v2(database, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK);
  std::vector<std::string> values;
  while (sqlite3_step(statement) == SQLITE_ROW) {
    std::string value;
    for (int column = sqlite3_column_count(statement) > 1 ? 1 : 0; column < sqlite3_column_count(statement); column++) {
      const unsigned char *text = sqlite3_column_text(statement, column);
      value += text == nullptr ? "" : reinterpret_cast<const char *>(text);
    }
    values.push_back(value);
  }
  sqlite3_finalize(statement);
  sqlite3_close(database);
  return values;
}

/**
 * The rows of a table in the order of their keys, requests and events in words.
 */
Words rows(const std::string &table) {
  Words described;
  for (const std::string &content : query("SELECT * FROM \"" + table + "\" ORDER BY 1;")) {
    described.list.push_back(describeRow(table, content));
  }
  return described;
}
#endif

/**
 * Every row of every table of the database, each behind the name of its table. Nothing in builds without SQLite.
 */
Words database() {
  Words described;
#ifdef COUNTLY_USE_SQLITE
  for (const std::string &table : query("SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name;")) {
    for (const std::string &row : rows(table).list) {
      described.list.push_back(table + " " + row);
    }
  }
#endif
  return described;
}

/**
 * The rows that database() must return: the given ones, and nothing in builds without SQLite.
 */
Words inDatabase(const Words &expected) {
#ifdef COUNTLY_USE_SQLITE
  return expected;
#else
  (void)expected;
  return NOTHING;
#endif
}

/**
 * The texts that the files of the database contain, also in the parts that a deleted row leaves behind.
 */
Words foundInFiles(const Words &texts) {
  std::string content;
  for (const char *ending : {"", "-journal", "-wal"}) {
    std::ifstream file(std::string(TEST_DATABASE_NAME) + ending, std::ios::binary);
    content.append(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
  }
  Words found;
  for (const std::string &text : texts.list) {
    if (content.find(text) != std::string::npos) {
      found.list.push_back(text);
    }
  }
  return found;
}

std::string deviceRow(const std::string &id, DeviceIdType type = DeviceIdType::DEVELOPER_SUPPLIED) { return "DeviceID {\"id\":\"" + id + "\",\"type\":" + std::to_string(static_cast<int>(type)) + "}"; }

/**
 * The row of the health check counters, all zero but the given method usage.
 */
std::string countersRow(const std::string &usage = "{}") { return "HealthCheck {\"BReq\":0,\"CBReq\":0,\"LC\":{},\"LErr\":0,\"LWar\":0,\"MU\":" + usage + ",\"REMsg\":\"\",\"RStatC\":-1}"; }

/**
 * The log codes that the instance has counted and not reported yet.
 */
json logCodes(Countly &sdk) { return sdk.debugHealthCheck()->snapshot()["lc"]; }

/**
 * Records a visit: a view, an event, a profile change, a handled error and a location.
 */
void recordVisit(Countly &sdk) {
  sdk.views().openView("Shop", {{"rail", "top"}});
  sdk.RecordEvent("opened_shop", {{"plan", "gold"}}, 2, 9.5, 3);
  sdk.setUserDetails({{"name", "Ada"}});
  sdk.crash().recordException("broken_shop", "at shop.cpp:12", false, {});
  sdk.setLocation("TR", "Izmir", "", "");
}

/**
 * The requests of recordVisit(), and the texts by which they can be found.
 */
const Words VISIT{"events[+Shop start, opened_shop]", "user {\"name\":\"Ada\"}", "crash broken_shop", "location TR/Izmir"};
const Words VISIT_TEXTS{"Shop", "opened_shop", "Ada", "broken_shop", "Izmir"};

/**
 * Notes when each step of a test begins, to tell in which step a request or an event got its time.
 */
class Steps {
public:
  /**
   * Begins a step with a new millisecond, so that its times are later than all of the step before.
   */
  void begin(const std::string &name) {
    const long long before = getUnixTimestamp();
    while (getUnixTimestamp() == before) {
    }
    starts.push_back({getUnixTimestamp(), name});
  }

  std::string at(long long time) const {
    std::string step = "before the test";
    for (const std::pair<long long, std::string> &start : starts) {
      if (start.first <= time) {
        step = start.second;
      }
    }
    return step;
  }

  Words of(const std::vector<Request> &requests) const {
    Words steps;
    for (const Request &request : requests) {
      steps.list.push_back(at(std::stoll(request.value("timestamp"))));
    }
    return steps;
  }

private:
  std::vector<std::pair<long long, std::string>> starts;
};

/**
 * A request in full, without what differs from run to run: its time, the durations that the SDK measures, the IDs that it
 * generates, and the number of queued requests at the moment when another thread makes a request past the queue.
 */
std::string detailsOf(const Request &request) {
  json details = {{"path", request.path}};
  for (const std::pair<const std::string, std::string> &parameter : request.parameters) {
    const json value = json::parse(parameter.second, nullptr, false);
    details[parameter.first] = value.is_structured() ? value : json(parameter.second);
  }
  for (const char *name : {"timestamp", "hour", "dow", "session_duration"}) {
    details.erase(name);
  }
  if (isDirect(request)) {
    details.erase("rr");
  }
  if (details.contains("crash")) {
    details["crash"].erase("_cvid");
  }
  if (details.contains("events")) {
    for (json &event : details["events"]) {
      for (const char *name : {"timestamp", "hour", "dow", "id", "cvid", "pvid", "peid"}) {
        event.erase(name);
      }
      if (event["key"] == "[CLY]_view") {
        event.erase("dur");
        event["segmentation"].erase("_idv");
      }
    }
  }
  return details.dump();
}

/**
 * A run from start() to stop(): its requests in words, and in detail everything that it sent and stored.
 */
struct WholeRun {
  Words requests;
  Words details;
};

/**
 * Makes a run with a visit, a device ID change with merge and, for a next user, one without merge. The server's settings
 * arrive once the SDK has started, and the visit begins when as many requests are queued as given.
 */
WholeRun wholeRun(const App &app, const json &settings, int queuedAtStart, const std::string &nextUser = "") {
  Server server;
  server.answerSettings(settings);
  server.hold("settings fetch");
  WholeRun result;
  Run run(server, app);
  const auto look = [&run, &result](size_t directRequests) {
    std::vector<Request> arrived = run.sent();
    const std::vector<Request> direct = run.direct(directRequests);
    arrived.insert(arrived.end(), direct.begin(), direct.end());
    result.requests = result.requests + words(arrived);
    for (const Request &request : arrived) {
      result.details.list.push_back(detailsOf(request));
    }
  };

  server.release();
  run.waitForSettings();
  REQUIRE(waitUntil([&run, queuedAtStart] { return run.sdk.checkRQSize() == queuedAtStart; }));
  recordVisit(run.sdk);
  run.sdk.RecordEvent("not_packed", 1);
  look(2);
  run.sdk.setDeviceID("ada", true);
  run.sdk.RecordEvent("after_the_merge", 1);
  look(1);
  run.waitForSettings(2);
  if (!nextUser.empty()) {
    run.sdk.setDeviceID(nextUser, false);
    run.sdk.RecordEvent("of_the_next_user", 1);
    look(1);
    run.waitForSettings(3);
  }
  run.stop();
  look(0);
  result.details = result.details + database();
  return result;
}

/**
 * Lets the settings answer arrive that makes the server require consent, and waits until it applies.
 */
void letServerRequireConsent(const Run &run, const Server &server) {
  server.release();
  REQUIRE(waitUntil([&run] { return !run.sdk.getConsent("events"); }));
}

/**
 * Has the user say yes, and "bob" follow without a merge while the answer to the settings fetch of the yes is on its way.
 */
void changeUserDuringSettingsFetch(const Run &run, const Server &server) {
  server.hold("settings fetch");
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "consent given"});
  server.waitUntilHeld();
  run.sdk.setDeviceID("bob", false);
  CHECK(words(run.sent()) == Words{"end"});
}
} // namespace

// ---------------------------------------------------------------------------
// Nothing changes without the option, or when nothing is left to decide
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: without the option, calls before the consent are ignored and a run is as before") {
  Server server;
  Run run(server, App().withoutOption());
  recordVisit(run.sdk);
  CHECK(words(run.sent()) == REFUSAL);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  run.waitForSettings();
  CHECK(database() == inDatabase({deviceRow("user-1"), countersRow(), "SDKBehaviorSettings {}"}));

  run.sdk.giveConsent({"events"});
  run.sdk.RecordEvent("with_one_consent", 1);
  CHECK(words(run.sent()) == Words{"consent for events", "events[with_one_consent]"});
  run.sdk.giveConsentAll();
  run.sdk.RecordEvent("with_all_consents", 1);
  CHECK(words(run.sent()) == Words{"consent given", "begin", "events[with_all_consents]"});
  CHECK(logCodes(run.sdk) == json::object());
}

TEST_CASE("temp consent: while consent is not required, the option changes nothing") {
  SUBCASE("in a run with two device ID changes") {
    const App app = App().withoutRequirement();
    const WholeRun run = wholeRun(app, json::object(), 1, "bob");
    CHECK(run.requests == Words{"begin"} + VISIT + Words{"events[not_packed]", "health check", "settings fetch"} + ofUser("ada", {"merge of user-1", "events[after_the_merge]", "settings fetch"}) + ofUser("ada", {"events[-Shop]", "end"}) +
                              ofUser("bob", {"begin TR/Izmir", "events[of_the_next_user]", "settings fetch"}) + ofUser("bob", {"end"}));
    CHECK(run.details == wholeRun(app.withoutOption(), json::object(), 1, "bob").details);
  }

  SUBCASE("for a call that names one feature") {
    Server server;
    Run run(server, App().withoutRequirement());
    run.sdk.removeConsent({"events"});
    run.sdk.RecordEvent("still_recorded", 1);
    CHECK(words(run.sent()) == Words{"begin", "events[still_recorded]"});
    CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
    CHECK(logCodes(run.sdk) == json::object());
  }
}

TEST_CASE("temp consent: with the consent for all features in the config, the option changes nothing") {
  const Words expected = Words{"consent given", "begin"} + VISIT + Words{"events[not_packed]", "health check", "settings fetch"} + ofUser("ada", {"merge of user-1", "events[after_the_merge]", "settings fetch"}) + ofUser("ada", {"end"});

  SUBCASE("in a run") {
    const App app = App().withConsentForAll();
    const WholeRun run = wholeRun(app, json::object(), 2);
    CHECK(run.requests == expected);
    CHECK(run.details == wholeRun(app.withoutOption(), json::object(), 2).details);
  }

  SUBCASE("in a run whose config lists every feature in another order") {
    const App app = App().with([](Countly &sdk) { sdk.setConsentEnabled(std::vector<std::string>(ALL_FEATURES.rbegin(), ALL_FEATURES.rend())); });
    CHECK(wholeRun(app, json::object(), 2).requests == expected);
  }

  SUBCASE("and no one who asks is told at any moment that a consent is missing") {
    Server server;
    std::atomic<int> given{0};
    std::atomic<int> missing{0};
    Run run(server, App().withConsentForAll().with([&given, &missing](Countly &sdk) {
      listener.atEveryLine([&given, &missing, &sdk] {
        // below 0, the SDK is not started yet
        if (sdk.checkRQSize() >= 0) {
          (sdk.getConsent("events") ? given : missing)++;
        }
      });
    }));
    CHECK(words(run.sent()) == Words{"consent given", "begin"});
    CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
    run.waitForSettings();
    listener.atEveryLine(nullptr);
    CHECK(given > 0);
    CHECK(missing == 0);
  }
}

TEST_CASE("temp consent: when the config gives all consents and the server requires consent later, the option changes nothing") {
  const App app = App().withoutRequirement().withConsentForAll();
  const json settings = {{"cr", true}};
  const WholeRun run = wholeRun(app, settings, 2);
  CHECK(run.requests == Words{"begin", "consent given"} + VISIT + Words{"events[not_packed]", "health check", "settings fetch"} + ofUser("ada", {"merge of user-1", "events[after_the_merge]", "settings fetch"}) + ofUser("ada", {"end"}));
  CHECK(run.details == wholeRun(app.withoutOption(), settings, 2).details);
}

TEST_CASE("temp consent: after start() the option is ignored with a warning") {
  Server server;
  Run run(server, App().withoutOption());
  run.sdk.enableTempConsentMode();
  run.sdk.RecordEvent("ignored", 1);
  CHECK(listener.waitFor("enableTempConsentMode, This method can't be called after SDK initialization"));
  CHECK(words(run.sent()) == REFUSAL);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

// ---------------------------------------------------------------------------
// Before the decision
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: before the decision no request leaves") {
  Server server;
  Run run(server);
  CHECK(run.left() == NOTHING);

  recordVisit(run.sdk);
  run.sdk.RecordEvent("not_packed", 1);
  CHECK(run.sdk.checkRQSize() == 5);
  CHECK(run.sdk.checkEQSize() == 1);
  CHECK(run.left() == NOTHING);
  run.end();
  CHECK(server.left() == NOTHING);
}

TEST_CASE("temp consent: before the decision only the device ID is stored") {
  Server server;
  Run run(server);
  CHECK(database() == inDatabase({deviceRow("user-1")}));

  recordVisit(run.sdk);
  run.sdk.RecordEvent("not_packed", 1);
  CHECK(database() == inDatabase({deviceRow("user-1")}));
  run.pass();
  CHECK(run.sdk.checkRQSize() == 6);
  CHECK(database() == inDatabase({deviceRow("user-1")}));
  run.end();
  CHECK(database() == inDatabase({deviceRow("user-1")}));
  CHECK(foundInFiles(VISIT_TEXTS + Words{"not_packed"}) == NOTHING);
}

TEST_CASE("temp consent: a device ID that the SDK generates is stored as usual before the decision") {
  Server server;
  Run run(server, App().as(""));
  const std::string id = run.sdk.getDeviceID();
  CHECK(database() == inDatabase({deviceRow(id, DeviceIdType::SDK_GENERATED)}));
  CHECK(run.left() == NOTHING);

  run.sdk.giveConsentAll();
  const std::vector<Request> sent = run.sent();
  CHECK(words(sent) == ofUser(id, {"begin", "consent given"}));
  CHECK(valuesOf(sent, "t") == Words{"1", "1"});
  CHECK(words(run.direct(2)) == ofUser(id, {"health check", "settings fetch"}));
}

TEST_CASE("temp consent: before the decision neither the app nor the log is told that a feature has consent") {
  Server server;
  Run run(server);
  run.sdk.createFeatureGroup("activity", {"sessions", "events"});
  run.sdk.RecordEvent("opened_shop", 1);
  CHECK(run.sdk.checkEQSize() == 1);
  for (const std::string &feature : ALL_FEATURES) {
    CAPTURE(feature);
    CHECK_FALSE(run.sdk.getConsent(feature));
  }
  CHECK_FALSE(run.sdk.getConsent("activity"));
  run.sdk.checkAllConsent();
  CHECK(listener.waitFor("consent is required, sessions: not given, events: not given, views: not given, location: not given, crashes: not given, users: not given, remote-config: not given, metrics: not given, feedback: not given, star-rating: not given"));

  run.sdk.giveConsentAll();
  for (const std::string &feature : ALL_FEATURES) {
    CAPTURE(feature);
    CHECK(run.sdk.getConsent(feature));
  }
  CHECK(run.sdk.getConsent("activity"));
  CHECK(words(run.sent()) == Words{"begin", "consent given", "events[opened_shop]"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: a yes before start() does not count") {
  Server server;
  Run run(server, App().withoutDirectRequests().with([](Countly &sdk) { sdk.giveConsentAll(); }));
  CHECK_FALSE(run.sdk.getConsent("events"));
  CHECK(run.left() == NOTHING);
}

TEST_CASE("temp consent: remote config, feedback and star rating wait for the consent") {
  Server server;
  Run run(server, App().withRemoteConfig());
  std::string color = "color";
  run.sdk.updateRemoteConfig();
  run.sdk.updateRemoteConfigFor(&color, 1);
  run.sdk.updateRemoteConfigExcept(&color, 1);
  for (const char *key : {"[CLY]_nps", "[CLY]_survey", "[CLY]_star_rating", "[CLY]_push_action", "[CLY]_content_shown", "[CLY]_action"}) {
    run.sdk.RecordEvent(key, 1);
  }
  run.sdk.RecordEvent("[CLY]_orientation", 1);
  CHECK(run.left() == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "events[[CLY]_orientation]", "consent given"});
  CHECK(words(run.direct(3)) == Words{"health check", "remote config", "settings fetch"});
  CHECK(waitUntil([&run] { return run.sdk.getRemoteConfigValue("color") == "#FF9900"; }));
  run.sdk.RecordEvent("[CLY]_nps", 1);
  CHECK(words(run.sent()) == Words{"events[[CLY]_nps]"});
}

TEST_CASE("temp consent: the values of the config count before the decision") {
  Server server;
  Run run(server, App().with([](Countly &sdk) {
    sdk.setLocation("DE", "Berlin", "52.52,13.40", "203.0.113.7");
    sdk.setUserDetails({{"name", "Ada"}});
    sdk.setCustomUserDetails({{"tier", "gold"}});
    sdk.setCustomCrashSegmentation({{"build", "beta"}});
  }));
  run.sdk.crash().recordException("broken_shop", "at shop.cpp:12", false, {});
  CHECK(run.left() == NOTHING);

  SUBCASE("a no deletes the location and the profile, also for a later yes") {
    run.sdk.removeConsentAll();
    CHECK(words(run.sent()) == REFUSAL);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == Words{"consent given", "begin"});
  }

  SUBCASE("a yes sends them") {
    run.sdk.giveConsentAll();
    const std::vector<Request> sent = run.sent();
    REQUIRE(words(sent) == Words{"begin DE/Berlin user {\"custom\":{\"tier\":\"gold\"},\"name\":\"Ada\"}", "crash broken_shop", "consent given"});
    CHECK(sent[0].value("location") == "52.52,13.40");
    CHECK(sent[0].value("ip_address") == "203.0.113.7");
    CHECK(sent[1].object("crash")["_custom"] == json({{"build", "beta"}}));
  }
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: before the decision the update timer sends and stores nothing") {
  Server server;
  Run run(server, App().with([](Countly &sdk) { sdk.setAutomaticSessionUpdateInterval(1); }));
  run.sdk.views().openView("Shop");
  // the timer counts whole seconds of a clock that a test can't set
  std::this_thread::sleep_for(std::chrono::milliseconds(1100));
  CHECK(run.left() == NOTHING);
  CHECK(database() == inDatabase({deviceRow("user-1")}));

  run.sdk.giveConsentAll();
  run.sdk.views().closeViewWithName("Shop");
  std::vector<Request> sent = run.sent();
  REQUIRE(sent.size() >= 3);
  REQUIRE(describe(sent[2]) == "update");
  CHECK(std::stoi(sent[2].value("session_duration")) >= 1);
  // on a slow machine, the timer can report the session more than once
  sent.erase(std::remove_if(sent.begin(), sent.end(), [](const Request &request) { return describe(request) == "update"; }), sent.end());
  REQUIRE(words(sent) == Words{"begin", "events[+Shop start]", "consent given", "events[-Shop]"});
  CHECK(sent[3].object("events")[0]["dur"].get<double>() >= 1);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: before the decision the sessions that the app begins are recorded") {
  Server server;
  Run run(server, App().withManualSessions());
  CHECK(run.sdk.beginSession());
  CHECK(run.sdk.updateSession());
  run.sdk.RecordEvent("opened_shop", 1);
  CHECK(run.sdk.endSession());
  CHECK(run.left() == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "update", "events[opened_shop]", "end", "consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: the event queue threshold packs the events that wait") {
  Server server;
  Run run(server, App().with([](Countly &sdk) { sdk.setEventsToRQThreshold(2); }));
  for (const char *key : {"first", "second", "third"}) {
    run.sdk.RecordEvent(key, 1);
  }
  CHECK(run.sdk.checkRQSize() == 2);
  CHECK(run.sdk.checkEQSize() == 1);
  CHECK(server.left() == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "events[first, second]", "consent given", "events[third]"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: a settings answer that arrives before the decision is applied and stored") {
  Server server;
  server.answerSettings({{"eqs", 1}});
  Run run(server);
  changeUserDuringSettingsFetch(run, server);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  run.sdk.RecordEvent("first", 1);
  run.sdk.RecordEvent("second", 1);
  CHECK(run.sdk.checkEQSize() == 2);
  server.release();
  run.waitForSettings();
  // the call has the SDK compare the queue with its size, which is the one of the server as soon as the answer applies
  CHECK(waitUntil([&run] {
    run.sdk.setEventsToRQThreshold(100);
    return run.sdk.checkEQSize() == 0;
  }));
  CHECK(run.left() == NOTHING);
  CHECK(database() == inDatabase({deviceRow("bob"), countersRow("{\"sessions\":{\"end:a\":1}}"), "SDKBehaviorSettings {\"eqs\":1}"}));

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == ofUser("bob", {"begin", "events[first, second]", "consent given"}));
  CHECK(words(run.direct(1)) == Words{"bob: settings fetch"});
}

TEST_CASE("temp consent: a settings fetch that is due before the decision goes out once after it") {
  Server server;
  Run run(server);
  run.sdk.changeServerUrl("http://other.countly.notarealdomain", 9000);
  CHECK(run.left() == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

// ---------------------------------------------------------------------------
// The user gives the consent
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: a yes sends what was recorded in order, with the times of the recording") {
  Server server;
  Steps steps;
  steps.begin("start");
  Run run(server);
  steps.begin("view");
  run.sdk.views().openView("Shop");
  steps.begin("event");
  run.sdk.RecordEvent("opened_shop", 1);
  steps.begin("profile");
  run.sdk.setUserDetails({{"name", "Ada"}});
  steps.begin("error");
  run.sdk.crash().recordException("broken_shop", "at shop.cpp:12", false, {});
  steps.begin("location");
  run.sdk.setLocation("TR", "Izmir", "", "");
  steps.begin("waiting");
  CHECK(run.left() == NOTHING);
  steps.begin("yes");
  run.sdk.giveConsentAll();
  steps.begin("sending");

  const std::vector<Request> sent = run.sent();
  REQUIRE(words(sent) == Words{"begin"} + VISIT + Words{"consent given"});
  CHECK(steps.of(sent) == Words{"start", "profile", "profile", "error", "location", "yes"});
  CHECK(steps.at(eventIn(sent, "[CLY]_view")["timestamp"]) == "view");
  CHECK(steps.at(eventIn(sent, "opened_shop")["timestamp"]) == "event");
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  CHECK(run.left() == NOTHING);
}

TEST_CASE("temp consent: a yes sends complete requests") {
  Server server;
  Run run(server);
  const std::string shop = run.sdk.views().openView("Shop", {{"rail", "top"}});
  run.sdk.RecordEvent("opened_shop", {{"plan", "gold"}}, 2, 9.5, 3);
  run.sdk.setUserDetails({{"name", "Ada"}});
  run.sdk.crash().recordException("broken_shop", "at shop.cpp:12", false, {}, {{"shelf", "7"}});
  run.sdk.setLocation("TR", "Izmir", "", "");
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  const std::vector<Request> sent = run.sent();
  REQUIRE(words(sent) == Words{"begin"} + VISIT + Words{"consent given"});
  CHECK(valuesOf(sent, "rr") == Words{"5", "4", "3", "2", "1", "0"});

  const json metrics = {{"_os", "Windows"}, {"_os_version", "10"}, {"_device", "PC"}, {"_resolution", "1920x1080"}, {"_app_version", "2.4.1"}};
  json crash = metrics;
  crash.update({{"_name", "broken_shop"}, {"_error", "at shop.cpp:12"}, {"_nonfatal", true}, {"_logs", ""}, {"_custom", {{"shelf", "7"}}}, {"_ob", 0}, {"_cvid", shop}});
  json events = sent[1].object("events");
  REQUIRE(events.size() == 2);
  const std::string openedShop = events[1]["id"].get<std::string>();
  CHECK_FALSE(openedShop.empty());
  for (json &event : events) {
    for (const char *time : {"timestamp", "hour", "dow"}) {
      CHECK(event[time].is_number());
      event.erase(time);
    }
  }
  CHECK(events[0] == json({{"key", "[CLY]_view"}, {"count", 1}, {"sum", 0}, {"dur", 0}, {"id", shop}, {"pvid", ""}, {"segmentation", {{"_idv", shop}, {"name", "Shop"}, {"rail", "top"}, {"segment", "Windows"}, {"start", "1"}, {"visit", "1"}}}}));
  CHECK(events[1] == json({{"key", "opened_shop"}, {"count", 2}, {"sum", 9.5}, {"dur", 3}, {"id", openedShop}, {"cvid", shop}, {"peid", ""}, {"segmentation", {{"plan", "gold"}}}}));
  json allGiven = json::object();
  for (const std::string &feature : ALL_FEATURES) {
    allGiven[feature] = true;
  }

  CHECK(sent[0].object("metrics") == metrics);
  CHECK(sent[2].object("user_details") == json({{"name", "Ada"}}));
  CHECK(sent[3].object("crash") == crash);
  CHECK(sent[4].value("country_code") == "TR");
  CHECK(sent[4].value("city") == "Izmir");
  CHECK(sent[5].object("consent") == allGiven);
  const std::vector<std::vector<std::string>> own = {{"begin_session", "metrics"}, {"events"}, {"user_details"}, {"crash"}, {"country_code", "city"}, {"consent"}};
  for (size_t index = 0; index < sent.size(); index++) {
    CAPTURE(index);
    std::map<std::string, std::string> parameters = sent[index].parameters;
    for (const std::string &name : own[index]) {
      parameters.erase(name);
    }
    const std::tm local = cly::utils::localTime(static_cast<std::time_t>(std::stoll(parameters.at("timestamp")) / 1000));
    CHECK(parameters.at("hour") == std::to_string(local.tm_hour));
    CHECK(parameters.at("dow") == std::to_string(local.tm_wday));
    for (const char *name : {"timestamp", "hour", "dow", "tz", "rr"}) {
      CHECK(parameters.erase(name) == 1);
    }
    CHECK(json(parameters) == json({{"app_key", COUNTLY_TEST_APP_KEY}, {"device_id", "user-1"}, {"t", "0"}, {"av", "2.4.1"}, {"sdk_name", COUNTLY_SDK_NAME}, {"sdk_version", COUNTLY_SDK_VERSION}}));
  }
  const std::vector<Request> direct = run.direct(2);
  CHECK(words(direct) == Words{"health check", "settings fetch"});
  CHECK(valuesOf(direct, "metrics") == Words{"{\"_app_version\":\"2.4.1\"}", ""});
}

TEST_CASE("temp consent: a yes does not interrupt what runs, and the session stays the only one") {
  Server server;
  Run run(server);
  const std::string shop = run.sdk.views().openView("Shop");
  run.sdk.crash().addBreadcrumb("opened the shop");
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "events[+Shop start]", "consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});

  run.sdk.views().closeViewWithID(shop);
  run.sdk.crash().recordException("late", "at shop.cpp:20", false, {});
  run.stop();
  CHECK(words(run.sent()) == Words{"crash late after opened the shop", "events[-Shop]", "end"});
}

TEST_CASE("temp consent: events that were not packed at the yes follow with their own times") {
  Server server;
  Steps steps;
  Run run(server);
  steps.begin("event");
  run.sdk.RecordEvent("not_packed", 1);
  steps.begin("yes");
  CHECK(server.left() == NOTHING);
  run.sdk.giveConsentAll();
  const std::vector<Request> sent = run.sent();
  REQUIRE(words(sent) == Words{"begin", "consent given", "events[not_packed]"});
  CHECK(steps.at(eventIn(sent, "not_packed")["timestamp"]) == "event");
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});

  // they do not wait in memory any more, so the next user has none of them
  run.sdk.setDeviceID("bob", false);
  CHECK(words(run.sent()) == Words{"end"});
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == ofUser("bob", {"begin", "consent given"}));
  CHECK(words(run.direct(1)) == Words{"bob: settings fetch"});
}

TEST_CASE("temp consent: a second yes changes nothing") {
  Server server;
  Run run(server);
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  run.sdk.giveConsentAll();
  CHECK(run.left() == NOTHING);
}

TEST_CASE("temp consent: a decision while the update loop makes its passes sends each request once") {
  for (int round = 0; round < 30; round++) {
    CAPTURE(round);
    const bool given = round % 2 == 0;
    Server server;
    Run run(server, App().withRemoteConfig());
    recordVisit(run.sdk);
    listener.freeLoop();
    given ? run.sdk.giveConsentAll() : run.sdk.removeConsentAll();
    CHECK(words(run.direct(given ? 3 : 2)) == (given ? Words{"health check", "remote config", "settings fetch"} : Words{"health check", "settings fetch"}));
    run.stop();
    CHECK(words(run.sent()) == (given ? Words{"begin"} + VISIT + Words{"consent given", "end"} : REFUSAL));
  }
}

TEST_CASE("temp consent: a decision sends no settings fetch and no health check that the app turned off") {
  Server server;
  Run run(server, App().withoutDirectRequests());
  CHECK(run.left() == NOTHING);

  SUBCASE("a yes") {
    run.sdk.giveConsentAll();
    CHECK(run.left() == Words{"begin", "consent given"});
  }

  SUBCASE("a no") {
    run.sdk.removeConsentAll();
    CHECK(run.left() == REFUSAL);
  }
}

#ifdef COUNTLY_USE_SQLITE
TEST_CASE("temp consent: a yes stores what was recorded, and the next run sends it when the app ends before") {
  Server server;
  Run run(server, App().withSleepingLoop().withoutHealthCheck());
  recordVisit(run.sdk);
  run.sdk.RecordEvent("not_packed", 1);
  CHECK(database() == Words{deviceRow("user-1")});
  run.sdk.giveConsentAll();
  run.sdk.RecordEvent("after_the_yes", 1);
  CHECK(rows("Requests") == Words{"begin"} + VISIT + Words{"consent given"});
  CHECK(rows("events") == Words{"not_packed", "after_the_yes"});
  CHECK(words(run.direct(1)) == Words{"settings fetch"});
  run.end();

  Run next(server, App().withConsentForAll());
  CHECK(words(next.sent()) == Words{"begin"} + VISIT + Words{"consent given", "events[not_packed, after_the_yes]", "consent given", "begin"});
  CHECK(words(next.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: when the database refuses the write of a yes, the log has an error and the SDK works on") {
  Server server;
  Run run(server, App().withoutDirectRequests());
  recordVisit(run.sdk);
  run.sdk.RecordEvent("not_packed", 1);
  query("ALTER TABLE Requests RENAME TO Moved;");
  query("DROP TABLE events;");
  run.sdk.giveConsentAll();
  CHECK(listener.waitFor("RQInsertAllAtEnd, The requests were not stored, error = no such table: Requests"));
  CHECK(listener.waitFor("storeHeldData, The events were not stored, SQLite error: no such table: events"));
  CHECK(logCodes(run.sdk) == json({{"e501", 1}}));

  query("ALTER TABLE Moved RENAME TO Requests;");
  query("CREATE TABLE events (evtid INTEGER PRIMARY KEY, event TEXT);");
  run.sdk.RecordEvent("after_the_yes", 1);
  CHECK(run.left() == Words{"events[after_the_yes]"});
}
#endif

// ---------------------------------------------------------------------------
// The user refuses the consent
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: a no deletes what was recorded and sends only the refusal") {
  Server server;
  Run run(server);
  recordVisit(run.sdk);
  run.sdk.RecordEvent("not_packed", 1);
  CHECK(server.left() == NOTHING);
  run.sdk.removeConsentAll();
  CHECK(run.sdk.checkRQSize() == 2);
  CHECK(run.sdk.checkEQSize() == 0);
  CHECK_FALSE(run.sdk.IsSessionRunning());

  CHECK(words(run.sent()) == REFUSAL);
  const std::vector<Request> direct = run.direct(2);
  CHECK(words(direct) == Words{"health check", "settings fetch"});
  CHECK(healthCheckIn(direct) == json({{"el", 0}, {"wl", 0}, {"sc", -1}, {"em", ""}, {"bom", 0}, {"cbom", 0}, {"fu", json::object()}, {"lc", json::object()}}));
  CHECK(valuesOf(direct, "metrics") == Words{"", ""});
  run.waitForSettings();
  CHECK(database() == inDatabase({deviceRow("user-1"), countersRow(), "SDKBehaviorSettings {}"}));
  CHECK(foundInFiles(VISIT_TEXTS + Words{"not_packed"}) == NOTHING);
  run.stop();
  CHECK(run.left() == NOTHING);
}

TEST_CASE("temp consent: after a no the features have forgotten what was recorded") {
  Server server;
  Run run(server);
  const std::string shop = run.sdk.views().openView("Shop");
  run.sdk.RecordEvent("opened_shop", 1);
  run.sdk.crash().addBreadcrumb("opened the shop");
  run.sdk.setLocation("TR", "Izmir", "", "");
  CHECK(run.left() == NOTHING);
  run.sdk.removeConsentAll();
  CHECK(words(run.sent()) == REFUSAL);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"consent given", "begin"});
  run.sdk.views().closeViewWithID(shop);
  // the code of a call for a view that is not running
  CHECK(logCodes(run.sdk) == json({{"w730", 1}}));
  run.sdk.views().openView("Home");
  run.sdk.RecordEvent("opened_home", 1);
  run.sdk.crash().recordException("late", "at home.cpp:8", false, {});
  const std::vector<Request> sent = run.sent();
  CHECK(words(sent) == Words{"crash late", "events[+Home start, opened_home]"});
  CHECK(eventIn(sent, "[CLY]_view")["pvid"] == "");
  CHECK(eventIn(sent, "opened_home")["peid"] == "");
  run.stop();
  CHECK(words(run.sent()) == Words{"end"});
}

TEST_CASE("temp consent: what follows a no is not kept") {
  Server server;
  Run run(server);
  CHECK(run.left() == NOTHING);
  run.sdk.removeConsentAll();
  CHECK(words(run.sent()) == REFUSAL);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  recordVisit(run.sdk);
  run.sdk.crash().addBreadcrumb("opened the shop");
  CHECK(run.sdk.checkRQSize() == 0);
  CHECK(run.sdk.checkEQSize() == 0);

  SUBCASE("for a later yes") {
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == Words{"consent given", "begin"});
    run.sdk.crash().recordException("late", "at home.cpp:8", false, {});
    run.sdk.views().stopAllViews();
    CHECK(words(run.sent()) == Words{"crash late"});
  }

  SUBCASE("for the next user") {
    run.sdk.setDeviceID("bob", false);
    run.sdk.crash().recordException("late", "at home.cpp:8", false, {});
    run.sdk.views().stopAllViews();
    CHECK(run.left() == NOTHING);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == ofUser("bob", {"begin", "crash late", "consent given"}));
    CHECK(words(run.direct(1)) == Words{"bob: settings fetch"});
  }
}

TEST_CASE("temp consent: a profile change that waits for the first session belongs to its user") {
  Server server;
  Run run(server, App().withManualSessions().withoutDirectRequests().with([](Countly &sdk) { sdk.setUserDetails({{"name", "Ada"}}); }));
  CHECK(run.left() == NOTHING);

  SUBCASE("a yes keeps it for the session") {
    run.sdk.giveConsentAll();
    run.sdk.beginSession();
    CHECK(run.left() == Words{"consent given", "begin user {\"name\":\"Ada\"}"});
  }

  SUBCASE("a no deletes it") {
    run.sdk.removeConsentAll();
    run.sdk.giveConsentAll();
    run.sdk.beginSession();
    CHECK(run.left() == REFUSAL + Words{"consent given", "begin"});
  }

  SUBCASE("a device ID change without merge deletes it") {
    run.sdk.setDeviceID("bob", false);
    run.sdk.beginSession();
    run.sdk.giveConsentAll();
    CHECK(run.left() == ofUser("bob", {"begin", "consent given"}));
  }
}

TEST_CASE("temp consent: a no sends one location erase, also when the location is off") {
  Server server;
  Run run(server);
  run.sdk.disableLocation();
  CHECK(run.left() == NOTHING);
  run.sdk.removeConsentAll();
  CHECK(words(run.sent()) == REFUSAL);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: a second no changes nothing") {
  Server server;
  Run run(server);
  CHECK(run.left() == NOTHING);
  run.sdk.removeConsentAll();
  CHECK(words(run.sent()) == REFUSAL);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  run.sdk.removeConsentAll();
  CHECK(run.left() == NOTHING);
}

TEST_CASE("temp consent: a no after a yes sends what was recorded with consent") {
  Server server;
  Run run(server);
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});

  run.sdk.views().openView("Shop");
  run.sdk.RecordEvent("with_consent", 1);
  run.sdk.removeConsentAll();
  run.sdk.RecordEvent("without_consent", 1);
  CHECK(words(run.sent()) == Words{"events[+Shop start, with_consent, -Shop]", "end"} + REFUSAL);
}

// ---------------------------------------------------------------------------
// No decision, and what was recorded with consent before
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: without a decision, the next run has nothing of the run before") {
  Server server;
  {
    Run run(server);
    recordVisit(run.sdk);
    run.sdk.RecordEvent("not_packed", 1);
    CHECK(run.left() == NOTHING);
  }
  Steps steps;
  steps.begin("next run");
  Run next(server);
  CHECK(next.left() == NOTHING);
  next.sdk.giveConsentAll();
  const std::vector<Request> sent = next.sent();
  REQUIRE(words(sent) == Words{"begin", "consent given"});
  CHECK(steps.of(sent) == Words{"next run", "next run"});
  CHECK(words(next.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: stop() loses what waits for the decision") {
  Server server;
  App app;
  SUBCASE("when it ends at once") {}
  SUBCASE("when it closes by sending") { app = app.thatClosesBySending(); }
  Run run(server, app);
  recordVisit(run.sdk);
  run.sdk.RecordEvent("not_packed", 1);
  run.stop();
  CHECK(run.left() == NOTHING);
  CHECK(database() == inDatabase({deviceRow("user-1")}));
  run.end();
  CHECK(database() == inDatabase({deviceRow("user-1")}));

  Run next(server);
  next.sdk.giveConsentAll();
  CHECK(words(next.sent()) == Words{"begin", "consent given"});
  CHECK(words(next.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: a request with consent is on its way during the decision") {
  Server server;
  server.answerSettings({{"cr", true}});
  server.hold("settings fetch");
  Run run(server, App().withoutRequirement());
  run.sdk.RecordEvent("before", 1);
  letServerRequireConsent(run, server);
  recordVisit(run.sdk);
  server.hold("begin");
  REQUIRE(listener.beginPass());
  server.waitUntilHeld();

  Words behind;
  SUBCASE("a yes goes behind it") {
    run.sdk.giveConsentAll();
    behind = VISIT + Words{"consent given"};
  }
  SUBCASE("a no keeps it") {
    run.sdk.removeConsentAll();
    behind = REFUSAL;
  }
  server.release();
  CHECK(words(run.sent()) == Words{"begin", "events[before]"} + behind);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: stop() sends what was recorded with consent before the server required it") {
  Server server;
  server.answerSettings({{"cr", true}});
  server.hold("settings fetch");
  Run run(server, App().withoutRequirement());
  run.sdk.RecordEvent("before", 1);
  letServerRequireConsent(run, server);
  run.sdk.RecordEvent("after", 1);
  run.stop();
  CHECK(words(run.sent()) == Words{"begin", "events[before]"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

#ifdef COUNTLY_USE_SQLITE
namespace {
/**
 * What an earlier run with consent leaves when its process ends before it sent something. The last event was not packed.
 */
const Words EARLIER{"consent given", "begin", "events[earlier]", "events[earlier_unpacked]"};

void makeEarlierRun(const Server &server) {
  Run run(server, App().withConsentForAll().withSleepingLoop());
  run.sdk.RecordEvent("earlier", 1);
  run.sdk.flushEvents();
  run.sdk.RecordEvent("earlier_unpacked", 1);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  run.waitForSettings();
}

/**
 * An earlier run with consent that merged its user into "ada", and whose process ended before it sent something.
 */
const Words EARLIER_MERGE = Words{"consent given", "begin"} + ofUser("ada", {"merge of user-1"});

void makeEarlierRunWithMerge(const Server &server) {
  Run run(server, App().withConsentForAll().withSleepingLoop());
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  run.waitForSettings();
  run.sdk.setDeviceID("ada", true);
}
} // namespace

TEST_CASE("temp consent: what an earlier run recorded with consent is sent before the decision") {
  Server server;
  makeEarlierRun(server);
  const Words counters = rows("HealthCheck");
  App app;
  std::string user = "user-1";
  SUBCASE("for the same user") {}
  SUBCASE("for another user") {
    user = "bob";
    app = app.as("bob");
  }
  SUBCASE("while the device ID is kept between starts") {
    app = app.with([](Countly &sdk) { sdk.setClearStoredDeviceID(false); });
  }

  Run run(server, app);
  CHECK(rows("Requests") == EARLIER);
  CHECK(rows("events") == NOTHING);
  recordVisit(run.sdk);
  run.sdk.RecordEvent("not_packed", 1);
  const std::vector<Request> sent = run.sent();
  CHECK(words(sent) == EARLIER);
  CHECK(valuesOf(sent, "rr") == Words{"3", "2", "1", "0"});
  CHECK(run.left() == NOTHING);
  CHECK(database() == Words{deviceRow(user), "HealthCheck " + counters.list.at(0), "SDKBehaviorSettings {}"});
}

TEST_CASE("temp consent: a decision keeps what an earlier run recorded with consent") {
  Server server;
  makeEarlierRun(server);
  Run run(server);
  recordVisit(run.sdk);
  run.sdk.RecordEvent("not_packed", 1);

  SUBCASE("a yes goes behind it") {
    run.sdk.giveConsentAll();
    CHECK(rows("Requests") == EARLIER + Words{"begin"} + VISIT + Words{"consent given"});
    CHECK(rows("events") == Words{"not_packed"});
    CHECK(words(run.sent()) == EARLIER + Words{"begin"} + VISIT + Words{"consent given", "events[not_packed]"});
  }

  SUBCASE("a no") {
    run.sdk.removeConsentAll();
    CHECK(rows("Requests") == EARLIER + REFUSAL);
    CHECK(rows("events") == NOTHING);
    CHECK(words(run.sent()) == EARLIER + REFUSAL);
  }

  SUBCASE("the next user") {
    run.sdk.setDeviceID("bob", false);
    CHECK(rows("Requests") == EARLIER);
    CHECK(words(run.sent()) == EARLIER);
    CHECK(run.left() == NOTHING);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == ofUser("bob", {"begin", "consent given"}));
  }
  CHECK(run.direct(2).size() == 2);
}

TEST_CASE("temp consent: a merge request of an earlier run holds nothing back after the decision") {
  SUBCASE("while the stored settings turn networking off") {
    const App app = App().withoutHealthCheck();
    Server server;
    server.answerSettings({{"networking", false}});
    {
      Run run(server, app.withConsentForAll().withSleepingLoop());
      CHECK(words(run.direct(1)) == Words{"settings fetch"});
      run.waitForSettings();
      run.sdk.setDeviceID("ada", true);
    }
    server.answerSettings({{"networking", true}});
    Run run(server, app.as("ada"));
    CHECK(run.left() == NOTHING);

    Words behind;
    SUBCASE("a yes") {
      run.sdk.giveConsentAll();
      behind = {"begin", "consent given"};
    }
    SUBCASE("a no") {
      run.sdk.removeConsentAll();
      behind = REFUSAL;
    }
    CHECK(words(run.direct(1)) == Words{"ada: settings fetch"});
    run.waitForSettings();
    // the answer turns networking on just after it is logged
    Words sent;
    CHECK(waitUntil([&run, &sent] {
      sent = sent + words(run.sent());
      return run.sdk.checkRQSize() == 0;
    }));
    CHECK(sent == EARLIER_MERGE + ofUser("ada", behind));
    CHECK(words(run.direct(1)) == Words{"ada: settings fetch"});
  }

  SUBCASE("while the server refuses the request in front of it") {
    Server server;
    makeEarlierRunWithMerge(server);
    server.refuse("consent given");
    Run run(server, App().as("ada").withRemoteConfig());
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == Words{"consent given"});
    CHECK(words(run.direct(3)) == ofUser("ada", {"health check", "remote config", "settings fetch"}));
  }
}

TEST_CASE("temp consent: the merge request of an earlier run does not count as the one of this run") {
  Server server;
  makeEarlierRunWithMerge(server);
  Run run(server, App().as("ada"));
  run.sdk.setDeviceID("eve", true);

  SUBCASE("when it is sent before the yes") {
    CHECK(words(run.sent()) == EARLIER_MERGE);
    CHECK(run.left() == NOTHING);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == ofUser("ada", {"begin"}) + ofUser("eve", {"merge of ada", "consent given"}));
  }

  SUBCASE("when it is sent after the yes") {
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == EARLIER_MERGE + ofUser("ada", {"begin"}) + ofUser("eve", {"merge of ada", "consent given"}));
  }
  CHECK(words(run.direct(2)) == ofUser("eve", {"health check", "settings fetch"}));
  CHECK(server.firstOf("eve") == "merge of ada");
}

TEST_CASE("temp consent: the health check counters of an earlier run stay until the decision") {
  Server server;
  {
    Run run(server, App().withConsentForAll());
    CHECK(words(run.sent()) == Words{"consent given", "begin"});
    CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
    run.sdk.RecordEvent("earlier", 1);
    CHECK(words(run.sent()) == Words{"events[earlier]"});
  }
  const Words earlier = database();
  CHECK(earlier == Words{deviceRow("user-1"), countersRow("{\"events\":{\"record\":1}}"), "SDKBehaviorSettings {}"});
  {
    Run run(server);
    recordVisit(run.sdk);
    run.sdk.giveConsent({"events"});
    CHECK(run.left() == NOTHING);
  }
  CHECK(database() == earlier);

  Run run(server);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "consent given"});
  json healthCheck = healthCheckIn(run.direct(2));
  CHECK(healthCheck["fu"] == json({{"events", {{"record", 1}}}}));
  CHECK(healthCheck["lc"] == json::object());
}
#endif

TEST_CASE("temp consent: a run that ends without a decision has sent nothing since the user had to decide") {
  const App app = App().withRemoteConfig();
  Server server;
  SUBCASE("from the start, whatever the app does") {
    Run run(server, app);
    recordVisit(run.sdk);
    run.sdk.setDeviceID("ada", true);
    run.sdk.changeServerUrl("http://other.countly.notarealdomain", 9000);
    run.sdk.changeAppKey("b3c2d1e0f9a8b7c6d5e4f3a2b1c0d9e8f7a6b5c4");
    run.sdk.updateRemoteConfig();
    recordVisit(run.sdk);
    run.sdk.setDeviceID("bob", false);
    recordVisit(run.sdk);
    CHECK(run.left() == NOTHING);
  }

  SUBCASE("after a yes and a device ID change without merge") {
    Run run(server, app);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == Words{"begin", "consent given"});
    CHECK(words(run.direct(3)) == Words{"health check", "remote config", "settings fetch"});
    run.sdk.setDeviceID("bob", false);
    recordVisit(run.sdk);
    CHECK(words(run.sent()) == Words{"end"});
  }

  SUBCASE("after the delivery of a merge request from before the server required consent") {
    server.answerSettings({{"cr", true}});
    server.hold("settings fetch");
    Run run(server, app.withoutRequirement());
    CHECK(words(run.direct(3)) == Words{"health check", "remote config", "settings fetch"});
    run.sdk.setDeviceID("ada", true);
    letServerRequireConsent(run, server);
    recordVisit(run.sdk);
    CHECK(words(run.sent()) == Words{"begin", "ada: merge of user-1"});
  }

#ifdef COUNTLY_USE_SQLITE
  SUBCASE("after the delivery of a merge request of an earlier run") {
    makeEarlierRunWithMerge(server);
    Run run(server, app.as("ada"));
    recordVisit(run.sdk);
    CHECK(words(run.sent()) == EARLIER_MERGE);
  }
#endif

  // the run is over, so its thread that fetches the settings is too, and a request from it has arrived
  CHECK(server.left() == NOTHING);
}

// ---------------------------------------------------------------------------
// Limit
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: when more requests wait than the request queue holds, the oldest ones go") {
  App app = App().withManualSessions();
  SUBCASE("with the size the app gives") {
    app = app.with([](Countly &sdk) { sdk.setMaxRequestQueueSize(3); });
  }
  SUBCASE("with the size of the server's settings, which wins") {
    app = app.with([](Countly &sdk) {
      sdk.setMaxRequestQueueSize(5);
      sdk.setSDKBehaviorSettings("{\"rqs\":3}");
    });
  }
  Server server;
  Run run(server, app);
  for (int number = 1; number <= 5; number++) {
    run.sdk.setUserDetails({{"name", std::to_string(number)}});
  }
  CHECK(run.sdk.checkRQSize() == 3);
  CHECK(logCodes(run.sdk) == json({{"w310", 2}}));
  CHECK(run.left() == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"user {\"name\":\"4\"}", "user {\"name\":\"5\"}", "consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: a request queue size of 0 is ignored, so what is recorded waits") {
  Server server;
  Run run(server, App().withManualSessions().with([](Countly &sdk) { sdk.setMaxRequestQueueSize(0); }));
  run.sdk.setUserDetails({{"name", "1"}});
  run.sdk.setUserDetails({{"name", "2"}});
  CHECK(run.sdk.checkRQSize() == 2);
  CHECK(logCodes(run.sdk) == json({{"w121", 1}}));
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"user {\"name\":\"1\"}", "user {\"name\":\"2\"}", "consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: a yes drops the oldest stored requests when all together are too many") {
  Server server;
  server.answerSettings({{"cr", true}});
  server.hold("settings fetch");
  Run run(server, App().withoutRequirement().with([](Countly &sdk) { sdk.setMaxRequestQueueSize(5); }));
  run.sdk.RecordEvent("before", 1);
  letServerRequireConsent(run, server);
  for (int number = 1; number <= 4; number++) {
    run.sdk.setUserDetails({{"name", std::to_string(number)}});
  }
  CHECK(run.sdk.checkRQSize() == 6);
  run.sdk.giveConsentAll();
  CHECK(run.sdk.checkRQSize() == 5);
  CHECK(logCodes(run.sdk) == json({{"w310", 2}}));
  CHECK(words(run.sent()) == Words{"user {\"name\":\"1\"}", "user {\"name\":\"2\"}", "user {\"name\":\"3\"}", "user {\"name\":\"4\"}", "consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

// ---------------------------------------------------------------------------
// All features at once only
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: calls that leave a feature out decide nothing and give a warning") {
  Server server;
  Run run(server);
  recordVisit(run.sdk);
  run.sdk.createFeatureGroup("activity", {"sessions", "events", "views"});
  run.sdk.giveConsent({"events"});
  run.sdk.giveConsent(std::vector<std::string>(ALL_FEATURES.begin() + 1, ALL_FEATURES.end()));
  run.sdk.giveConsent({"activity"});
  run.sdk.removeConsent({"views", "sessions"});
  run.sdk.setConsent({"crashes"}, true);
  run.sdk.setConsentFeatureGroup("activity", true);
  CHECK(logCodes(run.sdk) == json({{"w402", 6}}));
  CHECK_FALSE(run.sdk.getConsent("events"));
  CHECK(run.left() == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin"} + VISIT + Words{"consent given"});
  json healthCheck = healthCheckIn(run.direct(2));
  CHECK(healthCheck["lc"] == json({{"w402", 6}}));
  CHECK(healthCheck["wl"] == 6);
}

TEST_CASE("temp consent: a list in the config that leaves a feature out decides nothing and gives a warning") {
  Server server;
  App app;
  SUBCASE("given after the option") {
    app = app.with([](Countly &sdk) { sdk.setConsentEnabled({"events", "sessions"}); });
  }
  SUBCASE("given before the option") {
    app = app.withoutOption().with([](Countly &sdk) {
      sdk.setConsentEnabled({"events", "sessions"});
      sdk.enableTempConsentMode();
    });
  }
  Run run(server, app);
  CHECK_FALSE(run.sdk.getConsent("events"));
  CHECK(logCodes(run.sdk) == json({{"w402", 1}}));
  recordVisit(run.sdk);
  CHECK(run.left() == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin"} + VISIT + Words{"consent given"});
  json healthCheck = healthCheckIn(run.direct(2));
  CHECK(healthCheck["lc"] == json({{"w402", 1}}));
  CHECK(healthCheck["wl"] == 1);
}

TEST_CASE("temp consent: calls that leave a feature out are ignored after the decision too") {
  Server server;
  SUBCASE("after a yes") {
    Run run(server);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == Words{"begin", "consent given"});
    CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
    run.sdk.removeConsent({"events", "sessions"});
    run.sdk.RecordEvent("still_with_consent", 1);
    CHECK(words(run.sent()) == Words{"events[still_with_consent]"});
    CHECK(logCodes(run.sdk) == json({{"w402", 1}}));
  }

  SUBCASE("after a no") {
    Run run(server);
    run.sdk.removeConsentAll();
    CHECK(words(run.sent()) == REFUSAL);
    CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
    run.sdk.giveConsent({"events", "sessions"});
    run.sdk.RecordEvent("without_consent", 1);
    CHECK(run.left() == NOTHING);
    CHECK(logCodes(run.sdk) == json({{"w402", 1}}));
  }

  SUBCASE("after the consent of the config") {
    Run run(server, App().withConsentForAll());
    CHECK(words(run.sent()) == Words{"consent given", "begin"});
    CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
    run.sdk.removeConsent({"events", "sessions"});
    run.sdk.RecordEvent("still_with_consent", 1);
    CHECK(words(run.sent()) == Words{"events[still_with_consent]"});
    CHECK(logCodes(run.sdk) == json({{"w402", 1}}));
  }
}

TEST_CASE("temp consent: a call that names every feature decides") {
  const std::vector<std::string> everyFeature(ALL_FEATURES.rbegin(), ALL_FEATURES.rend());
  std::function<void(Countly &, bool)> decide;
  json codes = json::object();
  SUBCASE("a list") {
    decide = [&everyFeature](Countly &sdk, bool given) { given ? sdk.giveConsent(everyFeature) : sdk.removeConsent(everyFeature); };
  }
  SUBCASE("a list with a name the SDK does not know") {
    decide = [&everyFeature](Countly &sdk, bool given) {
      std::vector<std::string> names = everyFeature;
      names.push_back("push");
      sdk.setConsent(names, given);
    };
    codes = {{"w402", 1}};
  }
  SUBCASE("a group") {
    decide = [&everyFeature](Countly &sdk, bool given) {
      sdk.createFeatureGroup("everything", everyFeature);
      sdk.setConsentFeatureGroup("everything", given);
    };
  }

  for (const bool given : {true, false}) {
    CAPTURE(given);
    Server server;
    Run run(server);
    recordVisit(run.sdk);
    CHECK(run.left() == NOTHING);
    decide(run.sdk, given);
    CHECK(run.sdk.getConsent("events") == given);
    CHECK(words(run.sent()) == (given ? Words{"begin"} + VISIT + Words{"consent given"} : REFUSAL));
    CHECK(healthCheckIn(run.direct(2))["lc"] == codes);
  }
}

// ---------------------------------------------------------------------------
// Device ID changes
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: a device ID change with merge keeps what was recorded and puts the merge request behind it") {
  Server server;
  Run run(server, App().withRemoteConfig());
  recordVisit(run.sdk);
  run.sdk.setDeviceID("ada", true);
  run.sdk.crash().recordException("after_the_login", "at shop.cpp:30", false, {});
  CHECK(run.left() == NOTHING);
  CHECK(database() == inDatabase({deviceRow("ada")}));

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin"} + VISIT + ofUser("ada", {"merge of user-1", "crash after_the_login", "consent given"}));
  CHECK(words(run.direct(3)) == ofUser("ada", {"health check", "remote config", "settings fetch"}));
  CHECK(server.firstOf("ada") == "merge of user-1");
  CHECK(run.left() == NOTHING);
}

TEST_CASE("temp consent: a no deletes a waiting merge request too") {
  Server server;
  Run run(server);
  recordVisit(run.sdk);
  run.sdk.setDeviceID("ada", true);
  CHECK(run.left() == NOTHING);
  run.sdk.removeConsentAll();
  CHECK(words(run.sent()) == ofUser("ada", REFUSAL));
  CHECK(words(run.direct(2)) == ofUser("ada", {"health check", "settings fetch"}));
}

TEST_CASE("temp consent: what waits for a merge request goes out when the request queue is emptied") {
  Server server;
  Run run(server, App().withRemoteConfig());
  run.sdk.setDeviceID("ada", true);

  SUBCASE("after the yes") {
    CHECK(server.left() == NOTHING);
    run.sdk.giveConsentAll();
    run.sdk.flushQueues();
    CHECK(words(run.sent()) == NOTHING);
  }

  SUBCASE("before the yes") {
    run.sdk.flushQueues();
    CHECK(run.left() == NOTHING);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == Words{"ada: consent given"});
  }
  CHECK(words(run.direct(3)) == ofUser("ada", {"health check", "remote config", "settings fetch"}));
  CHECK(run.left() == NOTHING);
}

TEST_CASE("temp consent: a merge request from before the server required consent is sent, and what follows it waits") {
  Server server;
  server.answerSettings({{"cr", true}});
  server.hold("settings fetch");
  Run run(server, App().withoutRequirement().withRemoteConfig());
  CHECK(words(run.direct(3)) == Words{"health check", "remote config", "settings fetch"});
  run.sdk.setDeviceID("ada", true);
  letServerRequireConsent(run, server);
  CHECK(words(run.sent()) == Words{"begin"} + ofUser("ada", {"merge of user-1"}));
  CHECK(run.left() == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"ada: consent given"});
  CHECK(words(run.direct(2)) == ofUser("ada", {"remote config", "settings fetch"}));
}

TEST_CASE("temp consent: a device ID change without merge deletes what the previous user did, and the next user has not decided") {
  Server server;
  Run run(server);
  recordVisit(run.sdk);
  run.sdk.RecordEvent("not_packed", 1);
  run.sdk.crash().addBreadcrumb("opened the shop");
  run.sdk.setDeviceID("bob", false);
  CHECK(server.left() == NOTHING);
  CHECK(run.sdk.checkEQSize() == 0);
  CHECK(database() == inDatabase({deviceRow("bob")}));

  run.sdk.views().closeViewWithName("Shop");
  run.sdk.views().openView("Home");
  run.sdk.RecordEvent("opened_home", 1);
  run.sdk.crash().recordException("late", "at home.cpp:8", false, {});
  CHECK(run.left() == NOTHING);
  CHECK(database() == inDatabase({deviceRow("bob")}));
  CHECK(foundInFiles(VISIT_TEXTS + Words{"not_packed"}) == NOTHING);

  SUBCASE("a yes sends only what the next user did") {
    run.sdk.giveConsentAll();
    const std::vector<Request> sent = run.sent();
    CHECK(words(sent) == ofUser("bob", {"begin", "crash late", "events[+Home start, opened_home]", "consent given"}));
    CHECK(eventIn(sent, "[CLY]_view")["pvid"] == "");
    CHECK(eventIn(sent, "opened_home")["peid"] == "");
  }

  SUBCASE("a no sends the refusal of the next user") {
    run.sdk.removeConsentAll();
    CHECK(words(run.sent()) == ofUser("bob", REFUSAL));
  }
  CHECK(words(run.direct(2)) == ofUser("bob", {"health check", "settings fetch"}));
}

TEST_CASE("temp consent: after a yes, a device ID change without merge sends all of the old user and holds the next one") {
  Server server;
  Run run(server);
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  run.waitForSettings();

  Steps steps;
  run.sdk.setLocation("TR", "Izmir", "", "");
  run.sdk.views().openView("Shop");
  run.sdk.RecordEvent("opened_shop", 1);
  steps.begin("change");
  run.sdk.setDeviceID("bob", false);
  steps.begin("next user");
  run.sdk.views().openView("Home");
  run.sdk.RecordEvent("opened_home", 1);
  CHECK(words(run.sent()) == Words{"location TR/Izmir", "events[+Shop start, opened_shop, -Shop]", "end"});
  CHECK(run.left() == NOTHING);
  CHECK_FALSE(run.sdk.getConsent("events"));
  CHECK(database() == inDatabase({deviceRow("bob"), countersRow("{\"events\":{\"record\":1},\"sessions\":{\"end:a\":1},\"views\":{\"start\":1}}"), "SDKBehaviorSettings {}"}));

  run.sdk.giveConsentAll();
  const std::vector<Request> sent = run.sent();
  REQUIRE(words(sent) == ofUser("bob", {"begin", "events[+Home start, opened_home]", "consent given"}));
  CHECK(steps.at(std::stoll(sent[0].value("timestamp"))) == "change");
  CHECK(eventIn(sent, "[CLY]_view")["pvid"] == "");
  CHECK(eventIn(sent, "opened_home")["peid"] == "");
  CHECK(words(run.direct(1)) == Words{"bob: settings fetch"});
}

TEST_CASE("temp consent: a remote config download that the previous user started does not go out for the next one") {
  Server server;
  Run run(server, App().withoutDirectRequests().withRemoteConfig());
  server.hold("remote config");
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "consent given"});
  server.waitUntilHeld();
  // the second download follows the first one, which is still on its way
  run.sdk.changeServerUrl(COUNTLY_TEST_HOST, COUNTLY_TEST_PORT);
  run.sdk.setDeviceID("bob", false);
  CHECK(words(run.sent()) == Words{"consent given", "end"});
  CHECK(words(run.direct(1)) == Words{"remote config"});
  server.release();
  CHECK(listener.waitFor("runRemoteConfigFetch, the remote config download failed"));
  CHECK(run.left() == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == ofUser("bob", {"begin", "consent given"}));
  CHECK(words(run.direct(1)) == Words{"bob: remote config"});
}

TEST_CASE("temp consent: after a no, the next user has not decided") {
  Server server;
  Run run(server);
  CHECK(run.left() == NOTHING);
  run.sdk.RecordEvent("not_packed", 1);
  run.sdk.removeConsentAll();
  CHECK(words(run.sent()) == REFUSAL);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  run.sdk.setDeviceID("bob", false);
  run.sdk.RecordEvent("opened_home", 1);
  CHECK(run.left() == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == ofUser("bob", {"begin", "events[opened_home]", "consent given"}));
  CHECK(words(run.direct(1)) == Words{"bob: settings fetch"});
}

TEST_CASE("temp consent: the consent of the config is the one of the first user only") {
  Server server;
  SUBCASE("while consent is required") {
    Run run(server, App().withConsentForAll());
    CHECK(words(run.sent()) == Words{"consent given", "begin"});
    CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
    run.sdk.setDeviceID("bob", false);
    CHECK_FALSE(run.sdk.getConsent("events"));
    run.sdk.RecordEvent("opened_home", 1);
    CHECK(words(run.sent()) == Words{"end"});
    CHECK(run.left() == NOTHING);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == ofUser("bob", {"begin", "events[opened_home]", "consent given"}));
    CHECK(words(run.direct(1)) == Words{"bob: settings fetch"});
  }

  SUBCASE("when the server requires consent before the device ID change") {
    server.answerSettings({{"cr", true}});
    server.hold("settings fetch");
    Run run(server, App().withoutRequirement().withConsentForAll());
    server.release();
    REQUIRE(waitUntil([&run] { return run.sdk.checkRQSize() == 2; }));
    CHECK(run.sdk.getConsent("events"));
    CHECK(words(run.sent()) == Words{"begin", "consent given"});
    CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
    run.sdk.setDeviceID("bob", false);
    CHECK_FALSE(run.sdk.getConsent("events"));
    run.sdk.RecordEvent("opened_home", 1);
    CHECK(words(run.sent()) == Words{"end"});
    CHECK(run.left() == NOTHING);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == ofUser("bob", {"begin", "events[opened_home]", "consent given"}));
    CHECK(words(run.direct(1)) == Words{"bob: settings fetch"});
  }

  SUBCASE("when the server requires consent after the device ID change") {
    Run run(server, App().withoutRequirement().withConsentForAll());
    CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
    run.waitForSettings();
    server.answerSettings({{"cr", true}});
    run.sdk.setDeviceID("bob", false);
    CHECK(waitUntil([&run] { return !run.sdk.getConsent("events"); }));
    run.sdk.RecordEvent("opened_home", 1);
    CHECK(words(run.sent()) == Words{"begin", "end", "bob: begin"});
    CHECK(words(run.direct(1)) == Words{"bob: settings fetch"});
    CHECK(run.left() == NOTHING);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == ofUser("bob", {"events[opened_home]", "consent given"}));
  }
}

#ifdef COUNTLY_USE_SQLITE
TEST_CASE("temp consent: when the app ends right after a device ID change without merge, everything stays with its user") {
  Server server;
  {
    Run run(server, App().withSleepingLoop().withoutHealthCheck());
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == Words{"begin", "consent given"});
    CHECK(words(run.direct(1)) == Words{"settings fetch"});
    run.sdk.RecordEvent("with_consent", 1);
    CHECK(rows("events") == Words{"with_consent"});
    run.sdk.setDeviceID("bob", false);
    run.sdk.RecordEvent("opened_home", 1);
    CHECK(rows("Requests") == Words{"events[with_consent]", "end"});
    CHECK(rows("events") == NOTHING);
  }
  Run next(server, App().as("bob"));
  CHECK(words(next.sent()) == Words{"events[with_consent]", "end"});
  CHECK(next.left() == NOTHING);
  next.sdk.giveConsentAll();
  CHECK(words(next.sent()) == ofUser("bob", {"begin", "consent given"}));
  CHECK(words(next.direct(2)) == ofUser("bob", {"health check", "settings fetch"}));
}
#endif

// ---------------------------------------------------------------------------
// The server starts and stops to require consent
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: when the server starts to require consent, the run goes on and the user has not decided") {
  Server server;
  server.answerSettings({{"cr", true}});
  server.hold("settings fetch");
  Run run(server, App().withoutRequirement());
  run.sdk.views().openView("Shop");
  run.sdk.crash().addBreadcrumb("opened the shop");
  run.sdk.RecordEvent("before", 1);
  letServerRequireConsent(run, server);

  const std::vector<Request> before = run.sent();
  CHECK(words(before) == Words{"begin", "events[+Shop start, before]"});
  CHECK(valuesOf(before, "rr") == Words{"1", "0"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  run.sdk.crash().recordException("late", "at shop.cpp:20", false, {});
  run.sdk.RecordEvent("after", 1);
  run.sdk.views().closeViewWithName("Shop");
  CHECK(run.left() == NOTHING);
  CHECK(database() == inDatabase({deviceRow("user-1"), countersRow(), "SDKBehaviorSettings {\"cr\":true}"}));

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"crash late after opened the shop", "events[after, -Shop]", "consent given"});
  run.stop();
  CHECK(words(run.sent()) == Words{"end"});
}

TEST_CASE("temp consent: a no after the server started to require consent keeps what was recorded before") {
  Server server;
  server.answerSettings({{"cr", true}});
  server.hold("settings fetch");
  Run run(server, App().withoutRequirement());
  run.sdk.views().openView("Shop");
  letServerRequireConsent(run, server);
  recordVisit(run.sdk);
  run.sdk.removeConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "events[+Shop start]"} + REFUSAL);
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  run.stop();
  CHECK(run.left() == NOTHING);
}

TEST_CASE("temp consent: a profile change that waits for the first session is sent when the server starts to require consent") {
  Server server;
  server.answerSettings({{"cr", true}});
  server.hold("settings fetch");
  Run run(server, App().withoutRequirement().withManualSessions().with([](Countly &sdk) { sdk.setUserDetails({{"name", "Ada"}}); }));
  letServerRequireConsent(run, server);
  CHECK(words(run.sent()) == Words{"user {\"name\":\"Ada\"}"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  run.sdk.beginSession();
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "consent given"});
}

TEST_CASE("temp consent: a consent requirement of the server that is known at the start counts from the start") {
  Server server;
  server.answerSettings({{"cr", true}});
  App app = App().withoutRequirement().with([](Countly &sdk) { sdk.setUserDetails({{"name", "Grace"}}); });
  SUBCASE("from the settings that the app gives") {
    app = app.with([](Countly &sdk) { sdk.setSDKBehaviorSettings("{\"cr\":true}"); });
  }
#ifdef COUNTLY_USE_SQLITE
  SUBCASE("from the settings that an earlier run stored") {
    query("CREATE TABLE SDKBehaviorSettings (Key INTEGER PRIMARY KEY, SettingsData TEXT);");
    query("INSERT INTO SDKBehaviorSettings VALUES (1, '{\"cr\":true}');");
  }
#endif
  Run run(server, app);
  CHECK_FALSE(run.sdk.getConsent("events"));
  recordVisit(run.sdk);
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin user {\"name\":\"Grace\"}"} + VISIT + Words{"consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: a yes from before the server required consent does not count") {
  Server server;
  server.answerSettings({{"cr", true}});
  server.hold("settings fetch");
  Run run(server, App().withoutRequirement());
  run.sdk.giveConsentAll();
  letServerRequireConsent(run, server);
  run.sdk.RecordEvent("after", 1);
  CHECK(words(run.sent()) == Words{"begin"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"events[after]", "consent given"});
}

TEST_CASE("temp consent: when the server lifts the requirement before the decision, what waits is stored and sent") {
  Server server;
  server.answerSettings({{"cr", false}});
  Run run(server, App().withRemoteConfig());
  changeUserDuringSettingsFetch(run, server);
  CHECK(words(run.direct(3)) == Words{"health check", "remote config", "settings fetch"});
  run.sdk.RecordEvent("opened_home", 1);
  CHECK(run.left() == NOTHING);
  server.release();
  REQUIRE(waitUntil([&run] { return run.sdk.getConsent("events"); }));
  CHECK(words(run.sent()) == ofUser("bob", {"begin", "events[opened_home]"}));
  CHECK(words(run.direct(2)) == ofUser("bob", {"remote config", "settings fetch"}));

  // required again, and this user has still not decided
  run.waitForSettings(2);
  server.answerSettings({{"cr", true}});
  server.hold("settings fetch");
  run.sdk.changeServerUrl(COUNTLY_TEST_HOST, COUNTLY_TEST_PORT);
  CHECK(words(run.direct(2)) == ofUser("bob", {"remote config", "settings fetch"}));
  letServerRequireConsent(run, server);
  run.sdk.RecordEvent("required_again", 1);
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == ofUser("bob", {"events[required_again]", "consent given"}));
  CHECK(words(run.direct(1)) == Words{"bob: remote config"});
}

TEST_CASE("temp consent: a decision stays when the server lifts the requirement and requires consent again") {
  Server server;
  server.answerSettings({{"cr", false}});
  Run run(server);
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  CHECK(listener.waitFor("ConsentRequirementChanged, the server lifted the consent requirement"));

  server.answerSettings({{"cr", true}});
  run.sdk.changeServerUrl(COUNTLY_TEST_HOST, COUNTLY_TEST_PORT);
  CHECK(listener.waitFor("ConsentRequirementChanged, the server requires consent"));
  CHECK(waitUntil([&run] { return run.sdk.checkRQSize() == 1; }));
  CHECK(run.sdk.getConsent("events"));
  run.sdk.RecordEvent("still_with_consent", 1);
  CHECK(words(run.sent()) == Words{"consent given", "events[still_with_consent]"});
  CHECK(words(run.direct(1)) == Words{"settings fetch"});
}

// ---------------------------------------------------------------------------
// Crashes
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: a fatal crash before the decision leaves nothing when the app ends, and waits when it goes on") {
  Server server;
  {
    Run run(server);
    run.sdk.crash().addBreadcrumb("opened the shop");
    run.sdk.crash().recordException("broken_shop", "at shop.cpp:12", true, {});
    CHECK(run.sdk.checkRQSize() == 2);
    CHECK(run.left() == NOTHING);
    CHECK(database() == inDatabase({deviceRow("user-1")}));
  }
  CHECK(database() == inDatabase({deviceRow("user-1")}));
  CHECK(foundInFiles({"broken_shop", "opened"}) == NOTHING);

  Run next(server);
  next.sdk.crash().recordException("broken_home", "at home.cpp:8", true, {});
  CHECK(next.left() == NOTHING);
  next.sdk.giveConsentAll();
  CHECK(words(next.sent()) == Words{"begin", "fatal crash broken_home", "consent given"});
  CHECK(words(next.direct(2)) == Words{"health check", "settings fetch"});
}

namespace {
/**
 * An app with a crash dump directory, in which another run has left a dump.
 */
App withNativeCrashDump() {
  std::ofstream dump(std::string(DUMP_DIRECTORY) + "/crash.dmp", std::ios::binary);
  dump << "MDMP" << std::string(28, '\0') << "the memory of the crashed process";
  return App().with([](Countly &sdk) { sdk.setCrashDumpDirectory(DUMP_DIRECTORY); });
}

size_t nativeCrashDumps() { return native_crash::listDumpFiles(DUMP_DIRECTORY).size(); }
} // namespace

TEST_CASE("temp consent: a native crash dump waits for the decision") {
  Server server;
  Run run(server, withNativeCrashDump());
  CHECK(run.left() == NOTHING);
  CHECK(nativeCrashDumps() == 1);

  SUBCASE("a yes sends it") {
    run.sdk.giveConsentAll();
    CHECK(sorted(words(run.sent())) == Words{"begin", "consent given", "fatal native crash"});
    CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  }

  SUBCASE("a no deletes it unsent") {
    run.sdk.removeConsentAll();
    CHECK(words(run.sent()) == REFUSAL);
    CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
  }

  SUBCASE("a device ID change without merge deletes it unsent") {
    run.sdk.setDeviceID("bob", false);
    CHECK(nativeCrashDumps() == 0);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == ofUser("bob", {"begin", "consent given"}));
    CHECK(words(run.direct(2)) == ofUser("bob", {"health check", "settings fetch"}));
  }
  CHECK(nativeCrashDumps() == 0);
}

TEST_CASE("temp consent: a native crash dump does not go to the user who follows while it is sent") {
  Server server;
  Run run(server, withNativeCrashDump().withoutDirectRequests().with([](Countly &sdk) {
    sdk.setCrashFilterCallback([&sdk](CrashData &) {
      sdk.setDeviceID("bob", false);
      return false;
    });
  }));
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(run.left() == Words{"begin", "consent given", "end"});
  run.sdk.giveConsentAll();
  CHECK(run.left() == ofUser("bob", {"begin", "consent given"}));
}

#ifdef COUNTLY_USE_BREAKPAD
TEST_CASE("temp consent: the native crash handler stays off until the yes, while errors are recorded") {
  Server server;
  Run run(server, App().with([](Countly &sdk) {
    sdk.setCrashDumpDirectory(DUMP_DIRECTORY);
    sdk.enableCrashReporting();
  }));
  run.sdk.crash().recordException("broken_shop", "at shop.cpp:12", false, {});
  CHECK(run.left() == NOTHING);
  CHECK_FALSE(native_crash::isHandlerInstalled());

  SUBCASE("a yes turns it on") {
    run.sdk.giveConsentAll();
    CHECK(native_crash::isHandlerInstalled());
    CHECK(words(run.sent()) == Words{"begin", "crash broken_shop", "consent given"});
  }

  SUBCASE("a no leaves it off") {
    run.sdk.removeConsentAll();
    CHECK_FALSE(native_crash::isHandlerInstalled());
    CHECK(words(run.sent()) == REFUSAL);
  }
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}
#endif

// ---------------------------------------------------------------------------
// The queues, the health check and other instances
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: flushQueues empties what waits") {
  Server server;
  server.answerSettings({{"cr", true}});
  server.hold("settings fetch");
  Run run(server, App().withoutRequirement());
  run.sdk.RecordEvent("before", 1);
  letServerRequireConsent(run, server);
  recordVisit(run.sdk);
  run.sdk.RecordEvent("not_packed", 1);
  CHECK(run.sdk.checkRQSize() == 6);
  CHECK(run.sdk.checkEQSize() == 1);
  run.sdk.flushQueues();
  CHECK(run.sdk.checkRQSize() == 0);
  CHECK(run.sdk.checkEQSize() == 0);
  CHECK(words(run.sent()) == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});
}

TEST_CASE("temp consent: app key changes and queue calls reach what waits") {
  const std::string oldKey = COUNTLY_TEST_APP_KEY;
  const std::string newKey = "b3c2d1e0f9a8b7c6d5e4f3a2b1c0d9e8f7a6b5c4";
  Server server;
  Run run(server);
  run.sdk.RecordEvent("with_the_old_key", 1);
  run.sdk.changeAppKey(newKey);
  run.sdk.RecordEvent("with_the_new_key", 1);
  CHECK(run.left() == NOTHING);
  CHECK(run.sdk.checkRQSize() == 5);
  const Words underOldKey = {"begin", "events[with_the_old_key]", "end"};
  const Words underNewKey = {"begin", "events[with_the_new_key]", "consent given"};

  SUBCASE("a request keeps the app key it was recorded with") {
    run.sdk.giveConsentAll();
    const std::vector<Request> sent = run.sent();
    CHECK(words(sent) == underOldKey + underNewKey);
    CHECK(valuesOf(sent, "app_key") == Words{oldKey, oldKey, oldKey, newKey, newKey, newKey});
  }

  SUBCASE("replaceAllAppKeysInQueueWithCurrentAppKey gives them the new app key") {
    run.sdk.replaceAllAppKeysInQueueWithCurrentAppKey();
    run.sdk.giveConsentAll();
    const std::vector<Request> sent = run.sent();
    CHECK(words(sent) == underOldKey + underNewKey);
    CHECK(valuesOf(sent, "app_key") == Words{newKey, newKey, newKey, newKey, newKey, newKey});
  }

  SUBCASE("removeDifferentAppKeysFromQueue removes those with the old app key") {
    run.sdk.removeDifferentAppKeysFromQueue();
    CHECK(run.sdk.checkRQSize() == 2);
    run.sdk.giveConsentAll();
    CHECK(words(run.sent()) == underNewKey);
  }
  const std::vector<Request> direct = run.direct(2);
  CHECK(words(direct) == Words{"health check", "settings fetch"});
  CHECK(valuesOf(direct, "app_key") == Words{newKey, newKey});
}

TEST_CASE("temp consent: the health check counts no calls of the features before the decision") {
  Server server;
  Run run(server);
  run.sdk.RecordEvent("opened_shop", 1);
  run.sdk.RecordEvent("", 1);
  run.sdk.RecordEvent("invalid_count", 0);
  run.sdk.beginSession();
  run.sdk.views().openView("Shop");
  run.sdk.views().openView("");
  run.sdk.views().closeViewWithName("Unknown");
  run.sdk.crash().addBreadcrumb("opened the shop");
  run.sdk.crash().recordException("without_a_stack_trace", "", false, {});
  run.sdk.giveConsent({"events"});
  CHECK(run.left() == NOTHING);

  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "events[opened_shop, invalid_count, +Shop start]", "consent given"});
  // seven of the calls gave a warning, and the last one, the ignored consent call, belongs to no feature
  CHECK(healthCheckIn(run.direct(2)) == json({{"el", 0}, {"wl", 7}, {"sc", -1}, {"em", ""}, {"bom", 0}, {"cbom", 0}, {"fu", json::object()}, {"lc", {{"w402", 1}}}}));
  run.sdk.RecordEvent("after_the_yes", 1);
  CHECK(run.sdk.debugHealthCheck()->snapshot()["fu"] == json({{"events", {{"record", 1}}}}));
  CHECK(words(run.sent()) == Words{"events[after_the_yes]"});
}

TEST_CASE("temp consent: each instance has its own decision") {
  const char *const otherDatabase = "temp-consent-other.db";
  remove(otherDatabase);
  Server server;
  Server otherServer;
  {
    const App app = App().withSleepingLoop().withoutHealthCheck();
    Run run(server, app);
    Countly &other = Countly::createInstance("other");
    app.prepare(other, otherServer, otherDatabase);
    start(other);
    run.sdk.RecordEvent("of_the_first", 1);
    other.RecordEvent("of_the_other", 1);

    other.giveConsentAll();
    other.attemptToSendStoredRequests();
    CHECK(words(otherServer.takeQueued()) == Words{"begin", "consent given", "events[of_the_other]"});
    CHECK(words(otherServer.takeDirect(1)) == Words{"settings fetch"});
    CHECK(run.left() == NOTHING);
    CHECK(database() == inDatabase({deviceRow("user-1")}));

    run.sdk.removeConsentAll();
    CHECK(words(run.sent()) == REFUSAL);
    CHECK(words(run.direct(1)) == Words{"settings fetch"});
    CHECK(other.getConsent("events"));
  }
  remove(otherDatabase);
}

// ---------------------------------------------------------------------------
// Other threads
// ---------------------------------------------------------------------------

TEST_CASE("temp consent: a call that is interrupted by the end of its user leaves nothing") {
  /**
   * A call, the line of the log at which another thread interrupts it, and what it has recorded until then.
   */
  struct Call {
    std::string name;
    std::string line;
    std::function<void(Countly &)> make;
    Words recordedBefore;
  };
  const auto openAndClose = [](Countly &sdk, bool byName) {
    const std::string view = sdk.views().openView("Late");
    byName ? sdk.views().closeViewWithName("Late", {{"name", "reserved"}}) : sdk.views().closeViewWithID(view, {{"name", "reserved"}});
  };
  const std::vector<Call> calls = {
      {"an event", "The count of the event [late_event]", [](Countly &sdk) { sdk.RecordEvent("late_event", 0); }, NOTHING},
      {"an event that is just queued", "checkEQSize, Start", [](Countly &sdk) { sdk.RecordEvent("late_event", 1); }, {"events[late_event]"}},
      {"the start of a view", "openView, [name] is a reserved", [](Countly &sdk) { sdk.views().openView("Late", {{"name", "reserved"}}); }, NOTHING},
      {"the end of a view by its name", "closeViewWithName, [name] is a reserved", [&openAndClose](Countly &sdk) { openAndClose(sdk, true); }, {"events[+Late start]"}},
      {"the end of a view by its ID", "closeViewWithID, [name] is a reserved", [&openAndClose](Countly &sdk) { openAndClose(sdk, false); }, {"events[+Late start]"}},
      {"the end of all views",
       "stopAllViews, [name] is a reserved",
       [](Countly &sdk) {
         sdk.views().openView("Late");
         sdk.views().stopAllViews({{"name", "reserved"}});
       },
       {"events[+Late start]"}},
      {"an error", "The crash metric '_app_version' is missing", [](Countly &sdk) { sdk.crash().recordException("late_error", "at late.cpp:1", false, {{"_app_version", ""}}); }, NOTHING},
      {"a breadcrumb", "addBreadcrumb, value = [late breadcrumb]", [](Countly &sdk) { sdk.crash().addBreadcrumb("late breadcrumb"); }, NOTHING},
      {"user details", "flushEvents, moving the waiting events", [](Countly &sdk) { sdk.setUserDetails({{"name", "late"}}); }, {"user {\"name\":\"late\"}"}},
      {"custom user details", "flushEvents, moving the waiting events", [](Countly &sdk) { sdk.setCustomUserDetails({{"tier", "late"}}); }, {"user {\"custom\":{\"tier\":\"late\"}}"}},
      {"a modifier of user details", "flushEvents, moving the waiting events", [](Countly &sdk) { sdk.multiplyCustomUserDetail("late_score", 2); }, NOTHING},
      {"a location", "setLocation, It's required that both", [](Countly &sdk) { sdk.setLocation("LT", "", "", ""); }, NOTHING},
      {"a session update", "checkEQSize, Start", [](Countly &sdk) { sdk.updateSession(); }, NOTHING},
  };

  std::string user = "user-1";
  std::function<void(Countly &)> endOfUser;
  bool yesBefore = false;
  Words atTheEnd;
  SUBCASE("a no") {
    endOfUser = [](Countly &sdk) { sdk.removeConsentAll(); };
    atTheEnd = REFUSAL;
  }
  SUBCASE("a device ID change without merge") {
    endOfUser = [](Countly &sdk) { sdk.setDeviceID("bob", false); };
    user = "bob";
  }
  SUBCASE("a device ID change without merge after a yes") {
    endOfUser = [](Countly &sdk) { sdk.setDeviceID("bob", false); };
    user = "bob";
    yesBefore = true;
    atTheEnd = {"end"};
  }

  for (const Call &call : calls) {
    CAPTURE(call.name);
    Server server;
    Run run(server, App().withManualSessions().withoutDirectRequests());
    run.sdk.beginSession();
    CHECK(run.left() == NOTHING);
    if (yesBefore) {
      run.sdk.giveConsentAll();
      CHECK(words(run.sent()) == Words{"begin", "consent given"});
    }
    CHECK(listener.interrupt([&] { call.make(run.sdk); }, call.line, [&] { endOfUser(run.sdk); }));
    CHECK(words(run.sent()) == (yesBefore ? call.recordedBefore : NOTHING) + atTheEnd);
    if (!yesBefore) {
      CHECK(foundInFiles({"late", "Late"}) == NOTHING);
    }

    run.sdk.giveConsentAll();
    run.sdk.crash().recordException("after_the_yes", "at home.cpp:8", false, {});
    run.sdk.views().stopAllViews();
    const std::vector<Request> sent = run.sent();
    CHECK(sorted(words(sent)) == sorted(user == "user-1" ? Words{"consent given", "crash after_the_yes"} : ofUser(user, {"consent given", "crash after_the_yes"})));
    // a view that the call started is not the current one
    CHECK(std::none_of(sent.begin(), sent.end(), [](const Request &request) { return request.has("crash") && request.object("crash").contains("_cvid"); }));
  }
}

TEST_CASE("temp consent: a call that waits while its user ends leaves nothing") {
  const std::vector<std::pair<std::string, std::function<void(Countly &)>>> calls = {
      {"an event", [](Countly &sdk) { sdk.RecordEvent("late", 1); }},
      {"the start of a view", [](Countly &sdk) { sdk.views().openView("Late"); }},
      {"an error", [](Countly &sdk) { sdk.crash().recordException("late", "at late.cpp:1", false, {}); }},
      {"a breadcrumb", [](Countly &sdk) { sdk.crash().addBreadcrumb("late"); }},
      {"user details", [](Countly &sdk) { sdk.setUserDetails({{"name", "late"}}); }},
      {"custom user details", [](Countly &sdk) { sdk.setCustomUserDetails({{"tier", "late"}}); }},
      {"a modifier of user details", [](Countly &sdk) { sdk.multiplyCustomUserDetail("late", 2); }},
      {"a location", [](Countly &sdk) { sdk.setLocation("LT", "Vilnius", "", ""); }},
  };
  for (const std::pair<std::string, std::function<void(Countly &)>> &call : calls) {
    CAPTURE(call.first);
    Server server;
    Run run(server, App().withManualSessions().withoutDirectRequests());
    run.sdk.beginSession();
    // the line is written while the SDK deletes what it holds of the user, and lets no other thread record
    CHECK(listener.interrupt([&run] { run.sdk.setDeviceID("bob", false); }, "[StorageModuleMemory] RQClearAll, Start", [&run, &call] { call.second(run.sdk); }, std::chrono::milliseconds(100)));
    run.sdk.beginSession();
    run.sdk.giveConsentAll();
    run.sdk.crash().recordException("after_the_yes", "at home.cpp:8", false, {});
    run.sdk.views().stopAllViews();
    CHECK(run.left() == ofUser("bob", {"begin", "consent given", "crash after_the_yes"}));
  }
}

TEST_CASE("temp consent: an event that is recorded in the middle of a device ID change without merge stays with its user") {
  Server server;
  Run run(server);
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == Words{"begin", "consent given"});
  CHECK(words(run.direct(2)) == Words{"health check", "settings fetch"});

  // the events of the user are packed and the session has ended, but the device ID has not changed yet
  CHECK(listener.interrupt([&run] { run.sdk.setDeviceID("bob", false); }, "runConsentChange, removing consent", [&run] { run.sdk.RecordEvent("in_the_middle", 1); }));
  CHECK(words(run.sent()) == Words{"end", "events[in_the_middle]"});
  CHECK(run.left() == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == ofUser("bob", {"begin", "consent given"}));
  CHECK(words(run.direct(1)) == Words{"bob: settings fetch"});
}

TEST_CASE("temp consent: a device ID change in the middle of a decision comes after it") {
  Server server;
  Run run(server, App().withoutDirectRequests());
  CHECK(run.left() == NOTHING);
  const std::function<void()> changeUser = [&run] { run.sdk.setDeviceID("bob", false); };

  SUBCASE("a yes") {
    CHECK(listener.interrupt([&run] { run.sdk.giveConsentAll(); }, "queueConsentState, consent = [", changeUser));
    CHECK(words(run.sent()) == Words{"begin", "consent given", "end"});
  }

  SUBCASE("a no") {
    CHECK(listener.interrupt([&run] { run.sdk.removeConsentAll(); }, "queueConsentState, consent = [", changeUser));
    CHECK(words(run.sent()) == REFUSAL);
  }
  run.sdk.RecordEvent("opened_home", 1);
  CHECK(words(run.sent()) == NOTHING);
  run.sdk.giveConsentAll();
  CHECK(words(run.sent()) == ofUser("bob", {"begin", "events[opened_home]", "consent given"}));
}

TEST_CASE("temp consent: what another thread records while start() still runs waits too") {
  Server server;
  Run run(server, App().withoutDirectRequests(), [](Countly &sdk) {
    CHECK(listener.interrupt([&sdk] { start(sdk); }, "fetchConfigFromServer, SDK behavior settings updates are disabled",
                             [&sdk] {
                               sdk.RecordEvent("early", 1);
                               sdk.views().openView("Early");
                             }));
  });
  CHECK(run.left() == NOTHING);
  CHECK(database() == inDatabase({deviceRow("user-1")}));
  run.sdk.giveConsentAll();
  CHECK(run.left() == Words{"begin", "events[early, +Early]", "consent given"});
}

TEST_CASE("temp consent: a decision that comes while start() still runs counts") {
  bool given = false;
  SUBCASE("a yes") { given = true; }
  SUBCASE("a no") {}
  Server server;
  Run run(server, App().withRemoteConfig().with([](Countly &sdk) { sdk.disableSDKBehaviorSettingsUpdates(); }),
          [given](Countly &sdk) { CHECK(listener.interrupt([&sdk] { start(sdk); }, "_startTimer, SDK behavior settings updates are disabled", [&sdk, given] { given ? sdk.giveConsentAll() : sdk.removeConsentAll(); })); });
  CHECK(run.sdk.getConsent("events") == given);
  run.sdk.RecordEvent("after_the_decision", 1);
  CHECK(sorted(words(run.sent())) == (given ? Words{"begin", "consent given", "events[after_the_decision]"} : REFUSAL));
  CHECK(words(run.direct(given ? 2 : 1)) == (given ? Words{"health check", "remote config"} : Words{"health check"}));
  CHECK(run.left() == NOTHING);
}

TEST_CASE("temp consent: while another thread records and the update loop packs, a no leaves nothing") {
  const int users = 25;
  App app = App().with([](Countly &sdk) { sdk.setEventsToRQThreshold(3); });
  SUBCASE("in the sessions of the SDK") {}
  SUBCASE("in the sessions of the app") { app = app.withManualSessions(); }
  Server server;
  Run run(server, app);
  CHECK(run.left() == NOTHING);
  listener.freeLoop();
  std::atomic<bool> recording{true};
  std::thread recorder([&run, &recording] {
    while (recording) {
      run.sdk.beginSession();
      run.sdk.RecordEvent("tap", 1);
      const std::string view = run.sdk.views().openView("Shop");
      run.sdk.setLocation("TR", "Izmir", "", "");
      run.sdk.crash().recordException("broken_shop", "at shop.cpp:12", false, {});
      run.sdk.setUserDetails({{"name", "Ada"}});
      run.sdk.views().closeViewWithID(view);
      run.sdk.updateSession();
      run.sdk.endSession();
    }
  });

  Words refusals;
  bool recorded = true;
  for (int number = 1; recorded && number <= users; number++) {
    recorded = waitUntil([&run] { return run.sdk.checkRQSize() > 5; });
    run.sdk.removeConsentAll();
    refusals = refusals + (number == 1 ? REFUSAL : ofUser("user-" + std::to_string(number), REFUSAL));
    run.sdk.setDeviceID("user-" + std::to_string(number + 1), false);
  }
  recording = false;
  recorder.join();
  CHECK(recorded);
  run.stop();
  CHECK(words(run.sent()) == refusals);
  for (const Request &request : server.takeDirect(0)) {
    CHECK((describeContent(request) == "settings fetch" || describeContent(request) == "health check"));
  }
  // the last one has not decided
  CHECK(server.firstOf("user-" + std::to_string(users + 1)) == "no request");
}
