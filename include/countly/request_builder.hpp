#ifndef REQUEST_BUILDER_HPP_
#define REQUEST_BUILDER_HPP_
#include "countly/countly_configuration.hpp"
#include "countly/logger_module.hpp"
#include "nlohmann/json.hpp"
#include <chrono>
#include <map>
#include <memory>
#include <string>

namespace cly {

class RequestBuilder {
private:
  std::shared_ptr<CountlyConfiguration> _configuration;
  std::shared_ptr<LoggerModule> _logger;

public:
  RequestBuilder(std::shared_ptr<CountlyConfiguration> config, std::shared_ptr<LoggerModule> logger);
  ~RequestBuilder();
  static std::string encodeURL(const std::string &data);
  static std::string serializeData(const std::map<std::string, std::string> &data);
  std::string buildRequest(const std::map<std::string, std::string> &data);

  /**
   * Builds a queued request as of the given time: "timestamp", "hour", "dow" and "tz" come from 'when', so that the
   * request for something that happened earlier, such as a native crash sent at the next start, carries its time.
   */
  std::string buildRequest(const std::map<std::string, std::string> &data, std::chrono::system_clock::time_point when);

  /**
   * Builds a request from the given parameters plus the SDK name and version that every
   * request carries, and nothing else: for a request sent at once instead of being queued,
   * such as a remote config or SDK Behavior Settings fetch. buildRequest builds on it.
   */
  std::string buildFetchRequest(const std::map<std::string, std::string> &data);
};
} // namespace cly
#endif
