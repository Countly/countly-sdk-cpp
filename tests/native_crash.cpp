#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#else
#include <dlfcn.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
#endif

#include "countly.hpp"
#include "doctest.h"
#include "native_crash.hpp"
#include "nlohmann/json.hpp"
#include "test_utils.hpp"

using namespace cly;
using namespace test_utils;
using json = nlohmann::json;

namespace {
const char *const DUMP_DIRECTORY = "native-crash-dumps";

/**
 * Creates the dump directory when it is missing and deletes every file the tests put in it.
 */
void resetDumpDirectory() {
#ifdef _WIN32
  _mkdir(DUMP_DIRECTORY);
#else
  mkdir(DUMP_DIRECTORY, S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH);
#endif
  for (const std::string &dump : native_crash::listDumpFiles(DUMP_DIRECTORY)) {
    native_crash::removeFile(dump);
  }
  for (const char *name : {"notes.txt", "marker.txt", "link.dmp"}) {
    native_crash::removeFile(std::string(DUMP_DIRECTORY) + "/" + name);
  }
}

std::string pathInDumpDirectory(const std::string &name) { return std::string(DUMP_DIRECTORY) + "/" + name; }

void writeFile(const std::string &path, const std::string &content) {
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  REQUIRE(file.good());
  file.write(content.data(), static_cast<std::streamsize>(content.size()));
  file.close();
  REQUIRE_FALSE(file.fail());
}

bool fileExists(const std::string &path) { return native_crash::fileSize(path) >= 0; }

/**
 * Creates a file link at 'link' to 'target', a path relative to the directory of the link. Returns false where the
 * system does not let this process create a link, as Windows without administrator rights or Developer Mode.
 */
bool createFileLink(const std::string &link, const std::string &target) {
#ifdef _WIN32
  typedef BOOLEAN(WINAPI * CreateLinkFunction)(LPCWSTR, LPCWSTR, DWORD);
  const CreateLinkFunction createLink = reinterpret_cast<CreateLinkFunction>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "CreateSymbolicLinkW")));
  // 0x2 is SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
  return createLink != nullptr && createLink(native_crash::widen(link).c_str(), native_crash::widen(target).c_str(), 0x2) != 0;
#else
  return symlink(target.c_str(), link.c_str()) == 0;
#endif
}

/**
 * Whether a file or a link exists at the path, without following a link.
 */
bool linkExists(const std::string &path) {
#ifdef _WIN32
  return GetFileAttributesW(native_crash::widen(path).c_str()) != INVALID_FILE_ATTRIBUTES;
#else
  // cppcheck-suppress y2038-unsafe-call ; only the existence is read, no time field
  struct stat status = {};
  // cppcheck-suppress y2038-unsafe-call ; only the existence is read, no time field
  return lstat(path.c_str(), &status) == 0;
#endif
}

/**
 * Bytes that look like a minidump: the signature and a header without streams and without a crash time, then binary
 * data with line breaks and zero bytes.
 */
std::string fakeDump(size_t size) {
  std::string dump("MDMP\x93\xa7\x00\x00", 8);
  dump.append(24, '\0');
  for (size_t index = dump.size(); index < size; index++) {
    dump.push_back(static_cast<char>((index * 31) % 256));
  }
  dump.resize(size);
  return dump;
}

/**
 * Appends a 32-bit number in little-endian byte order, the byte order of a minidump.
 */
void appendUInt32(std::string &bytes, uint32_t value) {
  for (int shift = 0; shift < 32; shift += 8) {
    bytes.push_back(static_cast<char>((value >> shift) & 0xFF));
  }
}

/**
 * A minidump with the given crash time in seconds in its header and the given streams, each a stream type and its data.
 */
std::string minidump(uint32_t crashSeconds, const std::vector<std::pair<uint32_t, std::string>> &streams) {
  std::string dump("MDMP\x93\xa7\x00\x00", 8);
  appendUInt32(dump, static_cast<uint32_t>(streams.size()));
  appendUInt32(dump, 32);
  appendUInt32(dump, 0);
  appendUInt32(dump, crashSeconds);
  appendUInt32(dump, 0);
  appendUInt32(dump, 0);
  uint32_t location = static_cast<uint32_t>(32 + 12 * streams.size());
  for (const std::pair<uint32_t, std::string> &stream : streams) {
    appendUInt32(dump, stream.first);
    appendUInt32(dump, static_cast<uint32_t>(stream.second.size()));
    appendUInt32(dump, location);
    location += static_cast<uint32_t>(stream.second.size());
  }
  for (const std::pair<uint32_t, std::string> &stream : streams) {
    dump += stream.second;
  }
  return dump;
}

std::string base64Decode(const std::string &text) {
  static const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string bytes;
  unsigned int buffer = 0;
  int bits = 0;
  bool valid = true;
  for (char character : text) {
    if (character == '=') {
      break;
    }
    const std::string::size_type value = alphabet.find(character);
    valid = valid && value != std::string::npos;
    buffer = (buffer << 6) | static_cast<unsigned int>(value);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      bytes.push_back(static_cast<char>((buffer >> bits) & 0xFF));
    }
  }
  REQUIRE(valid);
  return bytes;
}

Countly &prepareNativeCrashes(Countly &countly, bool withDumpDirectory = true) {
  countly.setHTTPClient(fakeSendHTTP);
  countly.disableHealthCheck();
  countly.disableSDKBehaviorSettingsUpdates();
  countly.enableManualSessionControl();
  countly.enableImmediateRequestOnStop();
  countly.setUpdateInterval(600000);
  countly.setDeviceID(COUNTLY_TEST_DEVICE_ID);
  countly.setLogger(captureLog);
  countly.setMetrics("", "", "Test PC", "1920x1080", "", "2.0");
  if (withDumpDirectory) {
    countly.setCrashDumpDirectory(DUMP_DIRECTORY);
  }
  return countly;
}

