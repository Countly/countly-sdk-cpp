#include "countly/remote_config_module.hpp"
#include "countly/consent_module.hpp"

#include <algorithm>
#include <deque>
#include <exception>
#include <iterator>
#include <system_error>
#include <thread>
#include <utility>

namespace cly {
namespace {
const char *const INPUT_ENDPOINT = "/i";
const char *const OUTPUT_ENDPOINT = "/o/sdk";
const char *const NO_CONSENT = "The 'remote-config' consent is not given.";
const char *const UNEXPECTED_ANSWER = "The answer of the server is not the expected one.";

/**
 * Number of threads that send remote config requests across the whole process. shutdownNetworking() refuses while this is
 * non-zero: such a thread can outlive the instance that started it, and releasing libcurl underneath one would crash it.
 */
std::atomic<int> working_threads(0);

/**
 * The JSON text of the value. Bytes that are not valid UTF-8 are replaced instead of throwing out of a call of the app.
 */
std::string toText(const nlohmann::json &value) { return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace); }

/**
 * The text in a field of a JSON object, empty when there is none.
 */
std::string textIn(const nlohmann::json &object, const char *field) {
  if (!object.is_object()) {
    return std::string();
  }
  const nlohmann::json::const_iterator found = object.find(field);
  return found != object.end() && found->is_string() ? found->get<std::string>() : std::string();
}

/**
 * Whether the server answered. An HTTP client of the app may leave out the status code.
 */
bool isAnswered(const HTTPResponse &response) { return response.status_code != 0 || !response.body.empty() || !response.data.empty(); }

/**
 * Tells the app that the server refused a request, with the reason the server gave.
 */
std::string refusalText(const HTTPResponse &response) {
  std::string reason = textIn(response.data, "result");
  if (reason.empty()) {
    reason = textIn(nlohmann::json::parse(response.body, nullptr, false), "result");
  }
  return "The server refused the request" + (response.status_code == 0 ? std::string() : " with the status code " + std::to_string(response.status_code)) + (reason.empty() ? "." : ": " + reason);
}

/**
 * A log line of a method of this module.
 */
std::string logLine(const char *caller, const std::string &text) { return std::string("[Countly] [RemoteConfigModule] ") + caller + ", " + text; }
} // namespace

/**
 * What the calls of the app and the thread that sends the requests share.
 *
 * The thread is detached and holds a reference to this, because destroying an instance must not wait for an HTTP round
 * trip: nothing the thread touches can be freed while it runs, and it has no pointer to the instance.
 */
struct RemoteConfigModule::State {
  /**
   * A request that is sent right away, not through the request queue.
   */
  struct Request {
    std::string endpoint = OUTPUT_ENDPOINT;
    std::map<std::string, std::string> data;
    // Why it must not be sent, empty when it may
    std::string problem;
    // Whether it downloads values, and then whether it asks for all of them
    bool download = false;
    bool full = false;
    // Whether the SDK started it by itself. A user change starts another one, so it is not sent for the next user.
    bool automatic = false;
    // Whether it records something for the user, so that it must not be sent for the next one
    bool recording = false;
    // The user it was asked for
    unsigned long long user = 0;
    // Uses the answer to a request that is no download, and returns why it is not the expected one, empty when it is. Both mutexes are held.
    std::function<std::string(State &, const nlohmann::json &)> use;
  };

  /**
   * What the app gave with its calls. Kept apart from the requests, so that close() can destroy it while the instance
   * still exists, and behind pointers, so that nothing of the app runs when it is moved under a mutex.
   */
  struct Callbacks {
    std::vector<std::shared_ptr<const RCDownloadCallback>> downloads;
    std::shared_ptr<const RCVariantCallback> testing;
  };

  State(std::shared_ptr<CountlyConfiguration> config, std::shared_ptr<LoggerModule> log, std::shared_ptr<ConsentModule> consent_state, std::shared_ptr<std::mutex> instance)
      : configuration(std::move(config)), logger(std::move(log)), consent(std::move(consent_state)), instance_mutex(std::move(instance)) {}

