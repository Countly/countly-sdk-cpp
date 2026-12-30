## XX.XX.XX
- ! Minor breaking change ! The "Consent required" and "Automatic session tracking" SDK behavior settings now apply, and win over the app's own configuration.
- ! Minor breaking change ! Every request is now sent with POST. A client set with `setHTTPClient` must support it; `alwaysUsePost` has no effect anymore.
- ! Minor breaking change ! A client set with `setHTTPClient` must now return the parsed JSON answer in `data` for every request.
- ! Minor breaking change ! `start()` now refuses an invalid server URL, such as one without `http://` or `https://`, an empty app key and the placeholder `YOUR_APP_KEY`.
- ! Minor breaking change ! The last parameter of `start()` has no effect anymore. An automatic session is now always updated, every 60 seconds by default; for none, use `enableManualSessionControl()`.
- ! Minor breaking change ! Recorded events are now sent on every update, every 3 seconds by default. Before, `start()` without its last parameter held them until 100 were waiting.
- ! Minor breaking change ! `disableSDKBehaviorSettingsUpdates()` now stops every SDK behavior settings request, also the one at `start()`.
- ! Minor breaking change ! `beginSession`, `updateSession` and `endSession` now work only with `enableManualSessionControl()`.
- ! Minor breaking change ! Remote config downloads no longer enroll the user in A/B tests; call `enrollABOnRCDownload()` before `start()` to keep that. With `enableRemoteConfig()`, values are now downloaded at `start()` instead of at every session start.
- ! Minor breaking change ! SQLite builds now keep remote config values between starts, so `getRemoteConfigValue` can return the values of the last run until a new download arrives.
- ! Minor breaking change ! Config values below their minimum, such as a queue size of 0, are now ignored with a warning instead of raised.
- ! Minor breaking change ! `setLocation` now ignores invalid values, such as a lower case country code, with a warning.
- ! Minor breaking change ! Objects in the segmentation of events are now removed with a warning, as the dashboard cannot show them.
- ! Minor breaking change ! The SDK no longer needs or links OpenSSL. An app that got OpenSSL only through the SDK must now find and link it itself. This includes an app that links a static libcurl built with OpenSSL.

- Added `remoteConfig()` with callbacks for remote config downloads, and with `getValues`, `getValue` and `clearAll` for the stored values.
- Added A/B test calls to `remoteConfig()`: `enrollIntoABTestsForKeys`, `exitABTestsForKeys`, `getValueAndEnroll`, `getAllValuesAndEnroll`, and `testing...` calls to try out variants.
- Added `enableRemoteConfigValueCaching()` to keep the remote config values of the previous user until the next download.
- Added user consent. With `setRequiresConsent(true)`, a feature works only after its consent is given with `setConsentEnabled`, `giveConsent`, `giveConsentAll` or `setConsent`.
- Added `enableTempConsentMode()` to record in memory until the user gives or removes the consent for all features.
- Added the health check feature. The SDK now sends a health check request once after `start()`; `disableHealthCheck()` turns it off.
- Added native crash reports. With `setCrashDumpDirectory()`, the SDK sends the minidumps (`*.dmp`) in that directory as crashes at the next `start()` and deletes them.
- Added `enableCrashReporting()` and the CMake option `COUNTLY_USE_BREAKPAD` (off by default; Windows and Linux, needs C++17) for writing a minidump when the app crashes.
- Added `setCrashFilterCallback` for changing or dropping crash reports, and `setCustomCrashSegmentation` for segmentation added to every crash report.
- Added `enableRequestCompression()` for sending requests gzip-compressed to servers that support it. It needs the CMake option `COUNTLY_USE_ZLIB` (vcpkg feature `compression`, Conan option `with_zlib`).
- Added the backoff mechanism: sending pauses for a while when the server answers slowly. `disableBackoffMechanism()` turns it off.
- Added device ID generation. When the app gives no device ID before `start()`, the SDK generates one; `getDeviceID()` and `getDeviceIDType()` return the ID in use.
- Added `setClearStoredDeviceID()`. With `false`, SQLite builds keep the device ID between starts.
- `setDeviceID(id)` after `start()` now merges a generated device ID into the new one, and changes an ID the app gave without merge.
- Added the device ID type to every request, so users whose device ID the app provides are now counted as identified on the dashboard.
- Added the operating system name and version to the device metrics, also for apps that never called `setMetrics`.
- Added event and view IDs to events and crash reports.
- Added `multiplyCustomUserDetail` for multiplying a numeric custom user property.
- Added `changeServerUrl` to change the server URL after init.
- Added `changeAppKey` to change the app key after init.
- Added `flushQueues` to clear the request and event queues.
- Added `replaceAllAppKeysInQueueWithCurrentAppKey` to give the queued requests the current app key.
- Added `removeDifferentAppKeysFromQueue` to remove the queued requests of other app keys.
- Added `attemptToSendStoredRequests` to send the stored requests now.
- Added `setFailedRequestCooldown` for the wait after a failed request, 60 seconds by default.
- Added `setRequestDropAgeHours` for dropping stored requests older than the given age.
- Added `setRequestTimeoutDuration` to set how long a request waits for the server.
- Added `setMaxValueSizePicture` to set the longest `picture` user detail. The default is 4096 characters.
- Added `recordMetrics` to send the device metrics without a session.
- Added gradual trimming of a request queue over its size limit; `disableGradualRequestCleaner()` turns it off.
- Added `crash().clearBreadcrumbs()`, `views().stopAllViews()`, and segmentation for `closeViewWithName` and `closeViewWithID`.
- Added `disableLocation()`. A location given with `setLocation` before `start()` is now used from `start()` on.
- Added `status_code` and `body` to `HTTPResponse`, which a custom HTTP client can fill for the health check and the results of remote config downloads.

