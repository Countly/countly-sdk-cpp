
#include "countly/storage_module_db.hpp"
#include "countly/countly_configuration.hpp"
#include "countly/logger_module.hpp"
#ifdef COUNTLY_USE_SQLITE
#include "countly/sqlite_utils.hpp"
#include "sqlite3.h"
#endif
#include <sstream>

const char REQUESTS_TABLE_NAME[] = "Requests";
const char REQUESTS_TABLE_REQUEST_ID[] = "RequestID";
const char REQUESTS_TABLE_REQUEST_DATA[] = "RequestData";
#define SDK_BEHAVIOR_SETTINGS_TABLE_NAME "SDKBehaviorSettings"
#define SDK_BEHAVIOR_SETTINGS_KEY_COLUMN_NAME "Key"
#define SDK_BEHAVIOR_SETTINGS_DATA_COLUMN_NAME "SettingsData"
#define SDK_BEHAVIOR_SETTINGS_KEY_VALUE 1
#define HEALTH_CHECK_TABLE_NAME "HealthCheck"
#define HEALTH_CHECK_KEY_COLUMN_NAME "Key"
#define HEALTH_CHECK_DATA_COLUMN_NAME "StateData"
#define HEALTH_CHECK_KEY_VALUE 1
#define DEVICE_ID_TABLE_NAME "DeviceID"
#define DEVICE_ID_KEY_COLUMN_NAME "Key"
#define DEVICE_ID_DATA_COLUMN_NAME "StateData"
#define DEVICE_ID_KEY_VALUE 1

namespace cly {
StorageModuleDB::StorageModuleDB(std::shared_ptr<CountlyConfiguration> config, std::shared_ptr<LoggerModule> logger) : StorageModuleBase(config, logger) {}

StorageModuleDB::~StorageModuleDB() {}

void StorageModuleDB::init() {
  try {
    _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] init, Initialized.");

#ifdef COUNTLY_USE_SQLITE
    // Check if the database path is empty or blank
    if (_configuration->databasePath == "" || _configuration->databasePath == " ") {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] init, Database path can not be empty or blank!");
      return;
    }
#endif

    // Create schema for the requests table, the SDK behavior settings table, the health check table and the device ID table
    _is_initialized = createSchema(REQUESTS_TABLE_NAME, REQUESTS_TABLE_REQUEST_ID, REQUESTS_TABLE_REQUEST_DATA) && createSchema(SDK_BEHAVIOR_SETTINGS_TABLE_NAME, SDK_BEHAVIOR_SETTINGS_KEY_COLUMN_NAME, SDK_BEHAVIOR_SETTINGS_DATA_COLUMN_NAME) &&
                      createSchema(HEALTH_CHECK_TABLE_NAME, HEALTH_CHECK_KEY_COLUMN_NAME, HEALTH_CHECK_DATA_COLUMN_NAME) && createSchema(DEVICE_ID_TABLE_NAME, DEVICE_ID_KEY_COLUMN_NAME, DEVICE_ID_DATA_COLUMN_NAME);

    if (_is_initialized) {
      vacuumDatabase();
    }
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "[Countly] [StorageModuleDB] init, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
  }
}

void StorageModuleDB::vacuumDatabase() {
  try {
    _logger->log(LogLevel::INFO, "[Countly] [StorageModuleDB] vacuumDatabase, Will try to vacuum the database");

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *database;
    int return_value;
    char *error_message;
    return_value = cly::utils::openDatabase(_configuration->databasePath, &database);
    if (return_value == SQLITE_OK) {
      return_value = sqlite3_exec(database, "VACUUM", nullptr, nullptr, &error_message);
      if (return_value != SQLITE_OK) {
        _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] vacuumDatabase, SQLite error: " + std::string(error_message));
        sqlite3_free(error_message);
      } else {
        _logger->log(LogLevel::INFO, "[Countly] [StorageModuleDB] vacuumDatabase, Database vacuumed successfully");
      }
    } else {
      const char *error = sqlite3_errmsg(database);
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] vacuumDatabase, Could not open database: " + std::string(error));
    }
    sqlite3_close(database);
#endif
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "[Countly] [StorageModuleDB] vacuumDatabase, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
  }
}