Countly &prepareDefaultInstance() {
  clearSDK();
  clearCapturedLogs();
  resetDumpDirectory();
  return prepareNativeCrashes(Countly::getInstance());
}

void startNativeCrashes(Countly &countly) { countly.start(COUNTLY_TEST_APP_KEY, COUNTLY_TEST_HOST, COUNTLY_TEST_PORT); }

std::vector<json> sentCrashes(Countly &countly) {
  countly.processRQDebug();
  std::vector<json> crashes;
  for (size_t index = 0; index < http_call_queue.size(); index++) {
    HTTPCall call = http_call_queue.at(index);
    if (call.data.count("crash")) {
      crashes.push_back(json::parse(call.data["crash"]));
    }
  }
  return crashes;
}

/**
 * The parameters of every crash request that the SDK sent.
 */
// cppcheck-suppress misra-c2012-12.3 ; the comma separates template arguments, it is no comma operator
std::vector<std::map<std::string, std::string>> sentCrashRequests(Countly &countly) {
  countly.processRQDebug();
  // cppcheck-suppress misra-c2012-12.3 ; the comma separates template arguments, it is no comma operator
  std::vector<std::map<std::string, std::string>> requests;
  for (size_t index = 0; index < http_call_queue.size(); index++) {
    HTTPCall call = http_call_queue.at(index);
    if (call.data.count("crash")) {
      requests.push_back(call.data);
    }
  }
  return requests;
}

/**
 * The current time in milliseconds since the epoch, the unit of the "timestamp" parameter.
 */
long long nowMilliseconds() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

std::string dumpWithContext(const json &context) {
  const std::string block = native_crash::encodeContextBlock(context.dump());
  REQUIRE_FALSE(block.empty());
  return fakeDump(300) + block + fakeDump(200);
}

/**
 * Makes a dump that the SDK can read but not delete: a read-only file on Windows, a dump directory without write
 * permission elsewhere. The destructor makes the dump deletable again.
 */
class UndeletableDump {
public:
  explicit UndeletableDump(const std::string &path) : dumpPath(path) { setDeletable(false); }
  ~UndeletableDump() { setDeletable(true); }
  UndeletableDump(const UndeletableDump &) = delete;
  UndeletableDump &operator=(const UndeletableDump &) = delete;

  /**
   * Makes the dump deletable, or not deletable.
   */
  void setDeletable(bool deletable) {
#ifdef _WIN32
    (void)SetFileAttributesW(native_crash::widen(dumpPath).c_str(), deletable ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY);
#else
    (void)chmod(DUMP_DIRECTORY, deletable ? (S_IRWXU | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH) : (S_IRUSR | S_IXUSR | S_IRGRP | S_IXGRP | S_IROTH | S_IXOTH)); // Flawfinder: ignore
#endif
  }

private:
  std::string dumpPath;
};
} // namespace

TEST_CASE("A dump in the crash dump directory is sent at start as an unhandled native crash, and the file is deleted") {
  Countly &countly = prepareDefaultInstance();
  const std::string dump = fakeDump(5000);
  writeFile(pathInDumpDirectory("first.dmp"), dump);
  countly.setCustomCrashSegmentation({{"build", "nightly"}});
  startNativeCrashes(countly);
  const std::string viewId = countly.views().openView("Home");
  (void)viewId;

  std::vector<json> crashes = sentCrashes(countly);
  REQUIRE(crashes.size() == 1);
  const json &crash = crashes[0];
  CHECK(crash["_native_cpp"] == true);
  CHECK(crash["_nonfatal"] == false);
  CHECK(base64Decode(crash["_error"].get<std::string>()) == dump);
  CHECK(crash["_app_version"] == "2.0");
  CHECK(crash["_device"] == "Test PC");
  CHECK(crash["_os"] == countly.PlatformName());
  CHECK(crash["_custom"] == json({{"build", "nightly"}}));
  CHECK(crash["_logs"] == "");
  for (const char *moment : {"_cvid", "_view", "_ram_current", "_disk_current", "_bat", "_run", "_orientation", "_online", "_muted", "_background"}) {
    CHECK_FALSE(crash.contains(moment));
  }
  CHECK_FALSE(fileExists(pathInDumpDirectory("first.dmp")));
}

TEST_CASE("Every dump is sent, one crash report each") {
  Countly &countly = prepareDefaultInstance();
  writeFile(pathInDumpDirectory("a.dmp"), fakeDump(100));
  writeFile(pathInDumpDirectory("B.DMP"), fakeDump(200));
  startNativeCrashes(countly);
  CHECK(sentCrashes(countly).size() == 2);
  CHECK(native_crash::listDumpFiles(DUMP_DIRECTORY).empty());
}

TEST_CASE("Native crash dumps are never cut by the internal limits, also not after the crash filter") {
  Countly &countly = prepareDefaultInstance();
  countly.setMaxStackTraceLineLength(10);
  countly.setMaxStackTraceLinesPerThread(1);
  countly.setCrashFilterCallback([](CrashData &crash) {
    crash.crashSegmentation["filtered"] = "yes";
    return false;
  });
  const std::string dump = fakeDump(20000);
  writeFile(pathInDumpDirectory("big.dmp"), dump);
  startNativeCrashes(countly);

  std::vector<json> crashes = sentCrashes(countly);
  REQUIRE(crashes.size() == 1);
  CHECK(base64Decode(crashes[0]["_error"].get<std::string>()) == dump);
  CHECK(crashes[0]["_custom"]["filtered"] == "yes");
  CHECK(crashes[0]["_ob"] == 8);
}

