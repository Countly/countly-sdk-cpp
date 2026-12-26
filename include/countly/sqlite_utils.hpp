#ifndef COUNTLY_SQLITE_UTILS_HPP_
#define COUNTLY_SQLITE_UTILS_HPP_

#ifdef COUNTLY_USE_SQLITE

#include "sqlite3.h"
#include <string>
#include <vector>

/**
 * How long a connection waits for whoever holds the database lock before giving
 * up with SQLITE_BUSY.
 *
 * Every database operation in the SDK opens its own connection, uses it and
 * closes it, so the lock is only ever held for the length of one statement --
 * no HTTP call or other blocking work happens with the lock held. Three seconds
 * is therefore far more than contention needs, and short enough that a genuinely
 * stuck database still surfaces as an error instead of hanging.
 */
#define COUNTLY_SQLITE_BUSY_TIMEOUT_MS 3000

namespace cly {
namespace utils {

/**
 * Opens a SQLite database with a busy timeout set.
 *
 * Always use this instead of sqlite3_open. Without a busy timeout the default is
 * zero: a connection that finds the database locked fails immediately with
 * SQLITE_BUSY. That happens routinely, because the SDK reads the queues from one
 * thread while writing them from another -- the event queue size check
 * deliberately drops the instance mutex before querying -- and a failed write is
 * a silently dropped event or request.
 *
 * @param path: database file path
 * @param database: receives the connection, and must be closed by the caller
 *                  even when this fails, exactly as with sqlite3_open
 * @return the sqlite3_open result code
 */
inline int openDatabase(const std::string &path, sqlite3 **database) {
  const int return_value = sqlite3_open(path.c_str(), database);
  if (*database != nullptr) {
    // Worth setting even when the open failed: the handle still has to be
    // closed, and a later call on it should not fail for lack of a timeout.
    sqlite3_busy_timeout(*database, COUNTLY_SQLITE_BUSY_TIMEOUT_MS);
  }
  return return_value;
}

/**
 * Runs an INSERT statement with one parameter for each of the texts, all in one transaction.
 *
 * @param path: database file path
 * @param insert: the statement
 * @param texts: the texts, in the order of the rows
 * @return the error of SQLite, and then no row is stored; empty when every row is stored
 */
inline std::string insertRows(const std::string &path, const std::string &insert, const std::vector<std::string> &texts) {
  sqlite3 *database = nullptr;
  sqlite3_stmt *statement = nullptr;
  bool stored = openDatabase(path, &database) == SQLITE_OK && sqlite3_exec(database, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) == SQLITE_OK && sqlite3_prepare_v2(database, insert.c_str(), -1, &statement, nullptr) == SQLITE_OK;
  for (size_t index = 0; stored && index < texts.size(); index++) {
    sqlite3_bind_text(statement, 1, texts[index].c_str(), -1, SQLITE_STATIC);
    stored = sqlite3_step(statement) == SQLITE_DONE && sqlite3_reset(statement) == SQLITE_OK;
  }
  stored = stored && sqlite3_exec(database, "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK;
  const std::string error = stored ? std::string() : sqlite3_errmsg(database);
  sqlite3_finalize(statement);
  // closing rolls back a transaction that did not end
  sqlite3_close(database);
  return error;
}

} // namespace utils
} // namespace cly

#endif // COUNTLY_USE_SQLITE
#endif