bool StorageModuleDB::createSchema(const char tableName[], const char keyColumnName[], const char dataColumnName[]) {
  try {
    _logger->log(LogLevel::INFO, "[Countly] [StorageModuleDB] createSchema, Start");

    bool result = false;
#ifdef COUNTLY_USE_SQLITE
    sqlite3 *database;
    int return_value;
    char *error_message;

    // Open the SQLite database
    return_value = cly::utils::openDatabase(_configuration->databasePath, &database);
    if (return_value == SQLITE_OK) {
      // Create the table if it does not exist
      std::ostringstream sql_statement_stream;
      sql_statement_stream << "CREATE TABLE IF NOT EXISTS " << tableName << " (" << keyColumnName << " INTEGER PRIMARY KEY, " << dataColumnName << " TEXT)";

      std::string statement = sql_statement_stream.str();

      // Execute the SQL statement
      return_value = sqlite3_exec(database, statement.c_str(), nullptr, nullptr, &error_message);
      if (return_value != SQLITE_OK) {
        _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] createSchema, SQLite error: " + std::string(error_message));
        sqlite3_free(error_message);
      } else {
        result = true;
      }
    } else {
      const char *error = sqlite3_errmsg(database);
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] createSchema, Could not open database: " + std::string(error));
    }

    // Close the SQLite database
    sqlite3_close(database);
#endif

    return result;
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "[Countly] [StorageModuleDB] createSchema, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
    return false;
  }
}

// Remove the first item from the SQLite database's requests table
void StorageModuleDB::RQRemoveFront() {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQRemoveFront, Module is not initialized");
      return;
    }

    _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQRemoveFront, Start");

#ifdef COUNTLY_USE_SQLITE
    // Declare SQLite database, return value and error message variables
    sqlite3 *database;
    int return_value;
    char *error_message;
    // Open the SQLite database
    return_value = cly::utils::openDatabase(_configuration->databasePath, &database);
    if (return_value == SQLITE_OK) { // Check if the SQL statement execution is successful
      // Remove the first entry in the requests table
      std::ostringstream sql_statement_stream;
      sql_statement_stream << "DELETE FROM " << REQUESTS_TABLE_NAME << " WHERE " << REQUESTS_TABLE_REQUEST_ID << " = ( SELECT MIN(" << REQUESTS_TABLE_REQUEST_ID << ") FROM " << REQUESTS_TABLE_NAME << " );";
      _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQRemoveFront, SQL = " + sql_statement_stream.str());

      std::string sql_statement = sql_statement_stream.str();

      // Execute the SQL statement
      return_value = sqlite3_exec(database, sql_statement.c_str(), nullptr, nullptr, &error_message);
      if (return_value != SQLITE_OK) {
        std::string error(error_message);
        _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQRemoveFront, error = " + error);
        sqlite3_free(error_message);
      }
    }
    // Close the database
    sqlite3_close(database);
#endif
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "[Countly] [StorageModuleDB] RQRemoveFront, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
  }
}

void StorageModuleDB::RQRemoveFront(std::shared_ptr<DataEntry> request) {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQRemoveFront, Module is not initialized");
      return;
    }

    if (request == nullptr) {
      // Check if request is null
      _logger->log(LogLevel::WARNING, "[Countly] [StorageModuleDB] RQRemoveFront, request is null");
      return;
    }

    // Log the request ID being removed
    _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQRemoveFront, Removing RequestID = " + std::to_string(request->getId()));

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *database;
    int return_value;
    char *error_message;
    // Open the SQLite database
    return_value = cly::utils::openDatabase(_configuration->databasePath, &database);
    if (return_value == SQLITE_OK) {
      // Build SQL statement to remove request from database
      std::ostringstream sql_statement_stream;
      sql_statement_stream << "DELETE FROM " << REQUESTS_TABLE_NAME << " WHERE " << REQUESTS_TABLE_REQUEST_ID << " = " << request->getId() << ';';
      _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQRemoveFront SQL = " + sql_statement_stream.str());

      std::string sql_statement = sql_statement_stream.str();

      // Execute the SQL statement
      return_value = sqlite3_exec(database, sql_statement.c_str(), nullptr, nullptr, &error_message);
      if (return_value != SQLITE_OK) {
        std::string error(error_message);
        _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQRemoveFront error = " + error);
        sqlite3_free(error_message);
      }
    }
    // Close the database connection
    sqlite3_close(database);