- Mitigated an issue where events and views recorded in the same millisecond had the same time, so the server could not know their order.
- Mitigated an issue where a remote config download was ignored while another one was running.
- Mitigated an issue where `start()` without a device ID threw an exception, and `views()` or `crash()` before `start()` crashed the app.
- Mitigated an issue where a log callback that threw an exception broke SDK calls or ended the app.
- Mitigated an issue where no request reached a server URL with a port or a path, such as `https://example.com:8443`.
- Mitigated an issue where an answer that did not come from Countly, such as a proxy's HTML page, counted as delivered, so the request was lost.
- Mitigated an issue where a large request failed on a slow connection at every attempt and held back the requests behind it.
- Mitigated an issue where `stop()` left the session open and did not send the waiting events.
- Mitigated an issue where, while SDK behavior settings turned session tracking off, setting user details or changing the device ID blocked for 15 seconds and deleted the waiting events.
- Mitigated an issue where a setting removed from SDK behavior settings stayed in use until the next start.
- Mitigated an issue where segmentation filters in SDK behavior settings removed the names of views, so the views were missing from the dashboard.
- Mitigated an issue where an empty blacklist in SDK behavior settings switched off the matching whitelist.
- Mitigated an issue where `setSDKBehaviorSettings` ignored settings given as a copied server answer.
- Mitigated an issue where the server located users by their IP address while SDK behavior settings turned location tracking off.
- Mitigated an issue where an empty device ID was accepted and the server rejected every request.
- Mitigated an issue where a view that was open during a device ID change without merge was ended under the new device ID.
- Mitigated an issue where remote config values of the previous user stayed after a device ID change.
- Mitigated an issue where events that an earlier start left in the SQLite database were sent under the device ID of the next start.
- Mitigated an issue where user details given before `start()` replaced each other.
- Mitigated an issue where a negative event count was sent as a very large number.
- Mitigated an issue where an event timed with `startTimer` and `stopTimer` was recorded at its start instead of its end.
- Mitigated an issue where only the first view after `start()` was marked as the first view of a session.
- Mitigated an issue where `closeViewWithName` could close the wrong one of several views with the same name, and custom segmentation could replace the view's own keys.
- Mitigated an issue where crash reports lacked the operating system and app version, so the server rejected them.
- Mitigated an issue where the breadcrumbs of a crash appeared again in the next crash report.
- Mitigated an issue where a crash report could carry the breadcrumbs of the previous user after a device ID change without merge.
- Mitigated an issue where a C++ standard set with `CMAKE_CXX_STANDARD` was ignored and the SDK was always compiled as C++14.

## 26.8.1
- ! Minor breaking change ! Builds now stop with a clear error when the SDK headers find a nlohmann/json older than 3.11 first on the include path, instead of mixing two versions of the library.

- Added the `COUNTLY_USE_SYSTEM_JSON` CMake option for building against the application's own nlohmann/json (3.11 or newer) instead of the bundled copy (default `OFF`).
- Added support for static library builds with the built-in HTTP client (libcurl) on Linux and macOS.
- Added CMake package files: an installed SDK is found with `find_package(countly CONFIG)` and linked as `countly::countly`, the same target name as with `add_subdirectory`.
- Added an in-memory fallback to SQLite builds: when no database path is set or the database cannot be opened, the SDK logs it and keeps events and requests in memory instead of not starting.
- Added `setDatabasePath` to builds without SQLite; it logs a warning and ignores the path, so the same code works with both builds.