TEST_CASE("The crash filter sees the native crash and can drop it; a dropped dump is deleted") {
  Countly &countly = prepareDefaultInstance();
  bool sawNativeCrash = false;
  countly.setCrashFilterCallback([&sawNativeCrash](CrashData &crash) {
    sawNativeCrash = crash.fatal && crash.stackTrace.compare(0, 4, "TURN") == 0;
    return true;
  });
  writeFile(pathInDumpDirectory("dropped.dmp"), fakeDump(100));
  startNativeCrashes(countly);
  CHECK(sawNativeCrash);
  CHECK(sentCrashes(countly).empty());
  CHECK_FALSE(fileExists(pathInDumpDirectory("dropped.dmp")));
}

TEST_CASE("The crash filter can tell a native crash dump from a crash that the app records") {
  Countly &countly = prepareDefaultInstance();
  std::vector<bool> nativeFlags;
  countly.setCrashFilterCallback([&nativeFlags](CrashData &crash) {
    nativeFlags.push_back(crash.nativeCrash);
    return true;
  });
  writeFile(pathInDumpDirectory("native.dmp"), fakeDump(100));
  startNativeCrashes(countly);
  countly.crash().recordException("a crash of the app", "at main()", true, {});
  CHECK(nativeFlags == std::vector<bool>({true, false}));
}

TEST_CASE("Without the crashes consent, a dump is deleted without being sent") {
  Countly &countly = prepareDefaultInstance();
  countly.setRequiresConsent(true);
  countly.setConsentEnabled({consent::SESSIONS});
  writeFile(pathInDumpDirectory("no-consent.dmp"), fakeDump(100));
  startNativeCrashes(countly);
  CHECK(sentCrashes(countly).empty());
  CHECK_FALSE(fileExists(pathInDumpDirectory("no-consent.dmp")));
}

TEST_CASE("With the crashes consent given at start, a dump is sent") {
  Countly &countly = prepareDefaultInstance();
  countly.setRequiresConsent(true);
  countly.setConsentEnabled({consent::CRASHES});
  writeFile(pathInDumpDirectory("consent.dmp"), fakeDump(100));
  startNativeCrashes(countly);
  CHECK(sentCrashes(countly).size() == 1);
}

TEST_CASE("Other files stay in the directory, and an empty dump is deleted with a warning") {
  Countly &countly = prepareDefaultInstance();
  writeFile(pathInDumpDirectory("notes.txt"), "keep me");
  writeFile(pathInDumpDirectory("empty.dmp"), "");
  startNativeCrashes(countly);
  CHECK(sentCrashes(countly).empty());
  CHECK(fileExists(pathInDumpDirectory("notes.txt")));
  CHECK_FALSE(fileExists(pathInDumpDirectory("empty.dmp")));
  CHECK(capturedLogContains("is empty"));
}

TEST_CASE("A dump larger than 10 MB is deleted without being sent, with an error") {
  Countly &countly = prepareDefaultInstance();
  writeFile(pathInDumpDirectory("huge.dmp"), fakeDump(static_cast<size_t>(native_crash::MAX_DUMP_BYTES) + 1));
  startNativeCrashes(countly);
  CHECK(sentCrashes(countly).empty());
  CHECK_FALSE(fileExists(pathInDumpDirectory("huge.dmp")));
  CHECK(capturedLogContains("larger than"));
}

TEST_CASE("A dump of exactly 10 MB is sent") {
  Countly &countly = prepareDefaultInstance();
  writeFile(pathInDumpDirectory("limit.dmp"), fakeDump(static_cast<size_t>(native_crash::MAX_DUMP_BYTES)));
  startNativeCrashes(countly);
  CHECK(sentCrashes(countly).size() == 1);
}

TEST_CASE("The process environment and command line of a Linux dump are overwritten before it is sent, and every other byte stays") {
  Countly &countly = prepareDefaultInstance();
  const std::string cpuInfo = "processor\t: 0\n";
  const std::string commandLine = std::string("./app") + '\0' + "--token=secret-of-the-command-line" + '\0';
  const std::string environment = std::string("API_TOKEN=secret-of-the-environment") + '\0' + "PATH=/usr/bin" + '\0';
  // the stream types of the Linux CPU information, command line and environment in a minidump
  writeFile(pathInDumpDirectory("linux.dmp"), minidump(0, {{0x47670003, cpuInfo}, {0x47670006, commandLine}, {0x47670007, environment}}));
  startNativeCrashes(countly);

  std::vector<json> crashes = sentCrashes(countly);
  REQUIRE(crashes.size() == 1);
  const std::string sent = base64Decode(crashes[0]["_error"].get<std::string>());
  CHECK(sent == minidump(0, {{0x47670003, cpuInfo}, {0x47670006, std::string(commandLine.size(), '\0')}, {0x47670007, std::string(environment.size(), '\0')}}));
  CHECK(sent.find("secret-of-the") == std::string::npos);
}

TEST_CASE("A native crash is sent with the time of the crash that the dump's header holds") {
  SUBCASE("a dump with a crash time") {
    Countly &countly = prepareDefaultInstance();
    writeFile(pathInDumpDirectory("dated.dmp"), minidump(1700000000, {}));
    startNativeCrashes(countly);

    // cppcheck-suppress misra-c2012-12.3 ; the comma separates template arguments, it is no comma operator
    std::vector<std::map<std::string, std::string>> requests = sentCrashRequests(countly);
    REQUIRE(requests.size() == 1);
    CHECK(requests[0]["timestamp"] == "1700000000000");
    const std::tm local = cly::utils::localTime(static_cast<std::time_t>(1700000000));
    CHECK(requests[0]["hour"] == std::to_string(local.tm_hour));
    CHECK(requests[0]["dow"] == std::to_string(local.tm_wday));
  }

  SUBCASE("a dump without a crash time, or with one later than now, is sent with the current time") {
    Countly &countly = prepareDefaultInstance();
    const long long before = nowMilliseconds();
    writeFile(pathInDumpDirectory("undated.dmp"), minidump(0, {}));
    writeFile(pathInDumpDirectory("future.dmp"), minidump(static_cast<uint32_t>(before / 1000 + 10 * 24 * 3600), {}));
    startNativeCrashes(countly);

    // cppcheck-suppress misra-c2012-12.3 ; the comma separates template arguments, it is no comma operator
    std::vector<std::map<std::string, std::string>> requests = sentCrashRequests(countly);
    const long long after = nowMilliseconds();
    REQUIRE(requests.size() == 2);
    for (std::map<std::string, std::string> &request : requests) {
      const long long timestamp = std::stoll(request["timestamp"]);
      CHECK(timestamp >= before);
      CHECK(timestamp <= after);
    }
  }
}

