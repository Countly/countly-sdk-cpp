#include "countly/event.hpp"
#include "countly/constants.hpp"
#include "countly/internal_limits.hpp"
#include <algorithm>
#include <atomic>
#include <ctime>

namespace cly {
namespace {
/**
 * The time for a new event. It is always at least one millisecond later than the one given before, for all instances and
 * threads of the process, because the server can take two events with the same time for one.
 *
 * @return the current time, or the next free millisecond
 */
std::chrono::system_clock::time_point nextEventTime() {
  static std::atomic<long long> last(0);
  const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  long long previous = last.load();
  long long next = std::max(now, previous + 1);
  while (!last.compare_exchange_weak(previous, next)) {
    next = std::max(now, previous + 1);
  }
  return std::chrono::system_clock::time_point(std::chrono::milliseconds(next));
}
} // namespace

Event::Event(const std::string &key, size_t count) : object({}), timer_running(false) {
  object["key"] = key;
  object["count"] = count;
  setTimestamp();
}

Event::Event(const std::string &key, size_t count, double sum) : object({}), timer_running(false) {
  object["key"] = key;
  object["count"] = count;
  object["sum"] = sum;
  setTimestamp();
}

Event::Event(const std::string &key, size_t count, double sum, double duration) : object({}), timer_running(false) {
  object["key"] = key;
  object["count"] = count;
  object["sum"] = sum;
  object["dur"] = duration;

  setTimestamp();
}

void Event::setTimestamp() {
  setRecordingTime();
  timer_start = std::chrono::steady_clock::now();
}

void Event::setRecordingTime() {
  timestamp = nextEventTime();
  object["timestamp"] = std::chrono::duration_cast<std::chrono::milliseconds>(timestamp.time_since_epoch()).count();

  std::time_t time = std::chrono::system_clock::to_time_t(timestamp);
  // Not std::localtime: it hands back a pointer to one process-wide std::tm, so
  // two threads creating events at the same time race on it.
  std::tm local_tm = cly::utils::localTime(time);
  object["dow"] = local_tm.tm_wday;
  object["hour"] = local_tm.tm_hour;
}

void Event::startTimer() {
  setTimestamp();
  timer_running = true;
}

void Event::stopTimer() {
  if (timer_running) {
    auto now = std::chrono::steady_clock::now();
    object["dur"] = std::chrono::duration_cast<std::chrono::seconds>(now - timer_start).count();
    timer_running = false;
    setRecordingTime();
  }
}

std::string Event::serialize() const { return object.dump(); }

std::string Event::getKey() const {
  auto it = object.find("key");
  if (it != object.end() && it->is_string()) {
    return it->get<std::string>();
  }
  return "";
}

bool Event::hasSegmentation() const { return object.find("segmentation") != object.end() && object["segmentation"].is_object() && !object["segmentation"].empty(); }

void Event::removeSegmentation(const std::string &key) {
  if (object.find("segmentation") != object.end()) {
    object["segmentation"].erase(key);
    if (object["segmentation"].empty()) {
      object.erase("segmentation");
    }
  }
}

void Event::clearSegmentation() {
  object.erase("segmentation");
}

void Event::applyLimits(unsigned int maxKeyLength, unsigned int maxValueSize, unsigned int maxSegmentationValues) {
  auto keyIt = object.find("key");
  if (keyIt != object.end() && keyIt->is_string()) {
    *keyIt = cly::limits::truncateString(keyIt->get<std::string>(), maxKeyLength);
  }

  auto segIt = object.find("segmentation");
  if (segIt != object.end() && segIt->is_object()) {
    nlohmann::json limited = nlohmann::json::object();
    unsigned int kept = 0;
    for (auto it = segIt->begin(); it != segIt->end(); ++it) {
      if (kept >= maxSegmentationValues) {
        break;
      }
      std::string newKey = cly::limits::truncateString(it.key(), maxKeyLength);
      if (it.value().is_string()) {
        limited[newKey] = cly::limits::truncateString(it.value().get<std::string>(), maxValueSize);
      } else {
        limited[newKey] = it.value();
      }
      ++kept;
    }
    object["segmentation"] = limited;
  }
}
} // namespace cly