  const std::shared_ptr<CountlyConfiguration> configuration;
  const std::shared_ptr<LoggerModule> logger;
  const std::shared_ptr<ConsentModule> consent;
  // The mutex of the instance, which guards the device ID, the app key and the request queue. Taken before 'mutex'.
  const std::shared_ptr<std::mutex> instance_mutex;
  std::atomic<bool> automatic{false};

  // Set once, by start()
  std::shared_ptr<RequestModule> requests;
  std::shared_ptr<RequestBuilder> builder;
  std::shared_ptr<StorageModuleBase> storage;
  // ConfigurationModule calls the instance from its timer, so the thread must never be its last owner: the thread locks
  // this only with the instance mutex and before close(), while the instance keeps the module.
  std::weak_ptr<ConfigurationProvider> settings;

  // Guards everything below. Never held while something is logged or stored, or while the app is called.
  std::mutex mutex;
  // The values change only while the instance mutex is held too, so the storage gets every change in order
  std::map<std::string, RCData> values;
  bool unsaved = false;
  // Goes up with every change of the device ID or the app key
  unsigned long long user = 0;
  std::map<std::string, std::vector<std::string>> variants;
  std::map<std::string, ExperimentInformation> experiments;
  std::map<unsigned long long, std::shared_ptr<const RCDownloadCallback>> registered;
  unsigned long long last_registered = 0;
  std::deque<std::pair<Request, Callbacks>> waiting;
  // Whether a thread sends the waiting requests, and its number. A thread with an earlier number ends on its own.
  bool working = false;
  unsigned long long worker = 0;
  // The callbacks of the requests that are on their way, by the number of the thread
  std::map<unsigned long long, Callbacks> sending;
  bool closed = false;
  std::thread::id calling_thread;

  // Held while the app is called: its callbacks never run at the same time, and waitForCallback() can wait for them
  std::mutex calling;

