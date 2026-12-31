#ifndef COUNTLY_REMOTE_CONFIG_MODULE_HPP_
#define COUNTLY_REMOTE_CONFIG_MODULE_HPP_
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "countly/configuration_provider.hpp"
#include "countly/constants.hpp"
#include "countly/countly_configuration.hpp"
#include "countly/logger_module.hpp"
#include "countly/request_builder.hpp"
#include "countly/request_module.hpp"
#include "countly/storage_module_base.hpp"

namespace cly {
class ConsentModule;

/**
 * How a request to the server ended: the server accepted it, the server could not be reached, or something else went
 * wrong, such as a request that the server refused or that could not be sent.
 */
enum class RequestResult : std::uint8_t { SUCCESS, NETWORK_ISSUE, OTHER_ERROR };

/**
 * A remote config value.
 */
struct RCData {
  /**
   * The value, of any JSON type. Null when there is no value for the key.
   */
  nlohmann::json value;

  /**
   * False for a value that can belong to an earlier user. This happens only with
   * Countly::enableRemoteConfigValueCaching(), between a device ID change and the next download.
   */
  bool isCurrentUsersData = true;
};

/**
 * Gets the result of a remote config download.
 *
 * @param result: how the download ended
 * @param error: why it failed, empty when it did not
 * @param fullValueUpdate: true when the download was for all values, false when it was for some of them
 * @param downloadedValues: the values of this download by their keys, empty when it failed
 */
using RCDownloadCallback = std::function<void(RequestResult result, const std::string &error, bool fullValueUpdate, const std::map<std::string, RCData> &downloadedValues)>;

/**
 * Gets the result of a request for testing A/B tests.
 *
 * @param result: how the request ended
 * @param error: why it failed, empty when it did not
 */
using RCVariantCallback = std::function<void(RequestResult result, const std::string &error)>;

/**
 * An A/B test that runs on the server.
 */
struct ExperimentInformation {
  std::string experimentID;
  std::string experimentName;
  std::string experimentDescription;

  /**
   * Name of the variant the user has, empty when the user does not take part.
   */
  std::string currentVariant;

  /**
   * The variants by their names, each with the remote config values it sets.
   */
  std::map<std::string, std::map<std::string, nlohmann::json>> variants;
};

/**
 * Remote config and A/B testing, reached with Countly::remoteConfig().
 *
 * Every callback runs on a thread of the SDK, one at a time and without a lock of the SDK held, so it can call the SDK.
 * Countly::stop() ends this: no callback starts after it, and the SDK destroys the callbacks it still has. Destroying the
 * instance also waits for a callback that is still running.
 */
class RemoteConfigModule {
public:
  ~RemoteConfigModule();

  /**
   * Downloads all remote config values. They replace the stored ones. Downloads run one after another, in the order of
   * the calls; calls for the same values share one download while they wait for their turn.
   *
   * @param callback: gets the result after the registered callbacks
   */
  void downloadAllKeys(const RCDownloadCallback &callback = nullptr);

  /**
   * Downloads the values of the given keys. The other stored values stay as they are, also those of given keys that the
   * server has no value for. Without a valid key, all values are downloaded.
   *
   * @param keysToInclude: the keys to download
   * @param callback: gets the result after the registered callbacks
   */
  void downloadSpecificKeys(const std::vector<std::string> &keysToInclude, const RCDownloadCallback &callback = nullptr);

  /**
   * Downloads the values of all keys except the given ones, whose stored values stay as they are. Without a valid key,
   * all values are downloaded.
   *
   * @param keysToOmit: the keys to leave out
   * @param callback: gets the result after the registered callbacks
   */
  void downloadOmittingKeys(const std::vector<std::string> &keysToOmit, const RCDownloadCallback &callback = nullptr);

  /**
   * Returns all stored values by their keys, without a request. Builds with COUNTLY_USE_SQLITE and a database path keep
   * the values between starts.
   */
  std::map<std::string, RCData> getValues();

  /**
   * Returns the stored value of the key, without a request. Its value is null when none is stored.
   */
  RCData getValue(const std::string &key);

  /**
   * Deletes all stored values.
   */
  void clearAll();

  /**
   * Registers a callback for every download from now on, also for those the SDK starts by itself. Called before start(),
   * it also gets the download that Countly::enableRemoteConfig() starts there.
   *
   * @return the number that removeDownloadCallback() takes, 0 when nothing was registered: the callback is empty, or the
   *         SDK is stopped
   */
  unsigned long long registerDownloadCallback(RCDownloadCallback callback);

  /**
   * Removes a registered callback. When it is running on the thread of the SDK at that moment, it still ends after this
   * call.
   *
   * @param id: the number that registerDownloadCallback() returned
   */
  void removeDownloadCallback(unsigned long long id);

  /**
   * Returns all stored values, like getValues(), and enrolls the user in the A/B tests of their keys. Every call queues a
   * request, so call it when the app uses the values.
   */
  std::map<std::string, RCData> getAllValuesAndEnroll();

  /**
   * Returns the stored value of the key, like getValue(), and enrolls the user in the A/B tests of the key when there is
   * a value. Every such call queues a request, so call it when the app uses the value.
   */
  RCData getValueAndEnroll(const std::string &key);