#endif
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "RQRemoveFront, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
  }
}

long long StorageModuleDB::RQCount() {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQCount, Module is not initialized");
      return -1;
    }

    _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQCount, Start");
    long long requestCount = 0;

#ifdef COUNTLY_USE_SQLITE
    // Define variables for SQLite database
    sqlite3 *database;
    int return_value, row_count, column_count;
    char **table;
    char *error_message;

    // Open the SQLite database
    return_value = cly::utils::openDatabase(_configuration->databasePath, &database);
    if (return_value == SQLITE_OK) {
      // Define the SQL statement for counting the number of rows in the requests table
      std::ostringstream sql_statement_stream;
      sql_statement_stream << "SELECT COUNT(*) FROM " << REQUESTS_TABLE_NAME << ";";
      // Execute the SQL statement
      return_value = sqlite3_get_table(database, sql_statement_stream.str().c_str(), &table, &row_count, &column_count, &error_message);
      if (return_value == SQLITE_OK) {
        // Parse the result and assign the number of rows to requestCount
        requestCount = atoll(table[1]);
      } else {
        // Log any errors encountered during the execution of the SQL statement
        std::string error(error_message);
        _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQCount, error = " + error);
        sqlite3_free(error_message);
      }
      // Free the memory allocated for the result table
      sqlite3_free_table(table);
    }
    // Close the SQLite database
    sqlite3_close(database);
#endif

    // Log the number of requests in the requests table
    _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQCount, requests count = " + std::to_string(requestCount));
    // Return the number of requests
    return requestCount;
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "[Countly] [StorageModuleDB] RQCount, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
    return -1;
  }
}

std::vector<std::shared_ptr<DataEntry>> StorageModuleDB::RQPeekAll() {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQPeekAll, Module is not initialized");
      return {}; // Return an empty vector if the module is not initialized
    }

    _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQPeekAll, Start");

    std::vector<std::shared_ptr<DataEntry>> v; // Initialize a vector to store the data entries

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *database;
    int return_value, row_count, column_count;
    char **table;
    char *error_message;

    // Open the database
    return_value = cly::utils::openDatabase(_configuration->databasePath, &database);
    if (return_value == SQLITE_OK) {
      std::ostringstream sql_statement_stream;
      sql_statement_stream << "SELECT * FROM " << REQUESTS_TABLE_NAME << " ORDER BY " << REQUESTS_TABLE_REQUEST_ID << " ASC;";
      std::string sql_statement = sql_statement_stream.str();

      // Execute the query to get all the data entries
      return_value = sqlite3_get_table(database, sql_statement.c_str(), &table, &row_count, &column_count, &error_message);
      // Check if there are any data entries in the table
      bool no_request = (row_count == 0);
      // If the query was successful and there are data entries in the table
      if (return_value == SQLITE_OK && !no_request) {

        // Loop through all the data entries and add them to the vector
        for (int event_index = 1; event_index < row_count + 1; event_index++) {
          std::string requestId = table[event_index * column_count];
          std::string request = table[(event_index * column_count) + 1];
          v.push_back(std::make_shared<DataEntry>(std::stoll(requestId), request));
        }

      } else if (return_value != SQLITE_OK) { // If there was an error executing the query
        std::string error(error_message);
        _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQPeekAll, error = " + error);
        sqlite3_free(error_message);
      }
      // Free the result table
      sqlite3_free_table(table);
    }
    // Close the database
    sqlite3_close(database);
#endif
    return v; // Return the vector containing all the data entries
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "[Countly] [StorageModuleDB] RQPeekAll, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
    return {};
  }
}

void StorageModuleDB::RQInsertAtEnd(const std::string &request) {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQInsertAtEnd, Module is not initialized");
      return; // Checks if the module is initialized, returns if not
    }

    // Logs the request being inserted
    if (_logger->isListening()) {
      _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQInsertAtEnd, request = [" + request + "]");
    }

    if (request == "") {
      _logger->log(LogLevel::WARNING, "[Countly] [StorageModuleDB] RQInsertAtEnd, request is empty");
      return; // Checks if the request is empty, logs a warning and returns if it is
    }

