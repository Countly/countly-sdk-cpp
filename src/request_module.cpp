#include "countly/request_module.hpp"
#include "countly/consent_module.hpp"
#include "countly/health_check_module.hpp"
#include "countly/request_builder.hpp"
#include "countly/storage_module_memory.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <list>
#include <mutex>
#include <numeric>
#include <sstream>
#include <utility>

#ifndef COUNTLY_USE_CUSTOM_SHA256
#include "sha256.hpp"
#endif

#ifndef COUNTLY_USE_CUSTOM_HTTP
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "Windows.h"
#include "WinHTTP.h"
#undef ERROR
#pragma comment(lib, "winhttp.lib")
#else
#include "curl/curl.h"
#endif
#endif

#ifdef COUNTLY_USE_ZLIB
#include <zlib.h>
#endif

#if !defined(_WIN32) && !defined(COUNTLY_USE_CUSTOM_HTTP)
#define COUNTLY_HAS_CURL 1
#else
#define COUNTLY_HAS_CURL 0
#endif

namespace cly {
namespace {
// The connect, send and receive timeout and the request timeout of the built-in HTTP clients; tests shorten them
std::atomic<unsigned int> socket_timeout_seconds{COUNTLY_HTTP_CONNECT_TIMEOUT_SECONDS};
std::atomic<unsigned int> request_timeout_seconds{COUNTLY_HTTP_REQUEST_TIMEOUT_SECONDS};

#ifndef COUNTLY_USE_CUSTOM_HTTP
/**
 * The seconds that a request gets for its body on top of its timeouts: one for every
 * COUNTLY_HTTP_MIN_UPLOAD_BYTES_PER_SECOND bytes, so that a large request on a slow connection still arrives.
 */
long bodySeconds(size_t bodySize) { return static_cast<long>(bodySize / COUNTLY_HTTP_MIN_UPLOAD_BYTES_PER_SECOND); }
#endif
} // namespace

class RequestModule::RequestModuleImpl {
private:
public:
  bool is_queue_being_processed = false;
  // Set once the SDK stops: from then on, every request ends after the request timeout, so that stop() waits no longer
  std::atomic<bool> send_time_limited{false};
#if defined(_WIN32) && !defined(COUNTLY_USE_CUSTOM_HTTP)
  /**
   * A WinHTTP request whose waits got the time of its large body. limitSendTime() ends it by closing its handle and
   * sets the handle to null, so that sendHTTP() leaves the handle alone.
   */
  struct LongRequest {
    HINTERNET handle;
    std::chrono::steady_clock::time_point started;
  };
  // Guards long_requests, and send_time_limited while it changes, so that no long request starts unseen by limitSendTime()
  std::mutex long_requests_mutex;
  std::condition_variable long_request_ended;
  std::list<LongRequest> long_requests;

  /**
   * Gives a WinHTTP request with a large body the body's time for sending and for the answer, unless the SDK stops,
   * and keeps it for limitSendTime() in 'entry'. Returns whether it did.
   */
  bool startLongRequest(HINTERNET request, long extraSeconds, std::list<LongRequest>::iterator &entry) {
    std::lock_guard<std::mutex> lock(long_requests_mutex);
    if (extraSeconds <= 0 || send_time_limited.load()) {
      return false;
    }
    // WinHTTP takes the body at once and sends it while it waits for the answer, so both waits get the body's time
    const int timeout = socketTimeoutMs(extraSeconds);
    WinHttpSetTimeouts(request, socketTimeoutMs(), socketTimeoutMs(), timeout, timeout);
    entry = long_requests.insert(long_requests.end(), LongRequest{request, std::chrono::steady_clock::now()});
    return true;
  }

  /**
   * Ends what startLongRequest() began. Returns false when limitSendTime() closed the request meanwhile, so that its
   * handle is gone.
   */
  bool endLongRequest(std::list<LongRequest>::iterator entry) {
    bool open;
    {
      std::lock_guard<std::mutex> lock(long_requests_mutex);
      open = entry->handle != nullptr;
      long_requests.erase(entry);
    }
    long_request_ended.notify_all();
    return open;
  }
#endif
  // Guards the server URL and the port in the configuration, which a server URL change replaces while requests are sent.
  std::mutex server_mutex;
  // The id of the request processQueue() is sending, -1 while it sends none, and whether a queue operation removed
  // that request meanwhile. Guarded by the mutex processQueue() takes.
  long long sending_id = -1;
  bool sending_removed = false;
  // Both guarded by the instance mutex: no queued request is sent before them.
  std::chrono::steady_clock::time_point next_attempt_after_failure;
  std::chrono::steady_clock::time_point backoff_ends;
  std::function<void()> on_merge_delivered;
  // Whether the latest SDK behavior settings answer of the current server said that it reads compressed bodies.
  // Guarded by server_mutex.
  bool server_reads_compressed = false;
  // Set while compression is stopped because a compressed request was answered without being accepted.
  std::atomic<bool> compression_stopped{false};
  std::shared_ptr<CountlyConfiguration> _configuration;
  std::shared_ptr<LoggerModule> _logger;
  std::shared_ptr<RequestBuilder> _requestBuilder;
  std::shared_ptr<StorageModuleBase> _storageModule;
  // Both set only in the temporary consent mode; the second one holds the requests of an undecided user
  std::shared_ptr<ConsentModule> _consent;
  std::shared_ptr<StorageModuleBase> _heldRequests;
  // The time of start() in milliseconds: a merge request from before is one of an earlier run
  const long long started = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  RequestModuleImpl(std::shared_ptr<CountlyConfiguration> config, std::shared_ptr<LoggerModule> logger, std::shared_ptr<RequestBuilder> requestBuilder, std::shared_ptr<StorageModuleBase> storageModule)
      : _configuration(config), _logger(logger), _requestBuilder(requestBuilder), _storageModule(storageModule) {
    setServerUrl(_configuration->serverUrl, _configuration->port, _configuration->serverPath);
  }