  /**
   * Lets the request follow the waiting ones, and starts a thread when none runs.
   */
  static void add(const std::shared_ptr<State> &state, Request request, Callbacks callbacks) {
    bool stopped = false;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      stopped = state->closed;
      if (!stopped) {
        state->addLocked(std::move(request), std::move(callbacks));
      }
    }
    if (stopped) {
      state->logger->log(LogLevel::DEBUG, logLine("add", "The SDK is stopped, nothing is sent."));
      return;
    }
    startThread(state);
  }

  /**
   * See add(). A download joins one that waits for the same values, whose answer then serves both, so that calls do not
   * pile up while the server does not answer. The caller holds 'mutex'.
   */
  void addLocked(Request request, Callbacks callbacks) {
    request.user = user;
    const std::deque<std::pair<Request, Callbacks>>::iterator same =
        std::find_if(waiting.begin(), waiting.end(), [&request](const std::pair<Request, Callbacks> &earlier) { return request.download && earlier.first.download && earlier.first.problem == request.problem && earlier.first.data == request.data; });
    if (same == waiting.end()) {
      waiting.emplace_back(std::move(request), std::move(callbacks));
      return;
    }
    same->first.automatic = same->first.automatic && request.automatic;
    same->first.user = user;
    std::move(callbacks.downloads.begin(), callbacks.downloads.end(), std::back_inserter(same->second.downloads));
  }

  /**
   * Sends a request for testing A/B tests.
   */
  static void ask(const std::shared_ptr<State> &state, Request request, const RCVariantCallback &callback) {
    Callbacks callbacks;
    if (callback) {
      callbacks.testing = std::make_shared<const RCVariantCallback>(callback);
    }
    add(state, std::move(request), std::move(callbacks));
  }

  /**
   * Starts the thread that sends the waiting requests, unless one runs or none waits.
   */
  static void startThread(const std::shared_ptr<State> &state) {
    unsigned long long number = 0;
    {
      std::lock_guard<std::mutex> lock(state->mutex);
      if (state->working || state->waiting.empty()) {
        return;
      }
      state->working = true;
      number = state->worker;
    }
    working_threads.fetch_add(1);
    try {
      // Detached on purpose: nothing may wait for an HTTP round trip, least of all ~Countly
      std::thread(work, state, number).detach();
    } catch (const std::system_error &e) {
      working_threads.fetch_sub(1);
      {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->working = false;
      }
      state->logger->log(LogLevel::ERROR, logLine("startThread", std::string("The thread could not be created, so the request waits for the next one: ") + e.what()));
    }
  }

  /**
   * Body of the thread, which keeps a reference to the state until it ends: sends the waiting requests one after another
   * and ends when none is left.
   */
  static void work(const std::shared_ptr<State> &state, unsigned long long number) {
    struct Guard {
      ~Guard() { working_threads.fetch_sub(1); }
    } guard;

    Request request;
    while (state->takeNext(number, request)) {
      std::map<std::string, RCData> downloaded;
      RequestResult result = RequestResult::OTHER_ERROR;
      std::string error = request.problem;
      if (error.empty()) {
        try {
          error = state->send(request, result, downloaded);
        } catch (const std::exception &e) {
          result = RequestResult::OTHER_ERROR;
          error = std::string("The request failed: ") + e.what();
        } catch (...) {
          result = RequestResult::OTHER_ERROR;
          error = "The request failed.";
        }
      }
      if (result != RequestResult::SUCCESS) {
        state->logger->log(LogLevel::DEBUG, logLine("work", "The request [" + request.data["method"] + "] was not successful, what is stored stays. " + error));
      }
      state->tell(number, request, result, error, downloaded);
    }
  }

  /**
   * Moves the next waiting request into the given one, and its callbacks to the ones that are on their way. Returns false
   * when the thread with this number has nothing to do any more.
   */
  bool takeNext(unsigned long long number, Request &request) {
    std::lock_guard<std::mutex> lock(mutex);
    if (closed || worker != number) {
      return false;
    }
    if (waiting.empty()) {
      working = false;
      return false;
    }
    request = std::move(waiting.front().first);
    sending[number] = std::move(waiting.front().second);
    waiting.pop_front();
    return true;
  }

  /**
   * Returns why the consent or the server's settings do not let a request out now, empty when they do.
   *
   * @param recording: whether the request records something for the user, which needs tracking
   */
  std::string whyNothingGoesOut(bool recording) const {
    if (!consent->mayWork(consent::REMOTE_CONFIG)) {
      return NO_CONSENT;
    }
    const std::shared_ptr<ConfigurationProvider> provider = settings.lock();
    if (!provider || !provider->isNetworkingEnabled()) {
      return "The SDK behavior settings of the server turned networking off.";
    }
    return recording && !provider->isTrackingEnabled() ? "The SDK behavior settings of the server turned tracking off." : "";
  }

  /**
   * Sends the request and uses its answer.
   *
   * @param result: receives how it ended
   * @param downloaded: receives the values of a download
   * @return why it was not successful, empty when it was
   */
  std::string send(const Request &request, RequestResult &result, std::map<std::string, RCData> &downloaded) {
    unsigned long long sent_for = 0;
    std::string body;
    {
      // checked again, because the user, the consent and the settings can have changed while the request waited
      std::lock_guard<std::mutex> instance(*instance_mutex);
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (closed || ((request.automatic || request.recording) && request.user != user)) {
          return "The device ID or the app key changed before the request was sent.";
        }
        sent_for = user;
      }
      const std::string problem = whyNothingGoesOut(request.recording);
      if (!problem.empty()) {
        return problem;
      }
      std::map<std::string, std::string> data = request.data;
      if (!consent->mayWork(consent::METRICS)) {
        data.erase("metrics");
      }
      if (!whyNothingGoesOut(true).empty()) {
        data.erase("oi");
      }
      body = builder->buildRequest(data);
    }

    const HTTPResponse response = requests->sendImmediate(request.endpoint, body);

    std::lock_guard<std::mutex> instance(*instance_mutex);
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (closed || user != sent_for) {
        return "The device ID or the app key changed before the answer arrived, so it is not used.";
      }
      if (!response.success && !isAnswered(response)) {
        result = RequestResult::NETWORK_ISSUE;
        return "The server could not be reached.";
      }
      if (!response.success) {
        return refusalText(response);
      }
      const std::string problem = request.download ? useValues(response.data, request.full, downloaded) : request.use(*this, response.data);
      if (!problem.empty()) {
        return problem;
      }
    }
    save();
    result = RequestResult::SUCCESS;
    return std::string();
  }

  /**
   * Tells the app how a request ended: for a download first the registered callbacks, then the ones of its calls. They are
   * destroyed here too when nothing else holds them, so that waitForCallback() also waits for that.
   */
  void tell(unsigned long long number, const Request &request, RequestResult result, const std::string &error, const std::map<std::string, RCData> &downloaded) {
    std::lock_guard<std::mutex> call(calling);
    {
      Callbacks own;
      std::map<unsigned long long, std::shared_ptr<const RCDownloadCallback>> all;
      {
        std::lock_guard<std::mutex> lock(mutex);
        calling_thread = std::this_thread::get_id();
        own = std::move(sending[number]);
        sending.erase(number);
        if (request.download) {
          all = registered;
        }
      }
      for (const std::pair<const unsigned long long, std::shared_ptr<const RCDownloadCallback>> &callback : all) {
        if (isRegistered(callback.first)) {
          callApp([&] { (*callback.second)(result, error, request.full, downloaded); });
        }
      }
      for (const std::shared_ptr<const RCDownloadCallback> &callback : own.downloads) {
        callApp([&] { (*callback)(result, error, request.full, downloaded); });
      }
      if (own.testing) {
        callApp([&] { (*own.testing)(result, error); });
      }
    }
    std::lock_guard<std::mutex> lock(mutex);
    calling_thread = std::thread::id();
  }

  /**
   * Whether the callback was not removed since the download ended.
   */
  bool isRegistered(unsigned long long id) {
    std::lock_guard<std::mutex> lock(mutex);
    return registered.count(id) > 0;
  }

  /**
   * Calls the app, unless the SDK stopped. An exception of the callback ends here: on this thread it would end the app.
   */
  void callApp(const std::function<void()> &call) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (closed) {
        return;
      }
    }
    try {
      call();
    } catch (...) {
      logger->log(LogLevel::ERROR, logLine("callApp", "A callback of the app threw an exception, it is ignored."));
    }
  }

  /**
   * Stores the values of a download and copies them to 'downloaded'. The caller holds both mutexes.
   */
  std::string useValues(const nlohmann::json &answer, bool full, std::map<std::string, RCData> &downloaded) {
    if (!answer.is_object()) {
      return UNEXPECTED_ANSWER;
    }
    for (nlohmann::json::const_iterator value = answer.begin(); value != answer.end(); ++value) {
      downloaded[value.key()].value = value.value();
    }
    if (full) {
      values = downloaded;
    } else {
      for (const std::pair<const std::string, RCData> &value : downloaded) {
        values[value.first] = value.second;
      }
    }
    unsaved = true;
    return std::string();
  }

  /**
   * Deletes the values, or marks them with value caching, because they are not the ones of the user any more. The caller
   * holds both mutexes and calls save() after.
   */
  void forgetValues() {
    unsaved = unsaved || !values.empty();
    if (!configuration->remoteConfigValueCaching) {
      values.clear();
    }
    for (std::pair<const std::string, RCData> &value : values) {
      value.second.isCurrentUsersData = false;
    }
  }

  /**
   * Forgets what belongs to the previous user or app: the values, and the information about the A/B tests, which names the
   * variant of the user. The caller holds both mutexes and calls save() after.
   */
  void changeUser() {
    user++;
    forgetValues();
    variants.clear();
    experiments.clear();
  }

  /**
   * Stores the values when they changed, together with the app key and the device ID they are for. The caller holds the
   * instance mutex, but not 'mutex', because the storage logs.
   */
  void save() {
    std::string text;
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!unsaved) {
        return;
      }
      unsaved = false;
      if (!values.empty()) {
        nlohmann::json entries = nlohmann::json::object();
        for (const std::pair<const std::string, RCData> &value : values) {
          entries[value.first]["v"] = value.second.value;
          entries[value.first]["c"] = value.second.isCurrentUsersData ? 1 : 0;
        }
        text = toText({{"app_key", configuration->appKey}, {"device_id", configuration->deviceId}, {"values", entries}});
      }
    }
    storage->storeRemoteConfigValues(text);
  }

  /**
   * Reads the values of an earlier run. Those of another user or app are treated like after such a change. The caller
   * holds the instance mutex.
   */
  void load() {
    const std::string text = storage->getRemoteConfigValues();
    if (text.empty()) {
      return;
    }
    const nlohmann::json stored = nlohmann::json::parse(text, nullptr, false);
    const bool readable = stored.is_object() && stored.contains("values") && stored["values"].is_object();
    if (!readable) {
      logger->log(LogLevel::ERROR, logLine("load", "The stored values can't be read, so they are deleted."));
      logger->recordLogCode("e503");
    }
    {
      std::lock_guard<std::mutex> lock(mutex);
      unsaved = !readable;
      if (readable) {
        const nlohmann::json &entries = stored["values"];
        for (nlohmann::json::const_iterator entry = entries.begin(); entry != entries.end(); ++entry) {
          if (entry.value().is_object() && entry.value().contains("v")) {
            values[entry.key()].value = entry.value()["v"];
            values[entry.key()].isCurrentUsersData = entry.value().value("c", nlohmann::json(1)) != 0;
          }
        }
        if (textIn(stored, "app_key") != configuration->appKey || textIn(stored, "device_id") != configuration->deviceId) {
          forgetValues();
        }
      }
    }
    save();
  }
};