#ifdef COUNTLY_USE_SQLITE
    // Initializes variables for working with SQLite
    sqlite3 *database;
    int return_value;

    // Opens the database connection
    return_value = cly::utils::openDatabase(_configuration->databasePath, &database);
    if (return_value == SQLITE_OK) {
      // Prepares the SQL statement for inserting the request into the database
      std::ostringstream sql_statement_stream;
      sql_statement_stream << "INSERT INTO " << REQUESTS_TABLE_NAME << " (" << REQUESTS_TABLE_REQUEST_DATA << ") VALUES(?);";
      std::string sql_statement = sql_statement_stream.str();

      sqlite3_stmt *statement = nullptr;
      return_value = sqlite3_prepare_v2(database, sql_statement.c_str(), -1, &statement, nullptr);
      if (return_value == SQLITE_OK) {
        sqlite3_bind_text(statement, 1, request.c_str(), -1, SQLITE_TRANSIENT);
        return_value = sqlite3_step(statement);
      }
      if (return_value != SQLITE_DONE) {
        _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQInsertAtEnd, error = " + std::string(sqlite3_errmsg(database)));
      }
      sqlite3_finalize(statement);
    }
    // Closes the database connection
    sqlite3_close(database);
#endif
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "[Countly] [StorageModuleDB] RQInsertAtEnd, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
  }
}

void StorageModuleDB::RQInsertAllAtEnd(const std::vector<std::string> &requests) {
  if (!_is_initialized) {
    _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQInsertAllAtEnd, Module is not initialized");
    return;
  }

  _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQInsertAllAtEnd, requests count = " + std::to_string(requests.size()));
#ifdef COUNTLY_USE_SQLITE
  const std::string error = cly::utils::insertRows(_configuration->databasePath, std::string("INSERT INTO ") + REQUESTS_TABLE_NAME + " (" + REQUESTS_TABLE_REQUEST_DATA + ") VALUES(?);", requests);
  if (!error.empty()) {
    _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQInsertAllAtEnd, The requests were not stored, error = " + error);
  }
#endif
}

void StorageModuleDB::RQUpdate(long long id, const std::string &request) {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQUpdate, Module is not initialized");
      return;
    }

    if (_logger->isListening()) {
      _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQUpdate, RequestID = " + std::to_string(id) + ", request = [" + request + "]");
    }

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *database;
    int return_value = cly::utils::openDatabase(_configuration->databasePath, &database);
    if (return_value == SQLITE_OK) {
      std::ostringstream sql_statement_stream;
      sql_statement_stream << "UPDATE " << REQUESTS_TABLE_NAME << " SET " << REQUESTS_TABLE_REQUEST_DATA << " = ? WHERE " << REQUESTS_TABLE_REQUEST_ID << " = ?;";
      std::string sql_statement = sql_statement_stream.str();

      sqlite3_stmt *statement = nullptr;
      return_value = sqlite3_prepare_v2(database, sql_statement.c_str(), -1, &statement, nullptr);
      if (return_value == SQLITE_OK) {
        sqlite3_bind_text(statement, 1, request.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(statement, 2, id);
        return_value = sqlite3_step(statement);
      }
      if (return_value != SQLITE_DONE) {
        _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQUpdate, error = " + std::string(sqlite3_errmsg(database)));
      }
      sqlite3_finalize(statement);
    }
    sqlite3_close(database);
#endif
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "[Countly] [StorageModuleDB] RQUpdate, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
  }
}

void StorageModuleDB::RQRemove(long long id) {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQRemove, Module is not initialized");
      return;
    }

    _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQRemove, RequestID = " + std::to_string(id));

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *database;
    char *error_message;
    int return_value = cly::utils::openDatabase(_configuration->databasePath, &database);
    if (return_value == SQLITE_OK) {
      std::ostringstream sql_statement_stream;
      sql_statement_stream << "DELETE FROM " << REQUESTS_TABLE_NAME << " WHERE " << REQUESTS_TABLE_REQUEST_ID << " = " << id << ';';
      std::string sql_statement = sql_statement_stream.str();

      return_value = sqlite3_exec(database, sql_statement.c_str(), nullptr, nullptr, &error_message);
      if (return_value != SQLITE_OK) {
        std::string error(error_message);
        _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQRemove, error = " + error);
        sqlite3_free(error_message);
      }
    }
    sqlite3_close(database);