TEST_CASE("While the server's crash tracking setting is off, dumps stay for a later start") {
  Countly &countly = prepareDefaultInstance();
  countly.setSDKBehaviorSettings("{\"crt\":false}");
  writeFile(pathInDumpDirectory("later.dmp"), fakeDump(100));
  startNativeCrashes(countly);
  CHECK(sentCrashes(countly).empty());
  CHECK(fileExists(pathInDumpDirectory("later.dmp")));
}

TEST_CASE("Only the default instance handles native crashes") {
  clearSDK();
  clearCapturedLogs();
  resetDumpDirectory();
  writeFile(pathInDumpDirectory("default-only.dmp"), fakeDump(100));
  Countly &named = Countly::createInstance("second");
  prepareNativeCrashes(named);
  named.enableCrashReporting();
  named.setDatabasePath("native-crash-second.db");
  named.start(COUNTLY_TEST_APP_KEY, COUNTLY_TEST_HOST, COUNTLY_TEST_PORT);
  CHECK(sentCrashes(named).empty());
  CHECK(fileExists(pathInDumpDirectory("default-only.dmp")));
  CHECK(capturedLogContains("only the default instance"));
  CHECK_FALSE(native_crash::isHandlerInstalled());
  Countly::destroyInstance("second");
  std::remove("native-crash-second.db");
}

TEST_CASE("The app version and breadcrumbs saved in the dump at crash time win over the current values") {
  Countly &countly = prepareDefaultInstance();
  writeFile(pathInDumpDirectory("context.dmp"), dumpWithContext({{"m", {{"_app_version", "1.0"}, {"_os", "TestOS"}}}, {"l", {"opened settings", "pressed save"}}}));
  startNativeCrashes(countly);
  std::vector<json> crashes = sentCrashes(countly);
  REQUIRE(crashes.size() == 1);
  CHECK(crashes[0]["_app_version"] == "1.0");
  CHECK(crashes[0]["_os"] == "TestOS");
  CHECK(crashes[0]["_device"] == "Test PC");
  CHECK(crashes[0]["_logs"] == "opened settings\npressed save\n");
}

TEST_CASE("A damaged context block in the dump is ignored, and the current values are used") {
  Countly &countly = prepareDefaultInstance();
  std::string dump = dumpWithContext({{"m", {{"_app_version", "1.0"}}}, {"l", {"opened settings"}}});
  const std::string::size_type payload = dump.find("opened settings");
  REQUIRE(payload != std::string::npos);
  dump[payload] = 'O';
  writeFile(pathInDumpDirectory("damaged.dmp"), dump);
  startNativeCrashes(countly);
  std::vector<json> crashes = sentCrashes(countly);
  REQUIRE(crashes.size() == 1);
  CHECK(crashes[0]["_app_version"] == "2.0");
  CHECK(crashes[0]["_logs"] == "");
}

TEST_CASE("Only the device metrics of the dump's context block go into the report") {
  Countly &countly = prepareDefaultInstance();
  writeFile(pathInDumpDirectory("fields.dmp"), dumpWithContext({{"m", {{"_app_version", "1.0"}, {"_name", "from the dump"}, {"_run", "5"}}}, {"l", json::array()}}));
  startNativeCrashes(countly);
  std::vector<json> crashes = sentCrashes(countly);
  REQUIRE(crashes.size() == 1);
  CHECK(crashes[0]["_app_version"] == "1.0");
  CHECK_FALSE(crashes[0].contains("_name"));
  CHECK_FALSE(crashes[0].contains("_run"));
}

TEST_CASE("A link that has the name of a dump is neither sent nor deleted") {
  Countly &countly = prepareDefaultInstance();
  const std::string target = "native-crash-link-target.txt";
  writeFile(target, "the content of another file");
  const std::string link = pathInDumpDirectory("link.dmp");
#ifdef _WIN32
  const bool created = createFileLink(link, "..\\" + target);
#else
  const bool created = createFileLink(link, "../" + target);
#endif
  if (created) {
    startNativeCrashes(countly);
    CHECK(sentCrashes(countly).empty());
    CHECK(linkExists(link));
  } else {
    MESSAGE("this system does not let the test create a file link, so the case is not checked");
  }
  native_crash::removeFile(link);
  native_crash::removeFile(target);
}

TEST_CASE("A dump that another process holds is neither sent nor deleted, so that processes that share the directory send it once") {
  Countly &countly = prepareDefaultInstance();
  const std::string busy = pathInDumpDirectory("busy.dmp");
  writeFile(busy, fakeDump(100));
  {
    native_crash::DumpClaim otherProcess;
    REQUIRE(otherProcess.claim(busy) == native_crash::DumpClaim::Result::CLAIMED);
    startNativeCrashes(countly);
    CHECK(sentCrashes(countly).empty());
    CHECK(linkExists(busy));
    CHECK(capturedLogContains("another process holds the native crash dump"));
    CHECK_FALSE(capturedLogContains("can't be opened"));
  }
  native_crash::removeFile(busy);
}