RemoteConfigModule::RemoteConfigModule(cly::CountlyDelegates *cly, std::shared_ptr<CountlyConfiguration> config, std::shared_ptr<LoggerModule> logger, std::shared_ptr<ConsentModule> consent, std::shared_ptr<std::mutex> mutex)
    : state(std::make_shared<State>(std::move(config), std::move(logger), std::move(consent), std::move(mutex))), delegates(cly) {}

RemoteConfigModule::~RemoteConfigModule() {}

int RemoteConfigModule::workingThreads() { return working_threads.load(); }

void RemoteConfigModule::start(std::shared_ptr<RequestModule> requestModule, std::shared_ptr<RequestBuilder> requestBuilder, std::shared_ptr<StorageModuleBase> storageModule, std::weak_ptr<ConfigurationProvider> provider) {
  state->requests = std::move(requestModule);
  state->builder = std::move(requestBuilder);
  state->storage = std::move(storageModule);
  state->settings = std::move(provider);
  state->load();
  started = true;
}

void RemoteConfigModule::enableAutomaticDownloads() { state->automatic = true; }

void RemoteConfigModule::downloadAutomatically() {
  if (!state->automatic || !state->consent->mayWork(consent::REMOTE_CONFIG)) {
    return;
  }
  State::Request request;
  request.download = true;
  request.full = true;
  request.automatic = true;
  request.problem = whyNothingIsSent("downloadAutomatically", false);
  request.data = downloadParameters();
  State::add(state, std::move(request), State::Callbacks());
}