  /**
   * Normalizes and stores the server URL and the port, see RequestModule::setServerUrl().
   */
  void setServerUrl(std::string url, unsigned int port, std::string path) {
    const bool use_https = url.find("https://") == 0;
    if (!use_https && url.find("http://") != 0) {
      url.insert(0, "http://");
    }

    const size_t scheme_length = use_https ? (sizeof("https://") - 1) : (sizeof("http://") - 1);
    while (url.size() > scheme_length && url.back() == '/') {
      url.pop_back();
    }

    if (port == 0) {
      port = use_https ? 443 : 80;
    }

    std::lock_guard<std::mutex> lk(server_mutex);
    if (url != _configuration->serverUrl || port != _configuration->port || path != _configuration->serverPath) {
      // another server gets plain requests until its own SDK behavior settings answer
      server_reads_compressed = false;
    }
    _configuration->serverUrl = url;
    _configuration->port = port;
    _configuration->serverPath = path;
  }

  ~RequestModuleImpl() { _logger.reset(); }

  /**
   * The seconds to connect to the server, and with WinHTTP also to send and to wait for the answer.
   */
  unsigned int socketTimeout() const { return _configuration->requestTimeoutSeconds > 0 ? _configuration->requestTimeoutSeconds : socket_timeout_seconds.load(); }

  /**
   * The seconds a whole request may take, without the time a large body gets on top.
   */
  unsigned int requestTimeout() const { return _configuration->requestTimeoutSeconds > 0 ? _configuration->requestTimeoutSeconds : request_timeout_seconds.load(); }

#if defined(_WIN32) && !defined(COUNTLY_USE_CUSTOM_HTTP)
  /**
   * socketTimeout() plus the given seconds in milliseconds, at most what WinHTTP takes.
   */
  int socketTimeoutMs(long extraSeconds = 0) const {
    const long long timeout = (static_cast<long long>(socketTimeout()) + extraSeconds) * 1000;
    return static_cast<int>(std::min<long long>(timeout, (std::numeric_limits<int>::max)()));
  }
#endif

  /**
   * Whether the user is undecided in the temporary consent mode.
   */
  bool isUndecided() const { return _consent && _consent->isUndecided(); }

  /**
   * The queues in use: the request queue, and while the user is undecided the requests that wait for the decision.
   */
  std::vector<std::shared_ptr<StorageModuleBase>> queues() const { return isUndecided() ? std::vector<std::shared_ptr<StorageModuleBase>>{_storageModule, _heldRequests} : std::vector<std::shared_ptr<StorageModuleBase>>{_storageModule}; }

  /**
   * The server the requests go to, as "<URL>:<port><URL path>". The caller holds server_mutex.
   */
  std::string serverIdentity() const { return _configuration->serverUrl + ':' + std::to_string(_configuration->port) + _configuration->serverPath; }

  /**
   * Adds the checksum, compresses the body when it may go compressed, and sends the request.
   *
   * @param queued: true for a request of the request queue, which counts as accepted only when it was delivered;
   *                an immediate request counts as accepted with any 2xx answer that is JSON
   */
  HTTPResponse send(std::string path, std::string data, bool queued);

  /**
   * Replaces the body with its gzip data and puts the compression marker on the path, when request compression is on,
   * the current server said that it reads compressed bodies, compression isn't stopped, the path has no query, the
   * body is 1 KB to 1 MB long and its gzip data is smaller.
   *
   * @return whether the request goes compressed
   */
  bool compress(std::string &path, std::string &data);

  /**
   * Stops compression when the answer to a compressed request shows that the request was answered but not accepted.
   * With a client set with setHTTPClient every failure counts as answered: such a client may leave status_code 0 also
   * when the server answered, and one that cuts the gzip data at a zero byte would otherwise fail the same request
   * forever.
   */
  void checkCompressedAnswer(const HTTPResponse &response, bool queued);

  /**
   * Sends the body as it is to the path, with the HTTP client the app set or the built-in one.
   */
  HTTPResponse transmit(const std::string &path, const std::string &data);