TEST_CASE("A dump that the SDK can't delete stays and is not sent, so that no start sends it again, and it is sent once when it can be deleted") {
#ifndef _WIN32
  if (geteuid() == 0) {
    MESSAGE("root deletes the files of a directory without write permission too, so the case is not checked");
    return;
  }
#endif
  Countly &countly = prepareDefaultInstance();
  const std::string path = pathInDumpDirectory("undeletable.dmp");
  writeFile(path, fakeDump(100));
  UndeletableDump undeletable(path);
  startNativeCrashes(countly);
  CHECK(sentCrashes(countly).empty());
  CHECK(fileExists(path));
  CHECK(capturedLogContains("can't be deleted, so it is not sent"));

  undeletable.setDeletable(true);
  clearSDK();
  clearCapturedLogs();
  Countly &nextStart = prepareNativeCrashes(Countly::getInstance());
  startNativeCrashes(nextStart);
  CHECK(sentCrashes(nextStart).size() == 1);
  CHECK_FALSE(fileExists(path));
}

TEST_CASE("A dump claim is refused while another claim holds the dump, and deleting through the claim removes the file") {
  resetDumpDirectory();
  const std::string path = pathInDumpDirectory("claimed.dmp");
  writeFile(path, fakeDump(300));
  native_crash::DumpClaim first;
  REQUIRE(first.claim(path) == native_crash::DumpClaim::Result::CLAIMED);
  native_crash::DumpClaim second;
  CHECK(second.claim(path) == native_crash::DumpClaim::Result::TAKEN);
  CHECK(first.size() == 300);
  std::string content;
  CHECK(first.readAll(content));
  CHECK(content == fakeDump(300));
  CHECK(first.remove());
  CHECK_FALSE(linkExists(path));
  // for a process that listed the directory before the delete, the dump is taken, not broken
  CHECK(second.claim(path) == native_crash::DumpClaim::Result::TAKEN);
}

TEST_CASE("A dump claim refuses a directory with the name of a dump as a file that can't be opened") {
  resetDumpDirectory();
  const std::string path = pathInDumpDirectory("folder.dmp");
#ifdef _WIN32
  _mkdir(path.c_str());
#else
  mkdir(path.c_str(), S_IRWXU);
#endif
  native_crash::DumpClaim claim;
  CHECK(claim.claim(path) == native_crash::DumpClaim::Result::NOT_OPENED);
  CHECK(claim.size() == -1);
#ifdef _WIN32
  _rmdir(path.c_str());
#else
  rmdir(path.c_str());
#endif
}

TEST_CASE("With the request queue in memory, start() warns that a native crash can be lost") {
  Countly &countly = prepareDefaultInstance();
  startNativeCrashes(countly);
  CHECK(capturedLogContains("lost when the app ends before its request is sent"));
}

#ifdef COUNTLY_USE_SQLITE
TEST_CASE("With the request queue in a database, start() gives no warning about lost native crashes") {
  Countly &countly = prepareDefaultInstance();
  countly.setDatabasePath("native-crash-storage.db");
  startNativeCrashes(countly);
  CHECK_FALSE(capturedLogContains("lost when the app ends before its request is sent"));
  clearSDK();
  std::remove("native-crash-storage.db");
}
#endif

TEST_CASE("A context block holds a payload up to its size and refuses a larger one") {
  CHECK_FALSE(native_crash::encodeContextBlock(std::string(native_crash::maxContextPayload(), 'a')).empty());
  CHECK(native_crash::encodeContextBlock(std::string(native_crash::maxContextPayload() + 1, 'a')).empty());
  std::string payload;
  CHECK(native_crash::findContextPayload(fakeDump(50) + native_crash::encodeContextBlock("{\"m\":{}}"), payload));
  CHECK(payload == "{\"m\":{}}");
  CHECK_FALSE(native_crash::findContextPayload(fakeDump(500), payload));
}

TEST_CASE("Base64 encoding follows the standard alphabet and padding") {
  CHECK(native_crash::base64Encode("") == "");
  CHECK(native_crash::base64Encode("f") == "Zg==");
  CHECK(native_crash::base64Encode("fo") == "Zm8=");
  CHECK(native_crash::base64Encode("foo") == "Zm9v");
  CHECK(native_crash::base64Encode(std::string("\xfb\xff\x00", 3)) == "+/8A");
}

TEST_CASE("enableCrashReporting without a crash dump directory gives a warning at start") {
  SUBCASE("without a directory, start() warns that no native crash is captured") {
    clearSDK();
    clearCapturedLogs();
    Countly &countly = prepareNativeCrashes(Countly::getInstance(), false);
    countly.enableCrashReporting();
    startNativeCrashes(countly);
    CHECK(capturedLogContains("no crash dump directory is set"));
    CHECK_FALSE(native_crash::isHandlerInstalled());
  }
  SUBCASE("with a directory, no such warning") {
    Countly &countly = prepareDefaultInstance();
    countly.enableCrashReporting();
    startNativeCrashes(countly);
    CHECK_FALSE(capturedLogContains("no crash dump directory is set"));
  }
}