void RemoteConfigModule::forgetUser() {
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->changeUser();
  }
  state->save();
}

void RemoteConfigModule::forgetApp() {
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->changeUser();
    state->worker++;
    state->working = false;
  }
  state->save();
  State::startThread(state);
}

void RemoteConfigModule::close() {
  // declared first, so that what the callbacks of the app hold is destroyed after the mutexes are released
  std::deque<std::pair<State::Request, State::Callbacks>> waiting;
  std::map<unsigned long long, State::Callbacks> sending;
  std::map<unsigned long long, std::shared_ptr<const RCDownloadCallback>> registered;
  std::lock_guard<std::mutex> instance(*state->instance_mutex);
  std::lock_guard<std::mutex> lock(state->mutex);
  state->closed = true;
  state->waiting.swap(waiting);
  state->sending.swap(sending);
  state->registered.swap(registered);
}

void RemoteConfigModule::waitForCallback() {
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (state->calling_thread == std::this_thread::get_id()) {
      return;
    }
  }
  std::lock_guard<std::mutex> call(state->calling);
}

bool RemoteConfigModule::isStarted(const char *caller) {
  if (!started) {
    state->logger->log(LogLevel::WARNING, logLine(caller, "SDK is not initialized."));
    state->logger->recordLogCode("w101");
  }
  return started;
}