  std::string calculateChecksum(const std::string &salt, const std::string &data) {
    std::string salted_data = data + salt;
#ifdef COUNTLY_USE_CUSTOM_SHA256
    if (_configuration->sha256_function == nullptr) {
      _logger->log(LogLevel::FATAL, "[Countly] [RequestModule] calculateChecksum, Missing SHA 256 function");
      return {};
    }

    return _configuration->sha256_function(salted_data);
#else
    return sha256::hexDigest(salted_data);
#endif
  }
};

namespace {
/**
 * The "timestamp" parameter of a stored request in milliseconds, or -1 when the request has none.
 */
long long requestTimestamp(const std::string &request) {
  std::string::size_type position = 0;
  if (request.compare(0, 10, "timestamp=") != 0) {
    position = request.find("&timestamp=");
    if (position == std::string::npos) {
      return -1;
    }
    position += 1;
  }
  position += 10;
  const std::string::size_type end = request.find('&', position);
  const std::string value = request.substr(position, end == std::string::npos ? std::string::npos : end - position);
  if (value.empty() || value.size() > 18 || value.find_first_not_of("0123456789") != std::string::npos) {
    return -1;
  }
  return std::stoll(value);
}

/**
 * The current time in milliseconds since the epoch, the unit of the "timestamp" parameter.
 */
long long nowMilliseconds() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

/**
 * Whether the request is older than the drop age. A request without a timestamp is never too old.
 */
bool isOlderThan(const std::string &request, unsigned int dropAgeHours) {
  if (dropAgeHours == 0) {
    return false;
  }
  const long long timestamp = requestTimestamp(request);
  return timestamp >= 0 && nowMilliseconds() - timestamp > static_cast<long long>(dropAgeHours) * 3600LL * 1000LL;
}

/**
 * Whether the request merges the user of the previous device ID into the one of the new device ID.
 */
bool isMerge(const std::string &request) { return request.find("old_device_id=") != std::string::npos; }

/**
 * Whether the answer to a queued request means it was delivered: a 2xx status and a JSON object with a "result".
 */
bool isDelivered(const HTTPResponse &response) { return response.success && response.data.is_object() && response.data.contains("result"); }

/**
 * The internal tag of a stored request that names its endpoint. It is never sent.
 */
const char *const ENDPOINT_TAG = "new_end_point";
const char *const DEFAULT_ENDPOINT = "/i";

/**
 * Takes the endpoint tag out of a stored request.
 *
 * @param request: the stored request, which loses the tag
 * @return the endpoint the request goes to: the one in the tag, or the default one without a tag
 */
std::string takeEndpoint(std::string &request) {
  const std::string tag = std::string("&") + ENDPOINT_TAG + "=";
  const std::string::size_type start = request.find(tag);
  if (start == std::string::npos) {
    return DEFAULT_ENDPOINT;
  }
  const std::string::size_type end = std::min(request.find('&', start + tag.size()), request.size());
  std::string endpoint = request.substr(start + tag.size(), end - start - tag.size());
  request.erase(start, end - start);
  // the tag is stored URL-encoded like every other value
  for (std::string::size_type slash = endpoint.find("%2F"); slash != std::string::npos; slash = endpoint.find("%2F")) {
    endpoint.replace(slash, 3, "/");
  }
  return endpoint;
}

const size_t COMPRESSION_MIN_BYTES = 1024;
const size_t COMPRESSION_MAX_BYTES = 1048576;
const char *const COMPRESSION_MARKER = "?content_encoding=gzip";

#ifdef COUNTLY_USE_ZLIB
/**
 * Writes the gzip data (RFC 1952) of 'plain' into 'compressed'. Returns false when zlib fails.
 */
bool gzipBody(const std::string &plain, std::string &compressed) {
  z_stream stream = z_stream();
  // 15 window bits plus 16 make zlib write the gzip header and trailer instead of the zlib ones
  if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
    return false;
  }
  compressed.resize(deflateBound(&stream, static_cast<uLong>(plain.size())));
  stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(plain.data()));
  stream.avail_in = static_cast<uInt>(plain.size());
  stream.next_out = reinterpret_cast<Bytef *>(&compressed[0]);
  stream.avail_out = static_cast<uInt>(compressed.size());
  const int result = deflate(&stream, Z_FINISH);
  const uLong written = stream.total_out;
  deflateEnd(&stream);
  if (result != Z_STREAM_END) {
    return false;
  }
  compressed.resize(written);
  return true;
}
#endif

/**
 * Process-wide libcurl initialisation.
 *
 * libcurl's global init/cleanup pair is process-wide, and curl_global_cleanup()
 * must not run while another thread is using curl. Calling it when one SDK
 * instance is destroyed would tear networking down under every other live
 * instance, so cleanup happens exactly once: either at process exit (this is a
 * function-local static) or when the integrator calls
 * Countly::shutdownNetworking().
 *
 * The counters are maintained even on builds without curl so the tests mean the
 * same thing on every platform.
 */
class CurlGlobal {
public:
  CurlGlobal() {
#if COUNTLY_HAS_CURL
    curl_global_init(CURL_GLOBAL_ALL);
#endif
    _init_count.fetch_add(1);
  }

  ~CurlGlobal() { release(); }

  void release() {
    if (_released.exchange(true)) {
      return;
    }
#if COUNTLY_HAS_CURL
    curl_global_cleanup();
#endif
  }

  int initCount() const { return _init_count.load(); }
  bool released() const { return _released.load(); }

private:
  std::atomic<int> _init_count{0};
  std::atomic<bool> _released{false};
};

CurlGlobal &curlGlobal() {
  static CurlGlobal instance;
  return instance;
}

/**
 * How many times initGlobalNetworking() was asked to initialise, as opposed to
 * how many times curl actually was. The gap between the two is the whole point
 * of CurlGlobal, so both numbers are needed to assert that deduplication works
 * -- the actual count is 1 by construction and proves nothing on its own.
 */
std::atomic<int> networking_init_requests(0);

/**
 * Finds the app_key value of a stored request: sets 'start' and 'length' and returns true, or returns false when the
 * request carries none. Stored values are URL-encoded, so a "&" always starts the next parameter.
 */
bool findAppKey(const std::string &request, std::string::size_type &start, std::string::size_type &length) {
  start = request.compare(0, 8, "app_key=") == 0 ? 0 : request.find("&app_key=");
  if (start == std::string::npos) {
    return false;
  }
  start = request.find('=', start) + 1;
  const std::string::size_type end = request.find('&', start);
  length = (end == std::string::npos ? request.size() : end) - start;
  return true;
}
} // namespace