#endif
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "[Countly] [StorageModuleDB] RQRemove, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
  }
}

void StorageModuleDB::RQClearAll() {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQClearAll, Module is not initialized");
      return;
    }
    _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQClearAll, Start");

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *database;
    int return_value;
    char *error_message;
    // Open database connection
    return_value = cly::utils::openDatabase(_configuration->databasePath, &database);
    if (return_value == SQLITE_OK) {
      std::ostringstream sql_statement_stream;
      sql_statement_stream << "DELETE FROM " << REQUESTS_TABLE_NAME << ";";
      std::string sql_statement = sql_statement_stream.str();

      // Execute SQL statement to delete all requests
      return_value = sqlite3_exec(database, sql_statement.c_str(), nullptr, nullptr, &error_message);
      if (return_value != SQLITE_OK) { // Check if SQL statement executed successfully
        std::string error(error_message);
        _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQClearAll, error = " + error);
        sqlite3_free(error_message);
      }
    }
    // Close database connection
    sqlite3_close(database);
#endif
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "[Countly] [StorageModuleDB] RQClearAll, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
  }
}

const std::shared_ptr<DataEntry> StorageModuleDB::RQPeekFront() {
  try {
    std::shared_ptr<DataEntry> front = std::make_shared<DataEntry>(-1, ""); // Initialize a shared pointer to a default-constructed DataEntry object
    if (!_is_initialized) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQPeekFront, Module is not initialized");
      return front;
    }

    _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQPeekFront, Start");

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *database;
    int return_value, row_count, column_count;
    char **table;
    char *error_message;

    // Open the SQLite database
    return_value = cly::utils::openDatabase(_configuration->databasePath, &database);
    if (return_value == SQLITE_OK) {
      // Construct an SQL statement to retrieve the first row of the requests table
      std::ostringstream sql_statement_stream;
      sql_statement_stream << "SELECT " << REQUESTS_TABLE_REQUEST_ID << ", " << REQUESTS_TABLE_REQUEST_DATA << " FROM " << REQUESTS_TABLE_NAME << " ORDER BY " << REQUESTS_TABLE_REQUEST_ID << " ASC LIMIT 1;";
      std::string sql_statement = sql_statement_stream.str();

      // Execute the SQL statement
      return_value = sqlite3_get_table(database, sql_statement.c_str(), &table, &row_count, &column_count, &error_message);
      bool no_request = (row_count == 0);             // Check if there are any rows in the requests table
      if (return_value == SQLITE_OK && !no_request) { // If the SQL statement is executed successfully and there is at least one row in the requests table
        // For each column in the first row of the requests table
        for (int event_index = 1; event_index < row_count + 1; event_index++) {
          // Retrieve the request ID and request data from the table
          std::string requestId = table[event_index * column_count];
          std::string request = table[(event_index * column_count) + 1];
          // Create a new DataEntry object and reset the shared pointer to point to it
          DataEntry *frontEntry = new DataEntry(std::stoll(requestId), request);
          _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] RQPeekFront, id = " + requestId);
          front.reset(frontEntry);
        }
      } else if (return_value != SQLITE_OK) {
        std::string error(error_message);
        _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] RQPeekFront, error = " + error);
        sqlite3_free(error_message); // free the error message pointer
      }
      sqlite3_free_table(table); // Free the table pointer
    }
    sqlite3_close(database); // Close the SQLite database
#endif

    return front; // Return the shared pointer to the DataEntry object
  } catch (const std::system_error &e) {
    std::ostringstream log_message;
    log_message << "[Countly] [StorageModuleDB] RQPeekFront, error: " << e.what();
    _logger->log(LogLevel::FATAL, log_message.str());
    return std::shared_ptr<DataEntry>(new DataEntry(-1, ""));
  }
}

