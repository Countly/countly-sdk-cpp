#include "support.hpp"

#include "sqlite3.h"

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <mutex>
#include <new>
#include <thread>

#if defined(__linux__)
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace bench {

namespace server {
namespace {
std::atomic<bool> offline_now(false);
std::atomic<long> delivered_count(0);
std::atomic<long> in_flight(0);
std::mutex answered_mutex;
std::map<std::string, long> answered_counts;

/**
 * The kind of a request, from its path and its body.
 *
 * @param url: the path the SDK sends it to
 * @param data: its body
 * @return "rc", "sc", "hc" or "i"
 */
std::string kindOf(const std::string &url, const std::string &data) {
  if (url.find("/o/sdk") != std::string::npos) {
    if (data.find("method=rc") != std::string::npos) {
      return "rc";
    }
    if (data.find("method=sc") != std::string::npos) {
      return "sc";
    }
  }
  if (data.compare(0, 3, "hc=") == 0 || data.find("&hc=") != std::string::npos) {
    return "hc";
  }
  return "i";
}
} // namespace

cly::HTTPResponse answer(bool use_post, const std::string &url, const std::string &data) {
  (void)use_post;
  in_flight.fetch_add(1);
  const std::string kind = kindOf(url, data);
  cly::HTTPResponse response;
  response.success = false;
  if (!offline_now.load()) {
    response.success = true;
    response.status_code = 200;
    if (kind == "rc") {
      response.data = {{"benchmark_key", "value"}, {"benchmark_flag", true}};
    } else if (kind == "sc") {
      response.data = nlohmann::json::object();
    } else {
      response.data = {{"result", "Success"}};
    }
    response.body = response.data.dump();
    delivered_count.fetch_add(1);
  }
  {
    std::lock_guard<std::mutex> lock(answered_mutex);
    answered_counts[kind]++;
  }
  in_flight.fetch_sub(1);
  return response;
}

void setOffline(bool offline) { offline_now.store(offline); }

long answered(const std::string &kind) {
  std::lock_guard<std::mutex> lock(answered_mutex);
  auto found = answered_counts.find(kind);
  return found == answered_counts.end() ? 0 : found->second;
}

long delivered() { return delivered_count.load(); }

long inFlight() { return in_flight.load(); }
} // namespace server

namespace work {
namespace {
std::mutex counts_mutex;
Counts current;
bool counting = false;
long delivered_at_reset = 0;

/**
 * Whether a UUID, 8-4-4-4-12 hexadecimal digits, starts at the position.
 *
 * @param text: the text
 * @param at: the position
 * @return true for a UUID
 */
bool uuidAt(const std::string &text, size_t at) {
  if (at + 36 > text.size()) {
    return false;
  }
  for (size_t i = 0; i < 36; i++) {
    const char c = text[at + i];
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? c != '-' : !std::isxdigit(static_cast<unsigned char>(c))) {
      return false;
    }
  }
  return true;
}

/**
 * The value of a hexadecimal digit.
 *
 * @param c: the digit
 * @return its value, -1 when it is not one
 */
int hexValue(char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

/**
 * The text with its percent-encoding undone.
 *
 * @param text: the text
 * @return the decoded text
 */
std::string percentDecoded(const std::string &text) {
  std::string decoded;
  decoded.reserve(text.size());
  for (size_t i = 0; i < text.size(); i++) {
    if (text[i] == '%' && i + 2 < text.size() && hexValue(text[i + 1]) >= 0 && hexValue(text[i + 2]) >= 0) {
      decoded.push_back(static_cast<char>(hexValue(text[i + 1]) * 16 + hexValue(text[i + 2])));
      i += 2;
    } else {
      decoded.push_back(text[i]);
    }
  }
  return decoded;
}

/**
 * Counts one row change of the SDK's store. Registered on every connection the SDK opens.
 */
void onPreupdate(void *context, sqlite3 *db, int op, const char *database, const char *table, sqlite3_int64 old_key, sqlite3_int64 new_key) {
  (void)context;
  (void)database;
  (void)old_key;
  (void)new_key;
  long bytes = 0;
  if (op != SQLITE_DELETE) {
    const int columns = sqlite3_preupdate_count(db);
    for (int column = 0; column < columns; column++) {
      sqlite3_value *value = nullptr;
      if (sqlite3_preupdate_new(db, column, &value) != SQLITE_OK || value == nullptr) {
        continue;
      }
      const int type = sqlite3_value_type(value);
      if (type == SQLITE_TEXT || type == SQLITE_BLOB) {
        const unsigned char *text = sqlite3_value_text(value);
        bytes += normalizedBytes(std::string(reinterpret_cast<const char *>(text), static_cast<size_t>(sqlite3_value_bytes(value))));
      }
    }
  }
  std::lock_guard<std::mutex> lock(counts_mutex);
  if (!counting) {
    return;
  }
  current.storage_writes++;
  current.storage_bytes += bytes;
  if (op == SQLITE_INSERT && std::string(table) == "Requests") {
    current.requests_queued++;
    current.request_bytes += bytes;
  }
}

/**
 * Sets the hooks on a connection the SDK opens. SQLite calls it for every new connection.
 */
int registerHooks(sqlite3 *db, char **error, const void *api) {
  (void)error;
  (void)api;
  sqlite3_preupdate_hook(db, onPreupdate, nullptr);
  return SQLITE_OK;
}
} // namespace

void install() {
  if (sqlite3_auto_extension(reinterpret_cast<void (*)(void)>(registerHooks)) != SQLITE_OK) {
    std::cerr << "work: the SQLite hooks could not be registered" << std::endl;
    std::exit(2);
  }
}

void reset() {
  std::lock_guard<std::mutex> lock(counts_mutex);
  current = Counts();
  counting = true;
  delivered_at_reset = server::delivered();
}

Counts counts() {
  std::lock_guard<std::mutex> lock(counts_mutex);
  Counts result = current;
  result.requests_sent = server::delivered() - delivered_at_reset;
  return result;
}

long normalizedBytes(const std::string &raw) {
  const std::string text = percentDecoded(raw);
  long bytes = 0;
  size_t i = 0;
  while (i < text.size()) {
    const char c = text[i];
    if (uuidAt(text, i)) {
      i += 36;
    } else if (c == '0' && i + 2 < text.size() && (text[i + 1] == 'x' || text[i + 1] == 'X') && std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
      i += 2;
      while (i < text.size() && std::isxdigit(static_cast<unsigned char>(text[i]))) {
        i++;
      }
    } else if (std::isdigit(static_cast<unsigned char>(c))) {
      while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) {
        i++;
      }
    } else {
      i++;
    }
    bytes++;
  }
  return bytes;
}
} // namespace work