void RequestModule::initGlobalNetworking() {
  networking_init_requests.fetch_add(1);
  curlGlobal();
}

void RequestModule::releaseGlobalNetworking() { curlGlobal().release(); }

#ifdef COUNTLY_BUILD_TESTS
void RequestModule::setTimeLimitsForTests(unsigned int socketSeconds, unsigned int requestSeconds) {
  socket_timeout_seconds.store(socketSeconds);
  request_timeout_seconds.store(requestSeconds);
}

int RequestModule::globalNetworkingInitCount() { return curlGlobal().initCount(); }

int RequestModule::globalNetworkingInitRequests() { return networking_init_requests.load(); }

bool RequestModule::globalNetworkingReleased() { return curlGlobal().released(); }
#endif

RequestModule::RequestModule(std::shared_ptr<CountlyConfiguration> config, std::shared_ptr<LoggerModule> logger, std::shared_ptr<RequestBuilder> requestBuilder, std::shared_ptr<StorageModuleBase> storageModule) {
  impl.reset(new RequestModuleImpl(config, logger, requestBuilder, storageModule));

  impl->_logger->log(LogLevel::DEBUG, cly::utils::format_string("[Countly] [RequestModule] Initialized"));

  initGlobalNetworking();
}

RequestModule::~RequestModule() { impl.reset(); }

static size_t countly_curl_write_callback(void *data, size_t byte_size, size_t n_bytes, std::string *body) {
  size_t data_size = byte_size * n_bytes;
  body->append(static_cast<const char *>(data), data_size);
  return data_size;
}

#if COUNTLY_HAS_CURL && LIBCURL_VERSION_NUM >= 0x072000
/**
 * A request of the built-in libcurl client: when it started, whether the SDK stops, and the request timeout.
 */
struct CurlTransfer {
  std::chrono::steady_clock::time_point started;
  const std::atomic<bool> *stopping;
  std::chrono::seconds request_timeout;
};

/**
 * Called by libcurl about once a second while a request runs. Returns non-zero, which ends the request, once the SDK
 * stops and the request took the request timeout.
 */
static int countly_curl_progress_callback(void *data, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  const CurlTransfer *transfer = static_cast<const CurlTransfer *>(data);
  const bool over = transfer->stopping->load() && std::chrono::steady_clock::now() - transfer->started >= transfer->request_timeout;
  return over ? 1 : 0;
}
#endif

void RequestModule::limitSendTime() {
#if defined(_WIN32) && !defined(COUNTLY_USE_CUSTOM_HTTP)
  std::unique_lock<std::mutex> lock(impl->long_requests_mutex);
  impl->send_time_limited.store(true);
  const std::chrono::seconds limit(impl->requestTimeout());
  while (true) {
    // the requests are in the order they started, so the first open one reaches the limit first
    const std::list<RequestModuleImpl::LongRequest>::iterator open = std::find_if(impl->long_requests.begin(), impl->long_requests.end(), [](const RequestModuleImpl::LongRequest &request) { return request.handle != nullptr; });
    if (open == impl->long_requests.end()) {
      break;
    }
    if (std::chrono::steady_clock::now() >= open->started + limit) {
      // closing the handle ends the wait of sendHTTP() for the request at once
      WinHttpCloseHandle(open->handle);
      open->handle = nullptr;
    } else {
      impl->long_request_ended.wait_until(lock, open->started + limit);
    }
  }
#else
  impl->send_time_limited.store(true);
#endif
}

void RequestModule::addRequestToQueue(const std::map<std::string, std::string> &data) { addRequestToQueue(data, std::chrono::system_clock::now()); }

void RequestModule::addRequestToQueue(const std::map<std::string, std::string> &data, const std::string &endpoint) {
  std::map<std::string, std::string> request = data;
  if (endpoint != DEFAULT_ENDPOINT) {
    request[ENDPOINT_TAG] = endpoint;
  }
  addRequestToQueue(request);
}

void RequestModule::addRequestToQueue(const std::map<std::string, std::string> &data, std::chrono::system_clock::time_point when) {
  std::shared_ptr<ConfigurationProvider> config = _configProvider.lock();
  if (!config) {
    impl->_logger->log(LogLevel::WARNING, "[Countly] [RequestModule] addRequestToQueue: ConfigurationProvider unavailable. Not adding request.");
    return;
  }

  if (config->isTrackingEnabled() == false) {
    impl->_logger->log(LogLevel::WARNING, "[Countly] [RequestModule] addRequestToQueue: The SDK behavior settings turned tracking off, so the request is not recorded.");
    impl->_logger->recordLogCode("w505");
    return;
  }

  const std::shared_ptr<StorageModuleBase> queue = impl->isUndecided() ? impl->_heldRequests : impl->_storageModule;
  const long long limit = config->getRequestQueueSizeLimit();
  long long count = queue->RQCount();
  if (count >= limit) {
    const unsigned int dropAgeHours = config->getRequestDropAgeHours();
    while (count > 0) {
      std::shared_ptr<DataEntry> front = queue->RQPeekFront();
      if (front->getId() < 0 || !isOlderThan(front->getData(), dropAgeHours)) {
        break;
      }
      queue->RQRemoveFront(front);
      impl->_logger->log(LogLevel::WARNING, "[Countly] [RequestModule] addRequestToQueue: A request older than the drop age of [" + std::to_string(dropAgeHours) + "] hours is removed without being sent.");
      impl->_logger->recordLogCode("w330");
      count--;
    }
  }
  if (count >= limit) {
    const long long overflow = count - limit;
    const long long toRemove = (impl->_configuration->gradualRequestCleanerEnabled ? std::min(overflow, 100LL) : overflow) + 1;
    impl->_logger->log(LogLevel::WARNING, "[Countly] [RequestModule] addRequestToQueue: Request Queue is full. Dropping the oldest [" + std::to_string(toRemove) + "] request(s).");
    for (long long index = 0; index < toRemove; index++) {
      queue->RQRemoveFront();
      impl->_logger->recordLogCode("w310");
    }
  }

  const std::string request = impl->_requestBuilder->buildRequest(data, when);
  queue->RQInsertAtEnd(request);
}