#ifndef COUNTLY_USE_BREAKPAD
TEST_CASE("enableCrashReporting in a build without a crash handler logs a warning, and dumps are still sent") {
  Countly &countly = prepareDefaultInstance();
  countly.enableCrashReporting();
  writeFile(pathInDumpDirectory("still-sent.dmp"), fakeDump(100));
  startNativeCrashes(countly);
  CHECK(capturedLogContains("COUNTLY_USE_BREAKPAD"));
  CHECK_FALSE(native_crash::isHandlerInstalled());
  CHECK(sentCrashes(countly).size() == 1);
}
#else
TEST_CASE("The crash handler follows enableCrashReporting, the crashes consent and the server's settings") {
  SUBCASE("not installed without enableCrashReporting") {
    Countly &countly = prepareDefaultInstance();
    startNativeCrashes(countly);
    CHECK_FALSE(native_crash::isHandlerInstalled());
  }
  SUBCASE("installed at start, removed at stop") {
    Countly &countly = prepareDefaultInstance();
    countly.enableCrashReporting();
    startNativeCrashes(countly);
    CHECK(native_crash::isHandlerInstalled());
    countly.stop();
    CHECK_FALSE(native_crash::isHandlerInstalled());
  }
  SUBCASE("removed with the crashes consent and installed again when it is given") {
    Countly &countly = prepareDefaultInstance();
    countly.setRequiresConsent(true);
    countly.setConsentEnabled({consent::CRASHES});
    countly.enableCrashReporting();
    startNativeCrashes(countly);
    CHECK(native_crash::isHandlerInstalled());
    countly.removeConsent({consent::CRASHES});
    CHECK_FALSE(native_crash::isHandlerInstalled());
    countly.giveConsent({consent::CRASHES});
    CHECK(native_crash::isHandlerInstalled());
  }
  SUBCASE("the server's acr turns it off") {
    Countly &countly = prepareDefaultInstance();
    countly.setSDKBehaviorSettings("{\"acr\":false}");
    countly.enableCrashReporting();
    startNativeCrashes(countly);
    CHECK_FALSE(native_crash::isHandlerInstalled());
  }
  SUBCASE("the server's acr turns it on") {
    Countly &countly = prepareDefaultInstance();
    countly.setSDKBehaviorSettings("{\"acr\":true}");
    startNativeCrashes(countly);
    CHECK(native_crash::isHandlerInstalled());
  }
  SUBCASE("the server's crt turns it off") {
    Countly &countly = prepareDefaultInstance();
    countly.setSDKBehaviorSettings("{\"crt\":false}");
    countly.enableCrashReporting();
    startNativeCrashes(countly);
    CHECK_FALSE(native_crash::isHandlerInstalled());
  }
  SUBCASE("a missing directory is an error") {
    clearSDK();
    clearCapturedLogs();
    Countly &countly = prepareNativeCrashes(Countly::getInstance());
    countly.setCrashDumpDirectory("native-crash-dumps-missing");
    countly.enableCrashReporting();
    startNativeCrashes(countly);
    CHECK_FALSE(native_crash::isHandlerInstalled());
    CHECK(capturedLogContains("native-crash-dumps-missing"));
  }
  clearSDK();
  CHECK_FALSE(native_crash::isHandlerInstalled());
}

namespace {
/**
 * Whether the SDK's library makes the name available to other code. Always false for a static build.
 */
bool countlyLibraryExports(const char *name) {
#ifdef _WIN32
  const HMODULE library = GetModuleHandleA(COUNTLY_LIBRARY_FILE_NAME);
  return library != nullptr && GetProcAddress(library, name) != nullptr;
#else
  return dlsym(RTLD_DEFAULT, name) != nullptr;
#endif
}
} // namespace

TEST_CASE("The SDK's library makes none of Breakpad's names available, so an app's own Breakpad stays apart") {
#if defined(_MSC_VER)
  CHECK_FALSE(countlyLibraryExports("??1ExceptionHandler@google_breakpad@@QEAA@XZ"));
#else
  CHECK_FALSE(countlyLibraryExports("_ZN15google_breakpad16ExceptionHandlerD1Ev"));
#endif
#ifndef _WIN32
  CHECK_FALSE(countlyLibraryExports("my_strlen"));
  CHECK_FALSE(countlyLibraryExports("_Z10CreateGUIDP6MDGUID"));
#endif
}

TEST_CASE("The crash handler keeps the directory of its first start, and another directory is refused with an error") {
  Countly &first = prepareDefaultInstance();
  first.enableCrashReporting();
  startNativeCrashes(first);
  REQUIRE(native_crash::isHandlerInstalled());
  clearSDK();
  clearCapturedLogs();

  const char *const otherDirectory = "native-crash-dumps-other";
#ifdef _WIN32
  _mkdir(otherDirectory);
#else
  mkdir(otherDirectory, S_IRWXU);
#endif
  Countly &countly = prepareNativeCrashes(Countly::getInstance());
  countly.setCrashDumpDirectory(otherDirectory);
  countly.enableCrashReporting();
  startNativeCrashes(countly);
  CHECK_FALSE(native_crash::isHandlerInstalled());
  CHECK(capturedLogContains("can't move to another directory"));
  clearSDK();
#ifdef _WIN32
  _rmdir(otherDirectory);
#else
  rmdir(otherDirectory);
#endif
}

namespace {
#ifdef _WIN32
LONG WINAPI laterFilter(EXCEPTION_POINTERS *) { return EXCEPTION_CONTINUE_SEARCH; }
#else
void laterSignalHandler(int, siginfo_t *, void *) {}
#endif
} // namespace

TEST_CASE("A crash handler that other code installs after start() stays when the SDK's handler is turned off") {
  Countly &countly = prepareDefaultInstance();
  countly.enableCrashReporting();
  startNativeCrashes(countly);
  REQUIRE(native_crash::isHandlerInstalled());
#ifdef _WIN32
  const LPTOP_LEVEL_EXCEPTION_FILTER before = SetUnhandledExceptionFilter(laterFilter);
  countly.stop();
  const LPTOP_LEVEL_EXCEPTION_FILTER after = SetUnhandledExceptionFilter(before);
  CHECK(after == laterFilter);
#else
  struct sigaction later = {};
  later.sa_sigaction = laterSignalHandler;
  later.sa_flags = SA_SIGINFO;
  struct sigaction before = {};
  REQUIRE(sigaction(SIGSEGV, &later, &before) == 0);
  countly.stop();
  struct sigaction after = {};
  REQUIRE(sigaction(SIGSEGV, &before, &after) == 0);
  CHECK(after.sa_sigaction == laterSignalHandler);
#endif
  CHECK_FALSE(native_crash::isHandlerInstalled());
  clearSDK();
}