void StorageModuleDB::storeSDKBehaviorSettings(const std::string &sdk_behavior_settings) {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] storeSDKBehaviorSettings, Module is not initialized");
      return;
    }

    if (sdk_behavior_settings.empty()) {
      _logger->log(LogLevel::WARNING, "[Countly] [StorageModuleDB] storeSDKBehaviorSettings, Empty data");
      return;
    }

    _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] storeSDKBehaviorSettings, Start");

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;

    if (cly::utils::openDatabase(_configuration->databasePath, &db) != SQLITE_OK) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] storeSDKBehaviorSettings, Failed to open database");
      return;
    }

    const char *sql = "INSERT OR REPLACE INTO " SDK_BEHAVIOR_SETTINGS_TABLE_NAME " (" SDK_BEHAVIOR_SETTINGS_KEY_COLUMN_NAME ", " SDK_BEHAVIOR_SETTINGS_DATA_COLUMN_NAME ") "
                      "VALUES (?, ?);";

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] storeSDKBehaviorSettings, Failed to prepare statement");
      sqlite3_close(db);
      return;
    }

    sqlite3_bind_int(stmt, 1, SDK_BEHAVIOR_SETTINGS_KEY_VALUE);
    sqlite3_bind_text(stmt, 2, sdk_behavior_settings.c_str(), -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
      const char *err = sqlite3_errmsg(db);
      _logger->log(LogLevel::ERROR, std::string("[Countly] [StorageModuleDB] storeSDKBehaviorSettings, failed: [") + err + "]");
    }

    sqlite3_finalize(stmt);
    sqlite3_close(db);
#endif
  } catch (const std::exception &e) {
    _logger->log(LogLevel::ERROR, std::string("[Countly] [StorageModuleDB] storeSDKBehaviorSettings, exception: [") + e.what() + "]");
  }
}

std::string StorageModuleDB::getSDKBehaviorSettings() {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] getSDKBehaviorSettings, Module is not initialized");
      return "";
    }

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;
    std::string result;

    if (cly::utils::openDatabase(_configuration->databasePath, &db) != SQLITE_OK) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] getSDKBehaviorSettings, Failed to open database");
      return "";
    }

    const char *sql = "SELECT " SDK_BEHAVIOR_SETTINGS_DATA_COLUMN_NAME " FROM " SDK_BEHAVIOR_SETTINGS_TABLE_NAME " LIMIT 1;";

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
      if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *text = sqlite3_column_text(stmt, 0);
        if (text) {
          result = reinterpret_cast<const char *>(text);
        }
      }
    } else {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] getSDKBehaviorSettings, Failed to prepare statement");
    }

    if (stmt) {
      sqlite3_finalize(stmt);
    }
    sqlite3_close(db);

    return result;
#else
    return "";
#endif
  } catch (const std::exception &e) {
    _logger->log(LogLevel::ERROR, std::string("[Countly] [StorageModuleDB] getSDKBehaviorSettings, exception: [") + e.what() + "]");
    return "";
  }
}

void StorageModuleDB::storeHealthCheckState(const std::string &state) {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] storeHealthCheckState, Module is not initialized");
      return;
    }

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;

    if (cly::utils::openDatabase(_configuration->databasePath, &db) != SQLITE_OK) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] storeHealthCheckState, Failed to open database");
      _logger->recordLogCode("e501");
      return;
    }

    const char *sql = "INSERT OR REPLACE INTO " HEALTH_CHECK_TABLE_NAME " (" HEALTH_CHECK_KEY_COLUMN_NAME ", " HEALTH_CHECK_DATA_COLUMN_NAME ") "
                      "VALUES (?, ?);";

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] storeHealthCheckState, Failed to prepare statement");
      _logger->recordLogCode("e501");
      sqlite3_close(db);
      return;
    }

    sqlite3_bind_int(stmt, 1, HEALTH_CHECK_KEY_VALUE);
    sqlite3_bind_text(stmt, 2, state.c_str(), -1, SQLITE_TRANSIENT);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
      const char *err = sqlite3_errmsg(db);
      _logger->log(LogLevel::ERROR, std::string("[Countly] [StorageModuleDB] storeHealthCheckState, failed: [") + err + "]");
      _logger->recordLogCode("e501");
    }

    sqlite3_finalize(stmt);
    sqlite3_close(db);
#else
    (void)state;
#endif
  } catch (const std::exception &e) {
    _logger->log(LogLevel::ERROR, std::string("[Countly] [StorageModuleDB] storeHealthCheckState, exception: [") + e.what() + "]");
    _logger->recordLogCode("e501");
  }
}