namespace allocations {
thread_local bool counting = false;
thread_local long count = 0;

namespace {
sqlite3_mem_methods sqlite_original;

/**
 * SQLite's malloc, counted on the calling thread.
 */
void *countedMalloc(int size) {
  if (counting) {
    count++;
  }
  return sqlite_original.xMalloc(size);
}

/**
 * SQLite's realloc, counted on the calling thread.
 */
void *countedRealloc(void *memory, int size) {
  if (counting) {
    count++;
  }
  return sqlite_original.xRealloc(memory, size);
}
} // namespace

#if defined(COUNTLY_BENCH_SANITIZER)
void install() {}

bool available() { return false; }
#else
void install() {
  if (sqlite3_config(SQLITE_CONFIG_GETMALLOC, &sqlite_original) != SQLITE_OK) {
    std::cerr << "allocations: SQLite's allocator could not be read" << std::endl;
    std::exit(2);
  }
  sqlite3_mem_methods counted = sqlite_original;
  counted.xMalloc = countedMalloc;
  counted.xRealloc = countedRealloc;
  if (sqlite3_config(SQLITE_CONFIG_MALLOC, &counted) != SQLITE_OK) {
    std::cerr << "allocations: SQLite's allocator could not be replaced" << std::endl;
    std::exit(2);
  }
}

bool available() { return true; }
#endif

void start() {
  count = 0;
  counting = true;
}

long stop() {
  counting = false;
  return count;
}
} // namespace allocations

InstructionCounter::InstructionCounter() : descriptor(-1) {
#if defined(__linux__)
  perf_event_attr attributes = perf_event_attr();
  attributes.type = PERF_TYPE_HARDWARE;
  attributes.size = sizeof(attributes);
  attributes.config = PERF_COUNT_HW_INSTRUCTIONS;
  attributes.exclude_kernel = 1;
  attributes.exclude_hv = 1;
  descriptor = static_cast<int>(syscall(__NR_perf_event_open, &attributes, 0, -1, -1, 0));
#endif
}

InstructionCounter::~InstructionCounter() {
#if defined(__linux__)
  if (descriptor >= 0) {
    close(descriptor);
  }
#endif
}

bool InstructionCounter::available() const { return descriptor >= 0 && read() > 0; }

uint64_t InstructionCounter::read() const {
  uint64_t value = 0;
#if defined(__linux__)
  if (descriptor >= 0 && ::read(descriptor, &value, sizeof(value)) != static_cast<ssize_t>(sizeof(value))) {
    value = 0;
  }
#endif
  return value;
}

