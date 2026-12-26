cmake_minimum_required(VERSION 3.13...3.31)

# Acquire countly version from constant
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/constants.hpp COUNTLY_HPP_CONTENTS)
string(REGEX MATCH "#define COUNTLY_SDK_VERSION \"[^\"]+\"" COUNTLY_SDK_VERSION ${COUNTLY_HPP_CONTENTS})
string(REGEX REPLACE "#define COUNTLY_SDK_VERSION \"([^\"]+)\"" "\\1" COUNTLY_SDK_VERSION ${COUNTLY_SDK_VERSION})

project(countly VERSION ${COUNTLY_SDK_VERSION} LANGUAGES CXX)

# C++14 by default; a newer standard set with CMAKE_CXX_STANDARD is used, an older one is raised to C++14
if(NOT DEFINED CMAKE_CXX_STANDARD)
  set(CMAKE_CXX_STANDARD 14)
endif()

# setup configuration options and their default values
option(BUILD_SHARED_LIBS "Build shared libraries" ON)
option(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS  "Create a module definition (.def) on Windows." ON)
option(COUNTLY_USE_CUSTOM_HTTP "Use a custom HTTP library" OFF)
option(COUNTLY_USE_CUSTOM_SHA256 "Use a custom SHA 256 library" OFF)
option(COUNTLY_USE_SQLITE "Use SQLite" OFF)
option(COUNTLY_USE_SYSTEM_SQLITE "Link the system SQLite instead of compiling the vendored amalgamation" OFF)
option(COUNTLY_USE_SYSTEM_JSON "Compile against the system nlohmann_json instead of the vendored copy" OFF)
option(COUNTLY_USE_BREAKPAD "Capture native crashes with the vendored Breakpad client (Windows, Linux)" OFF)
option(COUNTLY_USE_ZLIB "Link zlib, which enableRequestCompression() needs to compress request bodies" OFF)
option(COUNTLY_BUILD_TESTS "Build test programs" OFF)
option(COUNTLY_BUILD_SAMPLE "Build Sample programs" OFF)

message("Build shared libraries:" ${BUILD_SHARED_LIBS})
message("Create a module definition (.def) on Windows.:" ${CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS})
message("Use a custom HTTP library:" ${COUNTLY_USE_CUSTOM_HTTP})
message("Use a custom SHA 256 library:" ${COUNTLY_USE_CUSTOM_SHA256})
message("Use SQLite:" ${COUNTLY_USE_SQLITE})
message("Use system SQLite:" ${COUNTLY_USE_SYSTEM_SQLITE})
message("Use system nlohmann_json:" ${COUNTLY_USE_SYSTEM_JSON})
message("Use Breakpad:" ${COUNTLY_USE_BREAKPAD})
message("Use zlib:" ${COUNTLY_USE_ZLIB})
message("Build test programs:" ${COUNTLY_BUILD_TESTS})
message("Build Sample programs:" ${COUNTLY_BUILD_SAMPLE})

# Public headers installed under include/countly; countly.hpp goes to the include root, see the install rules
set(COUNTLY_PUBLIC_HEADERS
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/configuration_module.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/configuration_provider.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/consent_module.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/constants.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/countly_configuration.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/crash_module.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/event.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/logger_module.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/health_check_module.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/remote_config_store.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/request_builder.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/request_module.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/storage_module_base.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly/views_module.hpp)

add_library(countly
  ${COUNTLY_PUBLIC_HEADERS}
  ${CMAKE_CURRENT_SOURCE_DIR}/include/countly.hpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/countly.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/views_module.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/logger_module.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/request_module.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/crash_module.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/request_builder.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/storage_module_db.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/storage_module_memory.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/event.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/configuration_module.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/consent_module.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/health_check_module.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/native_crash.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/platform_info.cpp)
add_library(countly::countly ALIAS countly)