TEST_CASE("With high breadcrumb limits, breadcrumbs stay fast and the context block keeps the newest that fit") {
  Countly &countly = prepareDefaultInstance();
  countly.setMaxBreadcrumbCount(1000);
  countly.setMaxValueSize(1000);
  countly.enableCrashReporting();
  startNativeCrashes(countly);
  REQUIRE(native_crash::isHandlerInstalled());

  const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
  int added = 0;
  for (; added < 1000 && std::chrono::steady_clock::now() < deadline; added++) {
    std::string breadcrumb = "crumb-" + std::to_string(added) + "-";
    breadcrumb.resize(1000, 'x');
    countly.crash().addBreadcrumb(breadcrumb);
  }
  CHECK(added == 1000);

  std::string payload;
  REQUIRE(native_crash::findContextPayload(native_crash::contextBlock(), payload));
  const json context = json::parse(payload);
  REQUIRE(context["l"].is_array());
  const size_t kept = context["l"].size();
  REQUIRE(kept > 0);
  for (size_t index = 0; index < kept; index++) {
    const std::string expectedStart = "crumb-" + std::to_string(added - static_cast<int>(kept) + static_cast<int>(index)) + "-";
    CHECK(context["l"][index].get<std::string>().compare(0, expectedStart.size(), expectedStart) == 0);
  }
  // one more breadcrumb, 1,002 bytes as a JSON string plus a comma, would not fit
  CHECK(payload.size() + 1003 > native_crash::maxContextPayload());
  clearSDK();
}

namespace {
/**
 * Starts the crash helper with the given mode and waits until it ends. Returns the exit code on Windows and the wait
 * status on POSIX systems.
 */
long long spawnCrashHelper(const std::string &mode) {
  const std::string marker = pathInDumpDirectory("marker.txt");
#ifdef _WIN32
  const std::string command = std::string("\"") + COUNTLY_CRASH_HELPER_PATH + "\" " + DUMP_DIRECTORY + " " + mode + " " + marker;
  STARTUPINFOA startup = {};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process = {};
  std::vector<char> line(command.begin(), command.end());
  line.push_back('\0');
  REQUIRE(CreateProcessA(nullptr, line.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process));
  WaitForSingleObject(process.hProcess, 60000);
  DWORD code = 0;
  GetExitCodeProcess(process.hProcess, &code);
  CloseHandle(process.hProcess);
  CloseHandle(process.hThread);
  return static_cast<long long>(code);
#else
  std::vector<std::string> arguments = {COUNTLY_CRASH_HELPER_PATH, DUMP_DIRECTORY, mode, marker};
  std::vector<char *> argv;
  for (std::string &argument : arguments) {
    argv.push_back(&argument[0]);
  }
  argv.push_back(nullptr);
  pid_t child = 0;
  REQUIRE(posix_spawn(&child, COUNTLY_CRASH_HELPER_PATH, nullptr, nullptr, argv.data(), environ) == 0);
  int status = 0;
  REQUIRE(waitpid(child, &status, 0) == child);
  return status;
#endif
}

/**
 * Runs the crash helper, which starts the SDK with the crash handler, adds breadcrumbs and crashes in the given way.
 * Returns how the helper ended: the signal on POSIX systems, the exit code on Windows.
 */
long long runCrashHelper(const std::string &mode) {
#ifdef _WIN32
  return spawnCrashHelper(mode);
#else
  const int status = static_cast<int>(spawnCrashHelper(mode));
  REQUIRE(WIFSIGNALED(status));
  return WTERMSIG(status);
#endif
}

/**
 * Runs the crash helper in a mode that ends without a crash and returns its exit code.
 */
long long runHelperToExit(const std::string &mode) {
#ifdef _WIN32
  return spawnCrashHelper(mode);
#else
  const int status = static_cast<int>(spawnCrashHelper(mode));
  REQUIRE(WIFEXITED(status));
  return WEXITSTATUS(status);
#endif
}

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
/**
 * Reads the little-endian number of 'size' bytes at 'offset' of the dump, 0 when the dump is too short.
 */
uint64_t readNumber(const std::string &dump, uint64_t offset, int size) {
  if (offset + static_cast<uint64_t>(size) > dump.size()) {
    return 0;
  }
  uint64_t value = 0;
  for (int index = size - 1; index >= 0; index--) {
    value = (value << 8) | static_cast<unsigned char>(dump[static_cast<size_t>(offset) + static_cast<size_t>(index)]);
  }
  return value;
}

/**
 * The lower-case file name of the module that holds the instruction pointer of the crashed thread's context in a 64-bit
 * Windows minidump, empty when no module holds it.
 */
std::string crashedModuleName(const std::string &dump) {
  const uint64_t streams = readNumber(dump, 8, 4);
  const uint64_t directory = readNumber(dump, 12, 4);
  uint64_t instruction = 0;
  uint64_t modules = 0;
  for (uint64_t index = 0; index < streams; index++) {
    const uint64_t type = readNumber(dump, directory + index * 12, 4);
    const uint64_t location = readNumber(dump, directory + index * 12 + 8, 4);
    if (type == 6) {
      // exception stream: the context's location follows the thread id and the 152-byte exception record; Rip is at 0xF8
      instruction = readNumber(dump, readNumber(dump, location + 164, 4) + 0xF8, 8);
    } else if (type == 4) {
      modules = location;
    }
  }
  const uint64_t count = readNumber(dump, modules, 4);
  for (uint64_t index = 0; index < count; index++) {
    // module list entries of 108 bytes: base, size, checksum, time stamp, then the location of the name
    const uint64_t module = modules + 4 + index * 108;
    const uint64_t base = readNumber(dump, module, 8);
    if (instruction >= base && instruction < base + readNumber(dump, module + 8, 4)) {
      const uint64_t name = readNumber(dump, module + 20, 4);
      std::string path;
      for (uint64_t character = 0; character < readNumber(dump, name, 4) / 2; character++) {
        path.push_back(static_cast<char>(std::tolower(static_cast<int>(readNumber(dump, name + 4 + character * 2, 1)))));
      }
      return path.substr(path.find_last_of("\\/") + 1);
    }
  }
  return "";
}

/**
 * The lower-case file name of the crash helper program.
 */
std::string helperFileName() {
  std::string path = COUNTLY_CRASH_HELPER_PATH;
  std::transform(path.begin(), path.end(), path.begin(), [](unsigned char character) { return static_cast<char>(std::tolower(character)); });
  return path.substr(path.find_last_of("\\/") + 1);
}
#endif

void checkCapturedCrash(const std::string &mode, long long expectedEnd, bool previousHandlerRuns = true) {
  Countly &countly = prepareDefaultInstance();
#ifndef _WIN32
  REQUIRE(setenv("COUNTLY_NATIVE_CRASH_TEST_SECRET", "secret-of-the-helper-environment", 1) == 0);
#endif
  CHECK(runCrashHelper(mode) == expectedEnd);
  CHECK(fileExists(pathInDumpDirectory("marker.txt")) == previousHandlerRuns);
  REQUIRE(native_crash::listDumpFiles(DUMP_DIRECTORY).size() == 1);
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#ifdef _MSC_VER
  // with MSVC, an uncaught C++ exception reaches Breakpad's exception filter, whose context is the throw in the runtime
  const bool startsInHelper = mode != "throw";
#else
  const bool startsInHelper = true;
#endif
  if (startsInHelper) {
    std::string written;
    REQUIRE(native_crash::readFile(native_crash::listDumpFiles(DUMP_DIRECTORY)[0], written));
    CHECK(crashedModuleName(written) == helperFileName());
  }
#endif

  startNativeCrashes(countly);
  std::vector<json> crashes = sentCrashes(countly);
  REQUIRE(crashes.size() == 1);
  CHECK(crashes[0]["_native_cpp"] == true);
  CHECK(crashes[0]["_nonfatal"] == false);
  const std::string sent = base64Decode(crashes[0]["_error"].get<std::string>());
  CHECK(sent.compare(0, 4, "MDMP") == 0);
#ifndef _WIN32
  CHECK(sent.find("secret-of-the-helper-environment") == std::string::npos);
#endif
  CHECK(crashes[0]["_app_version"] == "7.7");
  CHECK(crashes[0]["_logs"] == "helper started\nabout to crash\n");
  CHECK(native_crash::listDumpFiles(DUMP_DIRECTORY).empty());
}
} // namespace