- Mitigated an issue where session, view and timed event durations changed when the system clock was adjusted while the app was running.
- Mitigated an issue where `cmake --install` produced an include folder that could not be compiled against.
- Mitigated an issue where macOS builds replaced an `OPENSSL_ROOT_DIR` passed to CMake with Homebrew's OpenSSL.
- Mitigated an issue where Android NDK builds failed with `-Werror=format-security` errors in `constants.hpp`.
- Mitigated an issue where SQLite builds did not store events and requests that contained a single quote.
- Mitigated an issue where the previous user's details were sent with the new user's session after a device ID change without merge.
- Mitigated an issue where no requests were delivered when the server URL ended with a slash.
- Mitigated an issue where, on Linux and macOS, a server that stopped answering held back all further requests; requests now time out after 30 seconds.
- Mitigated an issue where apps using a SQLite-enabled SDK could crash unless they defined `COUNTLY_USE_SQLITE` themselves; the public headers no longer depend on it.

## 26.8.0
- ! Minor breaking change ! The SDK now enforces internal limits on recorded data (key length, value size, segmentation entry count, breadcrumb count, stack trace lines per thread and line length) across events, views, crashes, and user properties.
  Defaults can be overridden by server-side SDK Behavior Settings, or during init via `setMaxKeyLength`, `setMaxValueSize`, `setMaxSegmentationValues`, `setMaxBreadcrumbCount`, `setMaxStackTraceLinesPerThread` and `setMaxStackTraceLineLength`.
- ! Minor breaking change ! Updated the bundled nlohmann/json from v3.7.0 to v3.12.0. JSON types are part of the public API, so applications must be recompiled against the new headers; binaries built against the old headers will not link against a library built with the new ones.
- ! Minor breaking change ! SQLite is now bundled: when built with `COUNTLY_USE_SQLITE=ON`, the official SQLite amalgamation (3.53.4) is compiled into the library and no system SQLite is needed.
  This grows SQLite-enabled binaries by roughly 0.7 MB; set `COUNTLY_USE_SYSTEM_SQLITE=ON` to link the platform's SQLite instead. Existing database files remain fully compatible. After updating an existing clone, run `git submodule deinit -f vendor/sqlite` once.
- ! Minor breaking change ! When built with SQLite, each SDK instance requires its own database path. An instance claiming a path already in use logs an error and does not initialize.

- Added multi-instance support: several `Countly` instances can now run in one process, each with its own app key, queues, storage, and threads. Named instances can be managed with `createInstance`, `getInstance(name)`, `findInstance`, `hasInstance`, `destroyInstance` and `destroyAllInstances`.
- Added `shutdownNetworking()` for applications that load and unload the SDK without exiting the process.
- Added Windows support for the SQLite storage backend.
- Added a Software Bill of Materials: every release now ships a CycloneDX SBOM with a signed attestation; see SECURITY.md for details.

- Fixed events and requests being dropped on SQLite builds when database reads and writes from different threads overlapped.
- Fixed duplicate event and view IDs when many were generated in quick succession, most visibly on Windows.
- Fixed a possible crash when the SDK was destroyed while a remote config update was still in flight. Only one remote config fetch now runs at a time per instance; a call made while one is in flight is ignored.
- Fixed hangs and unbounded recursion when calling the SDK from inside the log callback; the event queue size getters now return -1 in that context instead of deadlocking.
- Fixed concurrent `endSession` calls each sending an `end_session` request.
- Fixed the event queue flush sending an empty request, and on SQLite builds failing with a database error, when another thread emptied the queue mid-flush.
- Fixed data races that could lose view events, report the wrong first view, or produce wrong `dow`, `hour` and `tz` values when recording from multiple threads.
- Fixed a storage error during initialization leaving the SDK's initialization state undefined.
- Fixed SDK shutdown potentially blocking for up to the full SDK Behavior Settings update interval.

## 26.1.1
- Updated CMake minimum required version to use the range format with upper the end of `3.31`.
- Hardened mutex handling against exceptions.

## 26.1.0
- ! Minor breaking change ! SDK Behavior Settings is now enabled by default. Changes made on SDK Manager > SDK Behavior Settings on your server will affect SDK behavior directly.

- Added `enableImmediateRequestOnStop` configuration option. When enabled, the update loop uses a condition variable instead of polling, allowing `stop()` and `setUpdateInterval()` to take effect immediately rather than waiting for the current sleep interval to expire.
- Added init config method "disableSDKBehaviorSettingsUpdates" to disable periodic SBS updates from the server.
- Added init config method "setSDKBehaviorSettings" to provide server configuration in JSON format during initialization.