target_include_directories(countly
  PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
  PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

set_target_properties(countly PROPERTIES
    PUBLIC_HEADER "${COUNTLY_PUBLIC_HEADERS}"
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO)
target_compile_features(countly PRIVATE cxx_std_14)

find_package(Threads)
target_link_libraries(countly Threads::Threads)

# nlohmann/json is part of the public API, so it is a usage requirement of the countly target
if(COUNTLY_USE_SYSTEM_JSON)
  find_package(nlohmann_json 3.11 REQUIRED)
  target_link_libraries(countly nlohmann_json::nlohmann_json)
else()
  target_include_directories(countly PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/vendor/json/include>
    $<INSTALL_INTERFACE:include>)
endif()
if (COUNTLY_BUILD_TESTS)
  message("Compiling definitions for tests")
  target_compile_definitions(countly PRIVATE COUNTLY_BUILD_TESTS)
endif()

if (COUNTLY_USE_CUSTOM_SHA256)
  message("Compiling definitions for custom sha256")
  target_compile_definitions(countly PRIVATE COUNTLY_USE_CUSTOM_SHA256)
else()
if (APPLE AND NOT OPENSSL_ROOT_DIR)
  message("Setting openssl root for Mac")
  execute_process(COMMAND brew --prefix openssl OUTPUT_VARIABLE OPENSSL_ROOT_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT OPENSSL_ROOT_DIR)
    set(OPENSSL_ROOT_DIR "/usr/local/opt/openssl")
  endif()
endif()
find_package(OpenSSL REQUIRED)
if(TARGET OpenSSL::SSL)
  target_link_libraries(countly OpenSSL::SSL OpenSSL::Crypto)
else()
  target_link_libraries(countly OpenSSL::Crypto)
endif()
endif()

if(COUNTLY_USE_CUSTOM_HTTP)
  message("Will compile definitions for custom http")
  target_compile_definitions(countly PRIVATE COUNTLY_USE_CUSTOM_HTTP)
elseif(NOT WIN32)
  message("Checking url as device is not windows")
  find_package(CURL REQUIRED)
  target_link_libraries(countly CURL::libcurl)
endif()

if(COUNTLY_USE_ZLIB)
  message("Linking zlib for request compression")
  find_package(ZLIB REQUIRED)
  # No public header changes with this definition, so only the library sees it
  target_compile_definitions(countly PRIVATE COUNTLY_USE_ZLIB)
  target_link_libraries(countly ZLIB::ZLIB)
endif()

if(COUNTLY_USE_SQLITE)
  # The public headers change with this definition, so code that includes them must see it too
  target_compile_definitions(countly PUBLIC COUNTLY_USE_SQLITE)
  if(COUNTLY_USE_SYSTEM_SQLITE)
    message("Linking system SQLite")
    find_package(SQLite3 REQUIRED)
    target_link_libraries(countly SQLite::SQLite3)
  else()
    message("Compiling vendored SQLite amalgamation")
    enable_language(C)
    target_sources(countly PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/sqlite3/sqlite3.c)
    target_include_directories(countly PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/sqlite3)
    # No loadable-extension support: not needed by the SDK, avoids linking
    # libdl and removes the extension attack surface.
    target_compile_definitions(countly PRIVATE SQLITE_OMIT_LOAD_EXTENSION SQLITE_OMIT_DEPRECATED SQLITE_DEFAULT_MEMSTATUS=0)
    if(NOT WIN32)
      target_link_libraries(countly m)
    endif()
  endif()
endif()

if(COUNTLY_USE_BREAKPAD)
  if(NOT WIN32 AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "COUNTLY_USE_BREAKPAD supports Windows and Linux only.")
  endif()
  message("Compiling the vendored Breakpad client")
  include(${CMAKE_CURRENT_SOURCE_DIR}/vendor/breakpad/sources.cmake)
  if(WIN32)
    set(COUNTLY_BREAKPAD_SOURCES ${COUNTLY_BREAKPAD_WINDOWS_SOURCES})
  else()
    set(COUNTLY_BREAKPAD_SOURCES ${COUNTLY_BREAKPAD_LINUX_SOURCES})
    include(CheckFunctionExists)
    check_function_exists(getcontext COUNTLY_HAVE_GETCONTEXT)
    if(NOT COUNTLY_HAVE_GETCONTEXT)
      enable_language(ASM)
      list(APPEND COUNTLY_BREAKPAD_SOURCES ${COUNTLY_BREAKPAD_LINUX_GETCONTEXT_SOURCE})
    endif()
  endif()
  # An object library inside the countly library: Breakpad needs C++17 and its own definitions, the SDK stays on C++14
  add_library(countly_breakpad OBJECT ${COUNTLY_BREAKPAD_SOURCES} ${CMAKE_CURRENT_SOURCE_DIR}/src/native_crash_breakpad.cpp)
  target_include_directories(countly_breakpad PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/breakpad/src)
  set_target_properties(countly_breakpad PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_EXTENSIONS NO CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
  target_compile_features(countly_breakpad PRIVATE cxx_std_17)
  # The SDK's copy of Breakpad gets names of its own, so that it never mixes with a Breakpad that the app links
  set(COUNTLY_BREAKPAD_NAMES google_breakpad)
  if(NOT WIN32)
    list(APPEND COUNTLY_BREAKPAD_NAMES CreateGUID GUIDToString GUIDGenerator logger breakpad_getcontext
      my_isspace my_memchr my_memset my_read_decimal_ptr my_read_hex_ptr my_strchr my_strcmp my_strlcat my_strlcpy
      my_strlen my_strncmp my_strrchr my_strtoi_nonneg my_uint_len my_uitos)
  endif()
  foreach(COUNTLY_BREAKPAD_NAME ${COUNTLY_BREAKPAD_NAMES})
    target_compile_definitions(countly_breakpad PRIVATE ${COUNTLY_BREAKPAD_NAME}=countly_${COUNTLY_BREAKPAD_NAME})
  endforeach()
  if(WIN32)
    target_compile_definitions(countly_breakpad PRIVATE UNICODE _UNICODE)
  elseif(COUNTLY_HAVE_GETCONTEXT)
    target_compile_definitions(countly_breakpad PRIVATE HAVE_GETCONTEXT=1)
  endif()
  target_sources(countly PRIVATE $<TARGET_OBJECTS:countly_breakpad>)
  target_compile_definitions(countly PRIVATE COUNTLY_USE_BREAKPAD)
endif()

if(COUNTLY_BUILD_TESTS)
  message("Building test directories")
  add_executable(countly-tests
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/main.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/views.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/session.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/storage.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/event_queue.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/storage_db.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/event.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/crash.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/request.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/config.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/immediate_stop.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/mutex_exception_safety.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/sbs.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/internal_limits.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/internal_limits_integration.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/multi_instance.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/user_details.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/health_check.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/consent.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/temp_consent.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/init.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/request_pipeline.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/event_recording.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/session_lifecycle.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/behavior_settings.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/record_metrics.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/remote_config.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/crash_reporting.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/location.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/server_url_app_key.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/request_scenarios.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/native_crash.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/tests/request_compression.cpp)

    target_compile_options(countly-tests PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-g>)
    # the request scenarios read and write their records under api/requests/
    target_compile_definitions(countly-tests PRIVATE COUNTLY_BUILD_TESTS COUNTLY_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    # the native crash tests use the SDK's internal dump helpers
    target_include_directories(countly-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  if(COUNTLY_USE_BREAKPAD)
    add_executable(countly-native-crash-helper ${CMAKE_CURRENT_SOURCE_DIR}/tests/native_crash_helper.cpp)
    target_link_libraries(countly-native-crash-helper countly)
    target_compile_features(countly-native-crash-helper PRIVATE cxx_std_14)
    add_dependencies(countly-tests countly-native-crash-helper)
    target_compile_definitions(countly-tests PRIVATE COUNTLY_USE_BREAKPAD COUNTLY_CRASH_HELPER_PATH="$<TARGET_FILE:countly-native-crash-helper>" COUNTLY_LIBRARY_FILE_NAME="$<TARGET_FILE_NAME:countly>")
    # dlsym checks which names the SDK's library makes available
    target_link_libraries(countly-tests ${CMAKE_DL_LIBS})
  endif()
  if(COUNTLY_USE_SQLITE)
    if(COUNTLY_USE_SYSTEM_SQLITE)
      target_link_libraries(countly-tests SQLite::SQLite3)
    else()
      target_include_directories(countly-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/sqlite3)
    endif()
  endif()
  if(COUNTLY_USE_CUSTOM_SHA256)
    message("Compiling definitions for custom sha256")
    target_compile_definitions(countly-tests PRIVATE COUNTLY_USE_CUSTOM_SHA256)
  endif()
  if(COUNTLY_USE_CUSTOM_HTTP)
    message("Compiling definitions for custom http")
    target_compile_definitions(countly-tests PRIVATE COUNTLY_USE_CUSTOM_HTTP)
  endif()
  if(COUNTLY_USE_ZLIB)
    # the compression tests decode what the SDK sent
    target_compile_definitions(countly-tests PRIVATE COUNTLY_USE_ZLIB)
    target_link_libraries(countly-tests ZLIB::ZLIB)
  endif()
  target_include_directories(countly-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/doctest/doctest)
  target_link_libraries(countly-tests countly)
  set_target_properties(countly-tests PROPERTIES
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO)
  target_compile_features(countly-tests PRIVATE cxx_std_14)
endif()

if(COUNTLY_BUILD_SAMPLE)
  message("Building sample directories")
  add_executable(countly-sample
  ${CMAKE_CURRENT_SOURCE_DIR}/examples/example_integration.cpp)
  
if(COUNTLY_USE_SQLITE)
  if(COUNTLY_USE_SYSTEM_SQLITE)
    target_link_libraries(countly-sample SQLite::SQLite3)
  else()
    target_include_directories(countly-sample PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/sqlite3)
  endif()
endif()
  target_include_directories(countly-sample PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/vendor/doctest/doctest)
  target_link_libraries(countly-sample countly)
  set_target_properties(countly-sample PROPERTIES
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO)
  target_compile_features(countly-sample PRIVATE cxx_std_14)
endif()

install(TARGETS countly
  EXPORT countlyTargets
  ARCHIVE DESTINATION lib
  LIBRARY DESTINATION lib
  RUNTIME DESTINATION bin
  PUBLIC_HEADER DESTINATION include/countly
  INCLUDES DESTINATION include)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/include/countly.hpp DESTINATION include)
# The installed headers include nlohmann/json.hpp, so the bundled copy ships with them
if(NOT COUNTLY_USE_SYSTEM_JSON)
  install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/vendor/json/include/nlohmann DESTINATION include)
endif()

# The package config looks up only the dependencies this build links
set(COUNTLY_CONFIG_DEPENDENCIES "find_dependency(Threads)")
if(COUNTLY_USE_SYSTEM_JSON)
  string(APPEND COUNTLY_CONFIG_DEPENDENCIES "\nfind_dependency(nlohmann_json 3.11)")
endif()
if(NOT COUNTLY_USE_CUSTOM_SHA256)
  string(APPEND COUNTLY_CONFIG_DEPENDENCIES "\nfind_dependency(OpenSSL)")
endif()
if(NOT COUNTLY_USE_CUSTOM_HTTP AND NOT WIN32)
  string(APPEND COUNTLY_CONFIG_DEPENDENCIES "\nfind_dependency(CURL)")
endif()
if(COUNTLY_USE_SQLITE AND COUNTLY_USE_SYSTEM_SQLITE)
  string(APPEND COUNTLY_CONFIG_DEPENDENCIES "\nfind_dependency(SQLite3)")
endif()
if(COUNTLY_USE_ZLIB)
  string(APPEND COUNTLY_CONFIG_DEPENDENCIES "\nfind_dependency(ZLIB)")
endif()
include(CMakePackageConfigHelpers)
configure_package_config_file(${CMAKE_CURRENT_SOURCE_DIR}/cmake/countlyConfig.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/countlyConfig.cmake
  INSTALL_DESTINATION lib/cmake/countly)
write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/countlyConfigVersion.cmake COMPATIBILITY AnyNewerVersion)
install(EXPORT countlyTargets NAMESPACE countly:: DESTINATION lib/cmake/countly)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/countlyConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/countlyConfigVersion.cmake
  DESTINATION lib/cmake/countly)