std::string RemoteConfigModule::whyNothingIsSent(const char *caller, bool recording) {
  if (!isStarted(caller)) {
    return "The SDK is not started.";
  }
  const std::string problem = state->whyNothingGoesOut(recording);
  if (!problem.empty()) {
    state->logger->log(LogLevel::DEBUG, logLine(caller, problem + " Nothing is sent."));
  }
  return problem;
}

std::vector<std::string> RemoteConfigModule::validKeys(const char *caller, const std::vector<std::string> &keys) {
  std::vector<std::string> valid;
  for (const std::string &key : keys) {
    if (key.empty()) {
      state->logger->log(LogLevel::WARNING, logLine(caller, "An empty key is ignored."));
      state->logger->recordLogCode("w700");
    } else {
      valid.push_back(key);
    }
  }
  return valid;
}

std::map<std::string, std::string> RemoteConfigModule::downloadParameters() {
  std::map<std::string, std::string> parameters = {{"method", "rc"}, {"metrics", toText(delegates->DeviceMetrics())}};
  if (state->configuration->enrollABOnRCDownload) {
    parameters["oi"] = "1";
  }
  return parameters;
}

void RemoteConfigModule::download(const char *caller, const char *keysParameter, const std::vector<std::string> &keys, const RCDownloadCallback &callback) {
  state->logger->log(LogLevel::INFO, logLine(caller, "Downloading values, keys = " + toText(keys)));
  State::Request request;
  request.download = true;
  request.problem = whyNothingIsSent(caller, false);
  request.data = downloadParameters();
  const std::vector<std::string> valid = validKeys(caller, keys);
  request.full = valid.empty();
  if (!request.full) {
    request.data[keysParameter] = toText(valid);
  }
  State::Callbacks callbacks;
  if (callback) {
    callbacks.downloads.push_back(std::make_shared<const RCDownloadCallback>(callback));
  }
  State::add(state, std::move(request), std::move(callbacks));
}

void RemoteConfigModule::downloadAllKeys(const RCDownloadCallback &callback) { download("downloadAllKeys", nullptr, {}, callback); }

void RemoteConfigModule::downloadSpecificKeys(const std::vector<std::string> &keysToInclude, const RCDownloadCallback &callback) { download("downloadSpecificKeys", "keys", keysToInclude, callback); }

void RemoteConfigModule::downloadOmittingKeys(const std::vector<std::string> &keysToOmit, const RCDownloadCallback &callback) { download("downloadOmittingKeys", "omit_keys", keysToOmit, callback); }

std::map<std::string, RCData> RemoteConfigModule::getValues() {
  if (!isStarted("getValues")) {
    return {};
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->values;
}

RCData RemoteConfigModule::getValue(const std::string &key) {
  if (!isStarted("getValue")) {
    return RCData();
  }
  std::lock_guard<std::mutex> lock(state->mutex);
  const std::map<std::string, RCData>::const_iterator value = state->values.find(key);
  return value == state->values.end() ? RCData() : value->second;
}

void RemoteConfigModule::clearAll() {
  if (LoggerModule::isInsideCallback() || !isStarted("clearAll")) {
    return;
  }
  state->logger->log(LogLevel::INFO, logLine("clearAll", "Deleting all stored values."));
  std::lock_guard<std::mutex> instance(*state->instance_mutex);
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->unsaved = state->unsaved || !state->values.empty();
    state->values.clear();
  }
  state->save();
}

unsigned long long RemoteConfigModule::registerDownloadCallback(RCDownloadCallback callback) {
  state->logger->log(LogLevel::INFO, logLine("registerDownloadCallback", "Registering a callback."));
  if (!callback) {
    state->logger->log(LogLevel::WARNING, logLine("registerDownloadCallback", "The callback is empty, the call is ignored."));
    state->logger->recordLogCode("w700");
    return 0;
  }
  // declared before the lock, so that what the callback holds is destroyed after it when the SDK is stopped
  const std::shared_ptr<const RCDownloadCallback> registered = std::make_shared<const RCDownloadCallback>(std::move(callback));
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    if (!state->closed) {
      state->registered[++state->last_registered] = registered;
      return state->last_registered;
    }
  }
  state->logger->log(LogLevel::DEBUG, logLine("registerDownloadCallback", "The SDK is stopped, the call is ignored."));
  return 0;
}