void emit(const std::string &tag, const nlohmann::json &fields) { std::cout << tag << ' ' << fields.dump() << std::endl; }

void pause(int milliseconds) { std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds)); }

bool waitFor(const std::function<bool()> &condition, int limit_ms) {
  for (int waited = 0; waited < limit_ms; waited++) {
    if (condition()) {
      return true;
    }
    pause(1);
  }
  return condition();
}

void settle() {
  for (int quiet = 0; quiet < 100;) {
    if (server::inFlight() == 0) {
      quiet++;
    } else {
      quiet = 0;
    }
    pause(1);
  }
}

std::string path(const std::string &name) {
  const char *folder = std::getenv("BENCH_WORK_DIR"); // Flawfinder: ignore
  return std::string(folder != nullptr && *folder != '\0' ? folder : ".") + "/" + name;
}

void removeDatabase() {
  for (const char *suffix : {"", "-journal", "-wal", "-shm"}) {
    std::remove((path("countly-bench.db") + suffix).c_str());
  }
}

void halt() { cly::Countly::destroyAllInstances(); }

void configure(cly::Countly &countly) {
  if (std::getenv("BENCH_LOG") != nullptr) { // Flawfinder: ignore
    countly.setLogger([](cly::LogLevel level, const std::string &message) { std::cerr << static_cast<int>(level) << ' ' << message << std::endl; });
  }
  countly.setHTTPClient(server::answer);
  countly.setDeviceID("bench-device-001");
  countly.setDatabasePath(path("countly-bench.db"));
  countly.setMetrics("bench-os", "1.0", "bench-device", "1x1", "bench-carrier", "1.0");
  countly.enableManualSessionControl();
  countly.enableImmediateRequestOnStop();
  countly.setUpdateInterval(60000);
}

void startQuietly(cly::Countly &countly, bool offline) {
  server::setOffline(offline);
  const long health_checks = server::answered("hc");
  countly.start("benchmark-app-key", "https://benchmark.example", 443, false);
  if (!waitFor([health_checks] { return server::answered("hc") > health_checks; }, 10000)) {
    std::cerr << "the SDK never sent its health check" << std::endl;
    std::exit(1);
  }
  settle();
}

void queueRequests(cly::Countly &countly, int count, const std::string &label) {
  server::setOffline(true);
  for (int request = 0; request < count; request++) {
    countly.setCustomUserDetails({{"benchmark", label}, {"index", std::to_string(request)}});
  }
  settle();
}

int iterations() {
  const char *value = std::getenv("BENCH_ITERATIONS"); // Flawfinder: ignore
  const int parsed = value != nullptr ? std::atoi(value) : 0;
  return parsed > 1 ? parsed : 10;
}

} // namespace bench

#if !defined(COUNTLY_BENCH_SANITIZER)
/**
 * The global allocation function, counted on the calling thread while counting is on. Every other form of operator new
 * goes through it, and every form of operator delete frees what it returns.
 */
void *operator new(std::size_t size) {
  if (bench::allocations::counting) {
    bench::allocations::count++;
  }
  void *memory = std::malloc(size == 0 ? 1 : size);
  if (memory == nullptr) {
    throw std::bad_alloc();
  }
  return memory;
}

/**
 * Array allocation, counted like operator new.
 */
void *operator new[](std::size_t size) { return ::operator new(size); }

/**
 * Allocation that returns nullptr instead of throwing, counted like operator new.
 */
void *operator new(std::size_t size, const std::nothrow_t &) noexcept {
  try {
    return ::operator new(size);
  } catch (...) {
    return nullptr;
  }
}

/**
 * Array allocation that returns nullptr instead of throwing, counted like operator new.
 */
void *operator new[](std::size_t size, const std::nothrow_t &) noexcept {
  try {
    return ::operator new(size);
  } catch (...) {
    return nullptr;
  }
}

/**
 * Frees what operator new returned.
 */
void operator delete(void *memory) noexcept { std::free(memory); }

/**
 * Frees what operator new[] returned.
 */
void operator delete[](void *memory) noexcept { std::free(memory); }

/**
 * Sized deallocation, frees what operator new returned.
 */
void operator delete(void *memory, std::size_t) noexcept { std::free(memory); }

/**
 * Sized array deallocation, frees what operator new[] returned.
 */
void operator delete[](void *memory, std::size_t) noexcept { std::free(memory); }

/**
 * Frees what the nothrow operator new returned.
 */
void operator delete(void *memory, const std::nothrow_t &) noexcept { std::free(memory); }

/**
 * Frees what the nothrow operator new[] returned.
 */
void operator delete[](void *memory, const std::nothrow_t &) noexcept { std::free(memory); }
#endif
