#ifndef STORAGE_MODULE_DB_HPP_
#define STORAGE_MODULE_DB_HPP_
#include "countly/countly_configuration.hpp"
#include "countly/logger_module.hpp"
#include "countly/storage_module_base.hpp"
#include <memory>
#include <string>

namespace cly {
class StorageModuleDB : public StorageModuleBase {
private:
  bool createSchema(const char tableName[], const char keyColumnName[], const char dataColumnName[]);
  void vacuumDatabase();

public:
  StorageModuleDB(std::shared_ptr<CountlyConfiguration> config, std::shared_ptr<LoggerModule> logger);
  ~StorageModuleDB();

  void init() override;
  long long RQCount() override;
  void RQClearAll() override;
  virtual void RQRemoveFront() override;
  const std::shared_ptr<DataEntry> RQPeekFront() override;
  std::vector<std::shared_ptr<DataEntry>> RQPeekAll() override;
  void RQRemoveFront(std::shared_ptr<DataEntry> request) override;
  void RQInsertAtEnd(const std::string &request) override;
  void RQInsertAllAtEnd(const std::vector<std::string> &requests) override;
  void RQUpdate(long long id, const std::string &request) override;
  void RQRemove(long long id) override;
  void storeSDKBehaviorSettings(const std::string &sdk_behavior_settings) override;
  std::string getSDKBehaviorSettings() override;
  void storeHealthCheckState(const std::string &state) override;
  std::string getHealthCheckState() override;
  void storeDeviceIdState(const std::string &state) override;
  std::string getDeviceIdState() override;
};
} // namespace cly
#endif