TEST_CASE("A crash is captured in a dump, the handler that was there before still runs, and the next start sends it") {
#ifdef _WIN32
  SUBCASE("access violation") { checkCapturedCrash("segv", static_cast<long long>(0xC0000005UL)); }
  SUBCASE("abort") { checkCapturedCrash("abort", 3); }
  SUBCASE("uncaught C++ exception") { checkCapturedCrash("throw", 3); }
  SUBCASE("pure virtual call") { checkCapturedCrash("purecall", 3); }
#ifdef _MSC_VER
  // the C runtime's default ends the process with a fast fail, which no handler of the app sees
  SUBCASE("invalid C runtime parameter") { checkCapturedCrash("invalid-parameter", static_cast<long long>(0xC0000409UL), false); }
  SUBCASE("an invalid parameter that the app's own handler tolerates is not a crash") {
    prepareDefaultInstance();
    CHECK(runCrashHelper("tolerated-parameter") == 7);
    CHECK(native_crash::listDumpFiles(DUMP_DIRECTORY).empty());
  }
#endif
#else
  SUBCASE("segmentation fault") { checkCapturedCrash("segv", SIGSEGV); }
  SUBCASE("abort") { checkCapturedCrash("abort", SIGABRT); }
  SUBCASE("uncaught C++ exception") { checkCapturedCrash("throw", SIGABRT); }
  SUBCASE("pure virtual call") { checkCapturedCrash("purecall", SIGABRT); }
#endif
}

TEST_CASE("After stop() a crash writes no dump, and the handler that was there before still runs") {
  prepareDefaultInstance();
#ifdef _WIN32
  CHECK(runCrashHelper("segv-after-stop") == static_cast<long long>(0xC0000005UL));
#else
  CHECK(runCrashHelper("segv-after-stop") == SIGSEGV);
#endif
  CHECK(fileExists(pathInDumpDirectory("marker.txt")));
  CHECK(native_crash::listDumpFiles(DUMP_DIRECTORY).empty());
}

#ifndef _WIN32
TEST_CASE("Turning the handler off on another thread keeps the signal stack of the thread that started the SDK") {
  prepareDefaultInstance();
  // 3: the helper found the memory of its signal stack handed out again
  CHECK(runHelperToExit("off-on-other-thread") == 0);
}
#endif

TEST_CASE("Sending a 10 MB dump at start needs less than 80 MB of extra memory") {
  prepareDefaultInstance();
  writeFile(pathInDumpDirectory("big.dmp"), fakeDump(static_cast<size_t>(native_crash::MAX_DUMP_BYTES)));
  const long long growthInMegabytes = runHelperToExit("send-dump");
  MESSAGE("the peak memory of the helper grew by " << growthInMegabytes << " MB at start()");
  CHECK_FALSE(fileExists(pathInDumpDirectory("big.dmp")));
  // 42 to 58 MB were measured on Windows and Linux; one more copy of the dump in each step goes above 100 MB
  CHECK(growthInMegabytes < 80);
}
#endif
