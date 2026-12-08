// The App impact benchmark's app: a desktop app with many screens that shows its first screen at launch, built without
// the SDK and with it. With the SDK it starts the SDK where an app does, before its first screen, with every feature
// that shows nothing: automatic sessions, crash reporting, remote config, location, the view of the first screen, the
// SDK behavior settings and the health check. Its requests go to an HTTP client that answers at once, as a server
// would; the FULL_QUEUE build has no connection, so every request stays stored, and after it reported it fills the
// queue to the 1000 requests the SDK keeps, so that its next launch starts on a full queue.
//
// usage: launch_app DATA_FOLDER
// Prints COUNTLY_LAUNCH {json} lines: when the first screen is ready (system clock, ns since 1970), the time start()
// took, and, a second later, the resident memory.
#include "screens.hpp"

#include <chrono>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>

#if defined(WITH_SDK)
#include "countly.hpp"
#endif

namespace {

/**
 * Nanoseconds since 1970 on the system clock, the one clock the launcher and the app read alike on every system.
 */
long long systemNanoseconds() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

/**
 * A value of /proc/self/status in KB, such as VmRSS, or -1 where there is none.
 *
 * @param key: the field name
 */
long statusKilobytes(const std::string &key) {
  std::ifstream status("/proc/self/status");
  std::string line;
  while (std::getline(status, line)) {
    if (line.compare(0, key.size() + 1, key + ":") == 0) {
      return std::stol(line.substr(key.size() + 1));
    }
  }
  return -1;
}

#if defined(WITH_SDK)
/**
 * Answers every request of the SDK at once as a server would, or fails it in the FULL_QUEUE build.
 */
cly::HTTPResponse answer(bool use_post, const std::string &url, const std::string &data) {
  (void)use_post;
  cly::HTTPResponse response;
#if defined(FULL_QUEUE)
  (void)url;
  (void)data;
  response.success = false;
#else
  response.success = true;
  response.status_code = 200;
  if (url.find("/o/sdk") != std::string::npos && data.find("method=rc") != std::string::npos) {
    response.data = {{"benchmark_key", "value"}, {"benchmark_flag", true}};
  } else if (url.find("/o/sdk") != std::string::npos && data.find("method=sc") != std::string::npos) {
    response.data = nlohmann::json::object();
  } else {
    response.data = {{"result", "Success"}};
  }
  response.body = response.data.dump();
#endif
  return response;
}
#endif
} // namespace

/**
 * Starts the app, shows its first screen, reports and ends.
 */
int main(int argc, char **argv) {
  const std::vector<app::Screen *> screens = app::catalog();
  double sdk_init_ms = 0;

#if defined(WITH_SDK)
  const std::string folder = argc > 1 ? argv[1] : ".";
  const auto sdk_start = std::chrono::steady_clock::now();
  cly::Countly &countly = cly::Countly::getInstance();
  countly.setHTTPClient(answer);
  countly.setDatabasePath(folder + "/countly-launch.db");
  countly.setDeviceID("launch-benchmark-device");
  countly.setMetrics("Linux", "6.8", "launch-benchmark", "1920x1080", "", "1.0");
  countly.enableCrashReporting();
  countly.enableRemoteConfig();
  countly.setLocation("TR", "Istanbul", "41.0082,28.9784", "");
  countly.start("launch-benchmark-app-key", "https://benchmark.invalid", 443, true);
  countly.views().openView(screens.front()->name());
  sdk_init_ms = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - sdk_start).count() / 1000.0;
#else
  (void)argc;
  (void)argv;
#endif

  const std::string first_screen = screens.front()->render();
  std::cout << "COUNTLY_LAUNCH {\"ready_ns\":" << systemNanoseconds() << ",\"sdkInit_ms\":" << sdk_init_ms << ",\"screens\":" << screens.size() << ",\"first\":\"" << first_screen.size() << "\"}" << std::endl;

  // an app keeps running after its first screen; a second later the SDK's start work is in its memory
  std::this_thread::sleep_for(std::chrono::seconds(1));
  std::cout << "COUNTLY_LAUNCH {\"residentSizeLast_kb\":" << statusKilobytes("VmRSS") << ",\"residentSizePeak_kb\":" << statusKilobytes("VmHWM") << "}" << std::endl;

#if defined(WITH_SDK) && defined(FULL_QUEUE)
  for (int request = countly.checkRQSize(); request < 1000; request++) {
    countly.setCustomUserDetails({{"launch", "stored"}, {"index", std::to_string(request)}});
  }
#endif
#if defined(WITH_SDK)
  countly.stop();
#endif
  return 0;
}