void RequestModule::setConsentModule(std::shared_ptr<ConsentModule> consent) {
  impl->_consent = std::move(consent);
  impl->_heldRequests.reset(new StorageModuleMemory(impl->_configuration, impl->_logger));
  impl->_heldRequests->init();
}

void RequestModule::queueHeldRequests() {
  const std::vector<std::shared_ptr<DataEntry>> held = impl->_heldRequests->RQPeekAll();
  std::vector<std::string> requests(held.size());
  std::transform(held.begin(), held.end(), requests.begin(), [](const std::shared_ptr<DataEntry> &request) { return request->getData(); });
  impl->_storageModule->RQInsertAllAtEnd(requests);
  impl->_heldRequests->RQClearAll();
}

void RequestModule::dropHeldRequests() { impl->_heldRequests->RQClearAll(); }

bool RequestModule::isMergeQueued() {
  const std::vector<std::shared_ptr<DataEntry>> queued = impl->_storageModule->RQPeekAll();
  return std::any_of(queued.begin(), queued.end(), [this](const std::shared_ptr<DataEntry> &request) { return isMerge(request->getData()) && requestTimestamp(request->getData()) >= impl->started; });
}

void RequestModule::clearRequestQueue() {
  for (const std::shared_ptr<StorageModuleBase> &queue : impl->queues()) {
    queue->RQClearAll();
  }
  impl->sending_removed = true;
}

void RequestModule::setServerUrl(const std::string &url, unsigned int port, const std::string &path) { impl->setServerUrl(url, port, path); }

void RequestModule::replaceAppKeysInQueue(const std::string &appKey) {
  const std::string encodedKey = RequestBuilder::encodeURL(appKey);
  for (const std::shared_ptr<StorageModuleBase> &queue : impl->queues()) {
    for (const std::shared_ptr<DataEntry> &request : queue->RQPeekAll()) {
      std::string data = request->getData();
      std::string::size_type start, length;
      if (findAppKey(data, start, length) && data.compare(start, length, encodedKey) != 0) {
        data.replace(start, length, encodedKey);
        queue->RQUpdate(request->getId(), data);
      }
    }
  }
}

long long RequestModule::removeOtherAppKeysFromQueue(const std::string &appKey) {
  const std::string encodedKey = RequestBuilder::encodeURL(appKey);
  long long removed = 0;
  for (const std::shared_ptr<StorageModuleBase> &queue : impl->queues()) {
    for (const std::shared_ptr<DataEntry> &request : queue->RQPeekAll()) {
      const std::string &data = request->getData();
      std::string::size_type start, length;
      if (findAppKey(data, start, length) && data.compare(start, length, encodedKey) == 0) {
        continue;
      }
      queue->RQRemove(request->getId());
      if (queue == impl->_storageModule && request->getId() == impl->sending_id) {
        impl->sending_removed = true;
      }
      removed++;
    }
  }
  return removed;
}