std::string StorageModuleDB::getHealthCheckState() {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] getHealthCheckState, Module is not initialized");
      return "";
    }

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;
    std::string result;

    if (cly::utils::openDatabase(_configuration->databasePath, &db) != SQLITE_OK) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] getHealthCheckState, Failed to open database");
      return "";
    }

    const char *sql = "SELECT " HEALTH_CHECK_DATA_COLUMN_NAME " FROM " HEALTH_CHECK_TABLE_NAME " WHERE " HEALTH_CHECK_KEY_COLUMN_NAME " = ?;";

    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_int(stmt, 1, HEALTH_CHECK_KEY_VALUE);
      if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *text = sqlite3_column_text(stmt, 0);
        if (text) {
          result = reinterpret_cast<const char *>(text);
        }
      }
    } else {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] getHealthCheckState, Failed to prepare statement");
    }

    if (stmt) {
      sqlite3_finalize(stmt);
    }
    sqlite3_close(db);

    return result;
#else
    return "";
#endif
  } catch (const std::exception &e) {
    _logger->log(LogLevel::ERROR, std::string("[Countly] [StorageModuleDB] getHealthCheckState, exception: [") + e.what() + "]");
    return "";
  }
}

void StorageModuleDB::storeDeviceIdState(const std::string &state) {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] storeDeviceIdState, Module is not initialized");
      return;
    }

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;

    if (cly::utils::openDatabase(_configuration->databasePath, &db) != SQLITE_OK) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] storeDeviceIdState, Failed to open database");
      _logger->recordLogCode("e501");
      sqlite3_close(db);
      return;
    }

    const char *sql = "INSERT OR REPLACE INTO " DEVICE_ID_TABLE_NAME " (" DEVICE_ID_KEY_COLUMN_NAME ", " DEVICE_ID_DATA_COLUMN_NAME ") VALUES (?, ?);";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] storeDeviceIdState, Failed to prepare statement");
      _logger->recordLogCode("e501");
      sqlite3_close(db);
      return;
    }

    sqlite3_bind_int(stmt, 1, DEVICE_ID_KEY_VALUE);
    sqlite3_bind_text(stmt, 2, state.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(stmt) != SQLITE_DONE) {
      _logger->log(LogLevel::ERROR, std::string("[Countly] [StorageModuleDB] storeDeviceIdState, failed: [") + sqlite3_errmsg(db) + "]");
      _logger->recordLogCode("e501");
    }

    sqlite3_finalize(stmt);
    sqlite3_close(db);
#else
    (void)state;
#endif
  } catch (const std::exception &e) {
    _logger->log(LogLevel::ERROR, std::string("[Countly] [StorageModuleDB] storeDeviceIdState, exception: [") + e.what() + "]");
    _logger->recordLogCode("e501");
  }
}

std::string StorageModuleDB::getDeviceIdState() {
  try {
    if (!_is_initialized) {
      _logger->log(LogLevel::DEBUG, "[Countly] [StorageModuleDB] getDeviceIdState, Module is not initialized");
      return "";
    }

#ifdef COUNTLY_USE_SQLITE
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;
    std::string result;

    if (cly::utils::openDatabase(_configuration->databasePath, &db) != SQLITE_OK) {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] getDeviceIdState, Failed to open database");
      sqlite3_close(db);
      return "";
    }

    const char *sql = "SELECT " DEVICE_ID_DATA_COLUMN_NAME " FROM " DEVICE_ID_TABLE_NAME " WHERE " DEVICE_ID_KEY_COLUMN_NAME " = ?;";
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_int(stmt, 1, DEVICE_ID_KEY_VALUE);
      if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char *text = sqlite3_column_text(stmt, 0);
        if (text) {
          result = reinterpret_cast<const char *>(text);
        }
      }
    } else {
      _logger->log(LogLevel::ERROR, "[Countly] [StorageModuleDB] getDeviceIdState, Failed to prepare statement");
    }

    if (stmt) {
      sqlite3_finalize(stmt);
    }
    sqlite3_close(db);
    return result;
#else
    return "";
#endif
  } catch (const std::exception &e) {
    _logger->log(LogLevel::ERROR, std::string("[Countly] [StorageModuleDB] getDeviceIdState, exception: [") + e.what() + "]");
    return "";
  }
}

}; // namespace cly