void RemoteConfigModule::removeDownloadCallback(unsigned long long id) {
  state->logger->log(LogLevel::INFO, logLine("removeDownloadCallback", "Removing the callback with the number " + std::to_string(id) + "."));
  // declared before the lock, so that what the callback holds is destroyed after it
  std::shared_ptr<const RCDownloadCallback> removed;
  std::lock_guard<std::mutex> lock(state->mutex);
  const std::map<unsigned long long, std::shared_ptr<const RCDownloadCallback>>::iterator callback = state->registered.find(id);
  if (callback != state->registered.end()) {
    removed.swap(callback->second);
    state->registered.erase(callback);
  }
}

std::map<std::string, RCData> RemoteConfigModule::getAllValuesAndEnroll() {
  const std::map<std::string, RCData> values = getValues();
  std::vector<std::string> keys;
  keys.reserve(values.size());
  for (const std::pair<const std::string, RCData> &value : values) {
    keys.push_back(value.first);
  }
  if (!keys.empty()) {
    enrollIntoABTestsForKeys(keys);
  }
  return values;
}

RCData RemoteConfigModule::getValueAndEnroll(const std::string &key) {
  const RCData value = getValue(key);
  if (!value.value.is_null()) {
    enrollIntoABTestsForKeys({key});
  }
  return value;
}

void RemoteConfigModule::queueRequest(const char *caller, const std::map<std::string, std::string> &data, const std::string &endpoint) {
  // the consent is checked with the mutex held, so that a user change in between can't record the request for the next user
  std::lock_guard<std::mutex> instance(*state->instance_mutex);
  if (!state->consent->mayWork(consent::REMOTE_CONFIG)) {
    state->logger->log(LogLevel::DEBUG, logLine(caller, std::string(NO_CONSENT) + " The call is ignored."));
    return;
  }
  state->requests->addRequestToQueue(data, endpoint);
}

void RemoteConfigModule::enrollIntoABTestsForKeys(const std::vector<std::string> &keys) {
  if (LoggerModule::isInsideCallback() || !isStarted("enrollIntoABTestsForKeys")) {
    return;
  }
  state->logger->log(LogLevel::INFO, logLine("enrollIntoABTestsForKeys", "Enrolling the user, keys = " + toText(keys)));
  const std::vector<std::string> valid = validKeys("enrollIntoABTestsForKeys", keys);
  if (valid.empty()) {
    state->logger->log(LogLevel::WARNING, logLine("enrollIntoABTestsForKeys", "There is no valid key, the call is ignored."));
    state->logger->recordLogCode("w700");
    return;
  }
  queueRequest("enrollIntoABTestsForKeys", {{"method", "ab"}, {"keys", toText(valid)}}, OUTPUT_ENDPOINT);
}

void RemoteConfigModule::exitABTestsForKeys(const std::vector<std::string> &keys) {
  if (LoggerModule::isInsideCallback() || !isStarted("exitABTestsForKeys")) {
    return;
  }
  state->logger->log(LogLevel::INFO, logLine("exitABTestsForKeys", "Removing the user, keys = " + toText(keys)));
  std::map<std::string, std::string> data = {{"method", "ab_opt_out"}};
  if (!keys.empty()) {
    const std::vector<std::string> valid = validKeys("exitABTestsForKeys", keys);
    if (valid.empty()) {
      // without keys, the server would remove the user from all A/B tests
      state->logger->log(LogLevel::WARNING, logLine("exitABTestsForKeys", "None of the given keys is valid, the call is ignored."));
      state->logger->recordLogCode("w700");
      return;
    }
    data["keys"] = toText(valid);
  }
  queueRequest("exitABTestsForKeys", data, INPUT_ENDPOINT);
}