void RequestModule::processQueue(std::shared_ptr<std::mutex> mutex, bool closing) {
  std::shared_ptr<ConfigurationProvider> config;
  {
    // lock_guard so the mutex is released on every exit path of this block,
    // including early returns and any exception thrown while it is held.
    std::lock_guard<std::mutex> lk(*mutex);

    config = _configProvider.lock();
    if (!config) {
      impl->_logger->log(LogLevel::WARNING, "[Countly] [RequestModule] processQueue: ConfigurationProvider unavailable, skipping queue processing.");
      return;
    }
    if (config->isNetworkingEnabled() == false) {
      impl->_logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] processQueue: Networking is disabled. Not processing request queue.");
      return;
    }

    // making sure that no other thread is processing the queue
    if (impl->is_queue_being_processed) {
      return;
    }

    const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
    if (now < impl->next_attempt_after_failure) {
      impl->_logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] processQueue: Waiting for the cool-down after a failed request.");
      return;
    }
    if (!closing && now < impl->backoff_ends) {
      impl->_logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] processQueue: Waiting for the backoff to end.");
      return;
    }

    // if this is the only thread, mark that processing is happening
    impl->is_queue_being_processed = true;
  }

  // From here on the processing flag is set, so it MUST be cleared on every exit
  // path. If an exception propagates out (e.g. from sendHTTP or a storage op),
  // reset the flag before rethrowing, otherwise the queue would be permanently
  // blocked (every later call would early-return at the is_queue_being_processed
  // guard above) for the rest of the SDK's lifetime.
  try {
    // this counter is used to make sure that we don't get stuck in an infinite/long loop of request processing
    int processedRequestsCounter = 0;
    while (true) {
      std::shared_ptr<DataEntry> data;
      long long behind = 0;
      {
        std::lock_guard<std::mutex> lk(*mutex);
        impl->_logger->log(LogLevel::DEBUG, cly::utils::format_string("[Countly] [RequestModule] processQueue: Processing the request queue."));
        const long long count = impl->_storageModule->RQCount();
        if (count <= 0) {
          impl->_logger->log(LogLevel::DEBUG, cly::utils::format_string("[Countly] [RequestModule] processQueue: Queue is empty."));

          // stop sending requests once the queue is empty
          break;
        }

        data = impl->_storageModule->RQPeekFront();
        if (isOlderThan(data->getData(), config->getRequestDropAgeHours())) {
          impl->_storageModule->RQRemoveFront(data);
          impl->_logger->log(LogLevel::WARNING, "[Countly] [RequestModule] processQueue: A request older than the drop age of [" + std::to_string(config->getRequestDropAgeHours()) + "] hours is removed without being sent.");
          impl->_logger->recordLogCode("w330");
          continue;
        }
        impl->sending_id = data->getId();
        impl->sending_removed = false;
        behind = count - 1;
      }

      bool mergeDelivered = false;
      const std::chrono::steady_clock::time_point sent = std::chrono::steady_clock::now();
      std::string request = data->getData();
      const std::string endpoint = takeEndpoint(request);
      request += "&rr=" + std::to_string(behind);
      HTTPResponse response = impl->send(endpoint, std::move(request), true);
      const std::chrono::steady_clock::duration responseTime = std::chrono::steady_clock::now() - sent;

      {
        std::lock_guard<std::mutex> lk(*mutex);
        impl->sending_id = -1;
        std::shared_ptr<HealthCheckModule> healthCheck = impl->_logger->healthCheck();
        if (!isDelivered(response)) {
          impl->_logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] processQueue: Failed to deliver to server, will try again after the cool-down of [" + std::to_string(impl->_configuration->failedRequestCooldownSeconds) + "] seconds.");
          if (healthCheck && response.status_code > 0) {
            healthCheck->logFailedNetworkRequest(response.status_code, !response.body.empty() || response.data.is_null() ? response.body : response.data.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
          }
          impl->next_attempt_after_failure = std::chrono::steady_clock::now() + std::chrono::seconds(impl->_configuration->failedRequestCooldownSeconds);
          // if the request was not a success, abort sending and try again in the future
          break;
        }

        // we pop the front only if it is still the same request
        // the queue might have changed while we were sending the request
        // a removed request's id can belong to a newer request by now, so nothing is removed then
        if (!impl->sending_removed) {
          impl->_storageModule->RQRemoveFront(data);
        }
        processedRequestsCounter++;
        mergeDelivered = isMerge(data->getData());

        if (!closing && config->isBackoffEnabled()) {
          const long long timestamp = requestTimestamp(data->getData());
          const bool slow = responseTime >= std::chrono::seconds(config->getBackoffAcceptedTimeout());
          const bool queueNotFull = impl->_storageModule->RQCount() <= config->getBackoffRequestQueuePercentage() * config->getRequestQueueSizeLimit();
          const bool recent = timestamp >= 0 && nowMilliseconds() - timestamp <= static_cast<long long>(config->getBackoffRequestAge()) * 3600LL * 1000LL;
          if (slow && queueNotFull && recent) {
            impl->backoff_ends = std::chrono::steady_clock::now() + std::chrono::seconds(config->getBackoffDuration());
            impl->_logger->log(LogLevel::WARNING, "[Countly] [RequestModule] processQueue: The server answered slowly, so sending pauses for [" + std::to_string(config->getBackoffDuration()) + "] seconds.");
            if (healthCheck) {
              healthCheck->logBackoffRequest();
            }
            break;
          }
          if (healthCheck) {
            healthCheck->logConsecutiveBackoffRequest();
          }
        }

        if (processedRequestsCounter > impl->_configuration->maxProcessingBatchSize) {
          impl->_logger->log(LogLevel::DEBUG, cly::utils::format_string("[Countly] [RequestModule] processQueue: Batch limit has been reached, will do next batch later."));
          break;
        }
      }
      if (mergeDelivered && impl->on_merge_delivered) {
        impl->on_merge_delivered();
      }
    }
  } catch (...) {
    std::lock_guard<std::mutex> lk(*mutex);
    // mark that no thread is processing the request queue, then let the
    // exception continue propagating to the update loop's handler.
    impl->is_queue_being_processed = false;
    throw;
  }

  std::lock_guard<std::mutex> lk(*mutex);
  // mark that no thread is processing the request queue
  impl->is_queue_being_processed = false;
}

HTTPResponse RequestModule::sendImmediate(const std::string &path, const std::string &data) {
  if (impl->isUndecided()) {
    impl->_logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] sendImmediate, The user has not decided about the consent yet, so the request is not sent.");
    HTTPResponse response;
    response.success = false;
    return response;
  }
  return impl->send(path, data + "&rr=" + std::to_string(std::max(0LL, impl->_storageModule->RQCount())), false);
}

HTTPResponse RequestModule::sendHTTP(std::string path, std::string data) { return impl->send(std::move(path), std::move(data), false); }

std::string RequestModule::currentServer() {
  std::lock_guard<std::mutex> lk(impl->server_mutex);
  return impl->serverIdentity();
}

