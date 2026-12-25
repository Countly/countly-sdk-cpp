#ifndef CONFIGURATION_MODULE_HPP_
#define CONFIGURATION_MODULE_HPP_

#include "countly/configuration_provider.hpp"
#include "countly/constants.hpp"
#include "countly/countly_configuration.hpp"
#include "countly/logger_module.hpp"
#include "countly/request_builder.hpp"
#include "countly/request_module.hpp"
#include "countly/storage_module_base.hpp"

#include <set>
#include <map>

namespace cly {
class ConsentModule;

template<typename T>
struct FilterList {
  T filterList;
  bool isWhitelist = false;
};

class ConfigurationModule : public ConfigurationProvider {

public:
  ~ConfigurationModule();
  ConfigurationModule(cly::CountlyDelegates *cly, std::shared_ptr<CountlyConfiguration> config, std::shared_ptr<LoggerModule> logger, std::shared_ptr<RequestBuilder> requestBuilder, std::shared_ptr<StorageModuleBase> storageModule, std::shared_ptr<RequestModule> requestModule,
                      std::shared_ptr<std::mutex> mutex);

  void fetchConfigFromServer(nlohmann::json session_params);
  void fetchConfigFromStorage();
  void startServerConfigUpdateTimer(nlohmann::json session_params);
  void stopTimer();
  bool isTrackingEnabled() const override;
  bool isNetworkingEnabled() const override;

  bool isLocationTrackingEnabled();

  /**
   * The server's "lt" setting: -1 while the settings don't contain it, otherwise 0 or 1.
   */
  int getServerLocationTracking() const;
  bool isViewTrackingEnabled() const override;
  bool isSessionTrackingEnabled();
  bool isCustomEventTrackingEnabled();
  bool isCrashReportingEnabled() const override;

  /**
   * The server's "Consent required" setting: -1 while the SDK behavior settings don't contain it, otherwise 0 or 1.
   */
  int getConsentRequired() const;

  /**
   * The server's "Automatic session tracking" setting ("ast"): -1 while the settings don't contain it, 0 when it is
   * off, 1 when it is on.
   */
  int getAutomaticSessionTracking() const;

  /**
   * The server's "Automatic crash reporting" setting ("acr"): -1 while the settings don't contain it, 0 when it is
   * off, 1 when it is on.
   */
  int getAutomaticCrashReporting() const;

  unsigned int getRequestQueueSizeLimit() const override;
  unsigned int getRequestDropAgeHours() const override;
  bool isBackoffEnabled() const override;
  unsigned int getBackoffAcceptedTimeout() const override;
  double getBackoffRequestQueuePercentage() const override;
  unsigned int getBackoffRequestAge() const override;
  unsigned int getBackoffDuration() const override;
  SDKLimits getLimits() const override;
  unsigned int getEventQueueSizeLimit();
  unsigned int getSessionUpdateInterval();

  FilterList<std::set<std::string>> getEventFilterList() const;
  FilterList<std::set<std::string>> getUserPropertyFilterList() const;
  FilterList<std::set<std::string>> getSegmentationFilterList() const;
  FilterList<std::map<std::string, std::set<std::string>>> getEventSegmentationFilterList() const;

private:
  friend class Countly;
  class ConfigurationModuleImpl;
  std::unique_ptr<ConfigurationModuleImpl> impl;

  /**
   * Puts the settings that an earlier run stored, or else the ones the app gave, into use. The caller holds the instance
   * mutex.
   * @return the settings that changed, for applyConfigChange()
   */
  nlohmann::json readConfigFromStorage();

  /**
   * Has the features follow the changed settings. The caller does not hold the instance mutex.
   */
  void applyConfigChange(const nlohmann::json &changedSettings);

  /**
   * Whether a fetch was held back, see setConsentModule(), and no fetch followed.
   */
  bool isFetchHeldBack() const;

  /**
   * Holds every fetch back while the user is undecided in the temporary consent mode.
   */
  void setConsentModule(std::shared_ptr<ConsentModule> consent);
};
} // namespace cly
#endif