void RemoteConfigModule::testingDownloadVariantInformation(const RCVariantCallback &callback) {
  state->logger->log(LogLevel::INFO, logLine("testingDownloadVariantInformation", "Downloading the variants."));
  State::Request request;
  request.data = {{"method", "ab_fetch_variants"}};
  request.problem = whyNothingIsSent("testingDownloadVariantInformation", false);
  request.use = [](State &shared, const nlohmann::json &answer) -> std::string {
    if (!answer.is_object()) {
      return UNEXPECTED_ANSWER;
    }
    shared.variants.clear();
    for (nlohmann::json::const_iterator test = answer.begin(); test != answer.end(); ++test) {
      for (const nlohmann::json &variant : test.value()) {
        const std::string name = textIn(variant, "name");
        if (!name.empty()) {
          shared.variants[test.key()].push_back(name);
        }
      }
    }
    return std::string();
  };
  State::ask(state, std::move(request), callback);
}

void RemoteConfigModule::testingDownloadExperimentInformation(const RCVariantCallback &callback) {
  state->logger->log(LogLevel::INFO, logLine("testingDownloadExperimentInformation", "Downloading the A/B tests."));
  State::Request request;
  request.data = {{"method", "ab_fetch_experiments"}};
  request.problem = whyNothingIsSent("testingDownloadExperimentInformation", false);
  request.use = [](State &shared, const nlohmann::json &answer) -> std::string {
    if (!answer.is_array()) {
      return UNEXPECTED_ANSWER;
    }
    shared.experiments.clear();
    for (const nlohmann::json &test : answer) {
      ExperimentInformation experiment;
      experiment.experimentID = textIn(test, "id");
      experiment.experimentName = textIn(test, "name");
      experiment.experimentDescription = textIn(test, "description");
      experiment.currentVariant = textIn(test, "currentVariant");
      if (experiment.experimentID.empty()) {
        continue;
      }
      if (test.contains("variants") && test["variants"].is_object()) {
        for (nlohmann::json::const_iterator variant = test["variants"].begin(); variant != test["variants"].end(); ++variant) {
          std::map<std::string, nlohmann::json> &values = experiment.variants[variant.key()];
          if (variant.value().is_object()) {
            values = variant.value().get<std::map<std::string, nlohmann::json>>();
          }
        }
      }
      shared.experiments[experiment.experimentID] = experiment;
    }
    return std::string();
  };
  State::ask(state, std::move(request), callback);
}

void RemoteConfigModule::testingEnrollIntoVariant(const std::string &keyName, const std::string &variantName, const RCVariantCallback &callback) {
  state->logger->log(LogLevel::INFO, logLine("testingEnrollIntoVariant", "Enrolling the user, key = [" + keyName + "], variant = [" + variantName + "]"));
  State::Request request;
  request.endpoint = INPUT_ENDPOINT;
  request.data = {{"method", "ab_enroll_variant"}, {"key", keyName}, {"variant", variantName}};
  request.recording = true;
  request.problem = whyNothingIsSent("testingEnrollIntoVariant", true);
  if (request.problem.empty() && (keyName.empty() || variantName.empty())) {
    request.problem = "The key name and the variant name can't be empty.";
    state->logger->log(LogLevel::WARNING, logLine("testingEnrollIntoVariant", request.problem + " The call is ignored."));
    state->logger->recordLogCode("w700");
  }
  State::Request download;
  download.download = true;
  download.full = true;
  download.automatic = true;
  download.data = downloadParameters();
  request.use = [download](State &shared, const nlohmann::json &answer) -> std::string {
    const std::string result = textIn(answer, "result");
    if (result != "Success") {
      return result.empty() ? UNEXPECTED_ANSWER : result;
    }
    shared.forgetValues();
    if (shared.automatic) {
      shared.addLocked(download, State::Callbacks());
    }
    return std::string();
  };
  State::ask(state, std::move(request), callback);
}

std::map<std::string, std::vector<std::string>> RemoteConfigModule::testingGetAllVariants() {
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->variants;
}

std::vector<std::string> RemoteConfigModule::testingGetVariantsForKey(const std::string &key) {
  std::lock_guard<std::mutex> lock(state->mutex);
  const std::map<std::string, std::vector<std::string>>::const_iterator found = state->variants.find(key);
  return found == state->variants.end() ? std::vector<std::string>() : found->second;
}

std::map<std::string, ExperimentInformation> RemoteConfigModule::testingGetAllExperimentInfo() {
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->experiments;
}
} // namespace cly