void RequestModule::setCompressedBodiesAccepted(bool accepted, const std::string &server) {
  if (!impl->_configuration->requestCompressionEnabled) {
    return;
  }
  {
    std::lock_guard<std::mutex> lk(impl->server_mutex);
    if (server != impl->serverIdentity()) {
      impl->_logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] setCompressedBodiesAccepted, The answer is from a server the SDK no longer sends to, so it is ignored.");
      return;
    }
    impl->server_reads_compressed = accepted;
  }
  if (accepted && impl->compression_stopped.exchange(false)) {
    impl->_logger->log(LogLevel::INFO, "[Countly] [RequestModule] setCompressedBodiesAccepted, The server says again that it reads compressed request bodies, so requests are compressed again.");
  }
  impl->_logger->log(LogLevel::DEBUG, std::string("[Countly] [RequestModule] setCompressedBodiesAccepted, The server ") + (accepted ? "reads" : "does not say that it reads") + " compressed request bodies.");
}

HTTPResponse RequestModule::RequestModuleImpl::send(std::string path, std::string data, bool queued) {
  // a request can hold a native crash dump of several MB, so its text is copied into a log line only for a listener
  if (_logger->isListening()) {
    _logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] sendHTTP, data: [" + data + "]");
  }
  if (!_configuration->salt.empty()) {
    std::string checksum = calculateChecksum(_configuration->salt, data);
    if (!data.empty()) {
      data += '&';
    }

    data += "checksum256=" + checksum;
    if (_logger->isListening()) {
      _logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] sendHTTP, with checksum, data: [" + data + "]");
    }
  }

  const bool compressed = compress(path, data);
  HTTPResponse response = transmit(path, data);
  // cppcheck-suppress knownConditionTrueFalse ; compress() is always false only in builds without COUNTLY_USE_ZLIB
  if (compressed) {
    checkCompressedAnswer(response, queued);
  }
  return response;
}

bool RequestModule::RequestModuleImpl::compress(std::string &path, std::string &data) {
#ifdef COUNTLY_USE_ZLIB
  if (!_configuration->requestCompressionEnabled || compression_stopped.load() || data.size() < COMPRESSION_MIN_BYTES || data.size() > COMPRESSION_MAX_BYTES || path.find('?') != std::string::npos) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lk(server_mutex);
    if (!server_reads_compressed) {
      return false;
    }
  }

  std::string compressed;
  if (!gzipBody(data, compressed)) {
    _logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] sendHTTP, Compressing the request body failed, so it is sent uncompressed.");
    return false;
  }
  if (compressed.size() >= data.size()) {
    return false;
  }

  _logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] sendHTTP, The request body is sent gzip-compressed, [" + std::to_string(data.size()) + "] -> [" + std::to_string(compressed.size()) + "] bytes.");
  data.swap(compressed);
  path += COMPRESSION_MARKER;
  return true;
#else
  (void)path;
  (void)data;
  return false;
#endif
}

void RequestModule::RequestModuleImpl::checkCompressedAnswer(const HTTPResponse &response, bool queued) {
  const bool accepted = queued ? isDelivered(response) : (response.success && !response.data.is_null() && !response.data.is_discarded());
  const bool answered = response.status_code > 0 || _configuration->http_client_function != nullptr;
  if (accepted || !answered) {
    return;
  }
  if (!compression_stopped.exchange(true)) {
    _logger->log(LogLevel::INFO, "[Countly] [RequestModule] sendHTTP, A compressed request failed or was not accepted, so requests are sent uncompressed until an SDK behavior settings answer says again that the server reads compressed request bodies.");
  }
}