- Fixed OpenSSL discovery in CMakeLists.txt to dynamically resolve the Homebrew prefix, supporting both Apple Silicon and Intel Macs.
- Added `dow` (day of week) and `hour` fields to every event.
- Added `dow`, `hour`, and `tz` (timezone offset in minutes) fields to every request.

## 23.2.4
- Mitigated an issue where cached events were not queued when a user property was recorded.

## 23.2.3
- Mitigated an issue where the new device ID was used when ending a session if device ID was changed without merging.

## 23.2.2
- Mitigated a mutex issue that can happen during update loop.

## 23.2.1
- Added manual session control via "Countly::enableManualSessionControl". When enabled, automatic session calls are ignored, while manual calls remain usable for finer control.
- Added "checkRQSize" function to return the current number of requests in the queue.

## 23.2.0
- Request queue processing now is limited to 100 requests at a time
- Added 'setEventsToRQThreshold' method that sets the number of events after which all events will be sent to the RQ. Default value is set to 100.
- Mitigated an issue where not providing a virtual port number (or providing a negative value) at the 'start' was causing SDK to assign a wrong port number.

## 22.09.1
- Mitigated a problem that caused invalid pointer error if the database path was set wrong 

## 22.09.0
- ! Minor breaking change ! SDK configuration now can't be changed after initialization/start
- Added a persistent requests queue when building the SDK with the 'COUNTLY_USE_SQLITE' flag
- Fixed a bug where view's name was being overridden by segmentation provided.

## 22.06.4
- Fixed a bug where the SDK 'mutex' was being locked twice when built with the 'COUNTLY_USE_SQLITE' flag.

## 22.06.3
- Fixed a bug where empty metrics were sent with session begin request.

## 22.06.2
- Fixed a bug where metrics were not sent with session begin request.

## 22.06.1
- !! Major breaking change !! We are removing the 'LogLevel' enum out of the 'Countly' class which will change how that enum can be referenced. 'Countly::LogLevel' will not work, you will have to use 'cly::LogLevel' instead.
- Added functionality to record crash.
- Added ability to record breadcrumbs for crash recording.

## 22.06.0
- !! Major breaking change !! We are adding the 'cly' namespace on 'Countly' class which will change how that class can be referenced. 'Countly::' will not work, you will have to use 'cly::Countly::' instead.
- !! Major breaking change !! We are extracting the 'Event' class out of the 'Countly' class which will change how that class can be referenced. 'Countly::Event' will not work, you will have to use 'cly::Event' instead.
- !! Major breaking change !! Increased the compiler version required to compile the SDK. It's increased from version C++11 to C++14.
- Making network requests has been reworked. They will now be sent on a separate thread. Requests will also be added in an internal queue and will be sent one at a time.
- When making network requests, the SDK will now unlock it's mutex.
- Fixed a bug that caused an exception on windows when encoding data that contains special characters. 

## 22.02.0
- Added 10-second time-outs for all windows HTTP transactions.
- Added ability to record views.

## 21.11.3
- Added functionality to set custom SHA256.

## 21.11.2
- Fixed a bug that occurred after trying to erase events from the SQLite database when there were none.
- Fixed a bug with the checksum calculation.

## 21.11.1
- !! Major breaking change !! Fixed a bug that triggered when providing segmentation to the "RecordEvent" call. Previously, by mistake, every segmentation value was parsed as a JSON and threw an exception when it wasn't a valid JSON string. 
Now this will not be the case and every String value can be provided. This is marked as a "major breaking change" in case some integrations were adding workarounds to this issue.
- ! Minor breaking change ! Default automatic session update duration changed to 60 seconds.
- Added a call to change the automatic session update duration.
- Fixed a bug where session duration was reported wrong.
- Fixed a bug that caused an exception when the application quit. This was due to the SDK attempting to send an end session request.
- Fixed an issue with the custom HTTP client function pointer by setting it's default value.
- Fixed a bug that caused GET requests to fail on Linux.
- Fixed bug when changing device id with server merge.
- Fixed bug when device id was changed without server merge. Previously the new session was started with the old device ID and not the new one.
- Fixed a bug that was a typo ('COUNTLY_CUSTOM_HTTP' instead of 'COUNTLY_USE_CUSTOM_HTTP') in the cmake file that cause the SDK to be misconfigured. 
- Fixed a bug that caused POST requests to fail on Windows.
- Fixed issues with location requests.
- Deprecated old location calls and introduced a new location call

## 21.11.0
- Fixed session duration issue.
- Added functionality to report event duration manually.
- 'startOnCloud' in 'Countly' is deprecated and this is going to be removed in the future.