  /**
   * Enrolls the user in the A/B tests of the given keys. Without a valid key, the call is ignored.
   */
  void enrollIntoABTestsForKeys(const std::vector<std::string> &keys);

  /**
   * Removes the user from the A/B tests of the given keys.
   *
   * @param keys: the keys, none for all A/B tests
   */
  void exitABTestsForKeys(const std::vector<std::string> &keys = {});

  /**
   * Downloads the names of the variants of all running A/B tests, for testingGetAllVariants() and
   * testingGetVariantsForKey(). For testing only.
   */
  void testingDownloadVariantInformation(const RCVariantCallback &callback = nullptr);

  /**
   * Downloads the information about all running A/B tests, for testingGetAllExperimentInfo(). For testing only.
   */
  void testingDownloadExperimentInformation(const RCVariantCallback &callback = nullptr);

  /**
   * Gives the user a variant of the A/B test of a key. The stored values belong to the earlier variant then, so they are
   * deleted, or marked with Countly::enableRemoteConfigValueCaching(). For testing only.
   *
   * @param keyName: the remote config key of the A/B test
   * @param variantName: the name of the variant
   * @param callback: gets the result
   */
  void testingEnrollIntoVariant(const std::string &keyName, const std::string &variantName, const RCVariantCallback &callback = nullptr);

  /**
   * Returns the names of the downloaded variants by the remote config key of their A/B test.
   */
  std::map<std::string, std::vector<std::string>> testingGetAllVariants();

  /**
   * Returns the names of the downloaded variants of one key, empty when there are none.
   */
  std::vector<std::string> testingGetVariantsForKey(const std::string &key);

  /**
   * Returns the downloaded information about the A/B tests by their IDs.
   */
  std::map<std::string, ExperimentInformation> testingGetAllExperimentInfo();

private:
  friend class Countly;
  struct State;

  RemoteConfigModule(cly::CountlyDelegates *cly, std::shared_ptr<CountlyConfiguration> config, std::shared_ptr<LoggerModule> logger, std::shared_ptr<ConsentModule> consent, std::shared_ptr<std::mutex> mutex);

  /**
   * The number of threads that send remote config requests in this process. Such a thread can outlive its instance.
   */
  static int workingThreads();

  /**
   * Gives the module what start() created and reads the values an earlier run stored. Until then the calls that need
   * them are ignored. The caller holds the instance mutex.
   */
  void start(std::shared_ptr<RequestModule> requestModule, std::shared_ptr<RequestBuilder> requestBuilder, std::shared_ptr<StorageModuleBase> storageModule, std::weak_ptr<ConfigurationProvider> provider);

  /**
   * Turns on the downloads that the SDK starts by itself.
   */
  void enableAutomaticDownloads();

  /**
   * Downloads all values when automatic downloads are on and the "remote-config" consent is given.
   */
  void downloadAutomatically();

  /**
   * Deletes the values of the previous user, or marks them with value caching. The answer to a request that is on its way
   * for that user is not used any more, and an automatic download that waits is not sent for the next one. The caller
   * holds the instance mutex.
   */
  void forgetUser();

  /**
   * Does the same for the values of the previous app. A request that is on its way for it holds no later request up. The
   * caller holds the instance mutex.
   */
  void forgetApp();

  /**
   * Ends the requests of the module: drops the waiting ones, and from then on no answer is used and no callback starts.
   * What the callbacks hold is destroyed here, while the instance still exists. Does not wait for a request that is on its
   * way.
   */
  void close();

  /**
   * Waits for a callback that is running, unless the caller is that callback. Called after close().
   */
  void waitForCallback();

  /**
   * Whether the SDK is started. Otherwise logs that the call is ignored.
   */
  bool isStarted(const char *caller);

  /**
   * Returns why no request can be sent now, empty when it can.
   *
   * @param recording: whether the request records something for the user, which needs tracking
   */
  std::string whyNothingIsSent(const char *caller, bool recording);

  /**
   * Returns the keys without the empty ones, each logged as ignored.
   */
  std::vector<std::string> validKeys(const char *caller, const std::vector<std::string> &keys);

  /**
   * The parameters of a download of all values. The ones that need a consent or tracking are taken out when it is sent.
   */
  std::map<std::string, std::string> downloadParameters();

  /**
   * Starts a download, or lets it follow the ones that are waiting.
   *
   * @param caller: the method name for the log
   * @param keysParameter: the request parameter that takes the keys
   * @param keys: the keys the app gave, none for a download of all values
   * @param callback: gets the result
   */
  void download(const char *caller, const char *keysParameter, const std::vector<std::string> &keys, const RCDownloadCallback &callback);

  /**
   * Queues an A/B test request when the "remote-config" consent is given.
   *
   * @param endpoint: the endpoint that knows the method, such as "/o/sdk"
   */
  void queueRequest(const char *caller, const std::map<std::string, std::string> &data, const std::string &endpoint);

  std::shared_ptr<State> state;
  cly::CountlyDelegates *delegates;
  std::atomic<bool> started{false};
};
} // namespace cly
#endif