HTTPResponse RequestModule::RequestModuleImpl::transmit(const std::string &path, const std::string &data) {
  const bool use_post = true;
  HTTPResponse response;
  response.success = false;

#ifdef COUNTLY_USE_CUSTOM_HTTP
  if (!_configuration->http_client_function) {
    _logger->log(LogLevel::FATAL, "[Countly] [RequestModule] sendHTTP, Missing HTTP client function");
    return response;
  }

  return _configuration->http_client_function(use_post, path, data);
#else
  if (_configuration->http_client_function) {
    return _configuration->http_client_function(use_post, path, data);
  }

  std::string server_url;
  std::string server_path;
  unsigned int port;
  {
    std::lock_guard<std::mutex> lk(server_mutex);
    server_url = _configuration->serverUrl;
    server_path = _configuration->serverPath;
    port = _configuration->port;
  }
  const std::string request_path = server_path + path;
#ifdef _WIN32
  const bool use_https = server_url.find("https://") == 0;
  HINTERNET hSession = nullptr;
  HINTERNET hConnect = nullptr;
  HINTERNET hRequest = nullptr;

  // Set way Shorter timeouts: 10 seconds each for resolving, connecting, sending and receiving (defaults: infinite, 60, 30 and 30 seconds)
  const int socket_timeout = socketTimeoutMs();
  hSession = WinHttpOpen(NULL, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  if (hSession) {
    WinHttpSetTimeouts(hSession, socket_timeout, socket_timeout, socket_timeout, socket_timeout);

    size_t scheme_offset = use_https ? (sizeof("https://") - 1) : (sizeof("http://") - 1);
    size_t buffer_size = MultiByteToWideChar(CP_ACP, 0, server_url.c_str() + scheme_offset, -1, nullptr, 0);
    wchar_t *wide_hostname = new wchar_t[buffer_size];
    MultiByteToWideChar(CP_ACP, 0, server_url.c_str() + scheme_offset, -1, wide_hostname, static_cast<int>(buffer_size));

    hConnect = WinHttpConnect(hSession, wide_hostname, port, 0);

    delete[] wide_hostname;
  }

  if (hConnect) {
    size_t buffer_size = MultiByteToWideChar(CP_ACP, 0, request_path.c_str(), -1, nullptr, 0);
    wchar_t *wide_path = new wchar_t[buffer_size];
    MultiByteToWideChar(CP_ACP, 0, request_path.c_str(), -1, wide_path, static_cast<int>(buffer_size));

    hRequest = WinHttpOpenRequest(hConnect, L"POST", wide_path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, use_https ? WINHTTP_FLAG_SECURE : 0);
    delete[] wide_path;
  }

  if (hRequest) {
    LPCWSTR headers = L"content-type:application/x-www-form-urlencoded";
    std::list<LongRequest>::iterator long_request;
    const bool is_long = startLongRequest(hRequest, bodySeconds(data.size()), long_request);
    bool ok = WinHttpSendRequest(hRequest, headers, 0, (LPVOID)data.data(), static_cast<DWORD>(data.size()), static_cast<DWORD>(data.size()), 0) != 0;
    if (ok) {
      ok = WinHttpReceiveResponse(hRequest, NULL);
    }
    // limitSendTime() ends a long request by closing its handle, which is then gone
    const bool open = !is_long || endLongRequest(long_request);
    if (is_long && open) {
      // the rest of the answer comes within the plain timeouts
      WinHttpSetTimeouts(hRequest, socket_timeout, socket_timeout, socket_timeout, socket_timeout);
    }
    if (ok && open) {
      DWORD dwStatusCode = 0;
      DWORD dwSize = static_cast<DWORD>(sizeof(dwStatusCode));
      WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &dwStatusCode, &dwSize, WINHTTP_NO_HEADER_INDEX);
      response.success = (dwStatusCode >= 200 && dwStatusCode < 300);
      response.status_code = static_cast<long>(dwStatusCode);
      {
        DWORD n_bytes_available;
        std::string body;
        do {
          n_bytes_available = 0;
          if (!WinHttpQueryDataAvailable(hRequest, &n_bytes_available)) {
            break;
          }

          if (n_bytes_available == 0) {
            break;
          }

          char *body_part = new char[n_bytes_available + 1];
          memset(body_part, 0, n_bytes_available + 1);
          DWORD n_bytes_read = 0;

          if (!WinHttpReadData(hRequest, body_part, n_bytes_available, &n_bytes_read)) {
            delete[] body_part;
            break;
          }

          body += body_part;
          delete[] body_part;
        } while (n_bytes_available > 0);

        response.body = body;
        if (response.success && !body.empty()) {
          const nlohmann::json &parseResult = nlohmann::json::parse(body, nullptr, false);
          if (parseResult.is_discarded()) {
            _logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] sendHTTP, Returned response from the server was not a valid JSON.");
          } else {
            response.data = parseResult;
          }
        }
      }
    }

    if (open) {
      WinHttpCloseHandle(hRequest);
    }
  }

  if (hConnect) {
    WinHttpCloseHandle(hConnect);
  }

  if (hSession) {
    WinHttpCloseHandle(hSession);
  }
#else
  CURL *curl;
  CURLcode curl_code;
  curl = curl_easy_init();
  if (curl) {
    std::ostringstream full_url_stream;
    full_url_stream << server_url << ':' << std::dec << port << request_path;

    // The size is given because gzip data contains zero bytes, where a body read as a C string would end
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, data.data());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(data.size()));

    _logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] sendHTTP, request: [" + full_url_stream.str() + "]");

    std::string full_url = full_url_stream.str();
    curl_easy_setopt(curl, CURLOPT_URL, full_url.c_str());
    // Without these, a server that stops answering holds this request, and every request queued behind it, forever
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, static_cast<long>(socketTimeout()));
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, static_cast<long>(requestTimeout()) + bodySeconds(data.size()));
#if LIBCURL_VERSION_NUM >= 0x072000
    CurlTransfer transfer{std::chrono::steady_clock::now(), &send_time_limited, std::chrono::seconds(requestTimeout())};
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, countly_curl_progress_callback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &transfer);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
#endif

    std::string body;
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, countly_curl_write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);

    curl_code = curl_easy_perform(curl);
    if (curl_code == CURLE_OK) {

      long status_code;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status_code);
      response.success = (status_code >= 200 && status_code < 300);
      response.status_code = status_code;
      response.body = body;

      if (!body.empty()) {
        const nlohmann::json &parseResult = nlohmann::json::parse(body, nullptr, false);
        if (parseResult.is_discarded()) {
          _logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] sendHTTP, Returned response from the server was not a valid JSON.");
        } else {
          response.data = parseResult;
        }
      }
    }
    curl_easy_cleanup(curl);
  }
#endif
  _logger->log(LogLevel::DEBUG, "[Countly] [RequestModule] sendHTTP, response: [" + response.data.dump() + "]");
  return response;
#endif
}
long long RequestModule::RQSize() {
  const std::vector<std::shared_ptr<StorageModuleBase>> queues = impl->queues();
  return std::accumulate(queues.begin(), queues.end(), 0LL, [](long long size, const std::shared_ptr<StorageModuleBase> &queue) { return size + queue->RQCount(); });
}

void RequestModule::setConfigurationProvider(std::weak_ptr<ConfigurationProvider> provider) { _configProvider = std::move(provider); }

void RequestModule::setOnMergeDelivered(std::function<void()> callback) { impl->on_merge_delivered = std::move(callback); }

} // namespace cly
