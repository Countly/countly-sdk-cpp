# The SDK's benchmarks, built against the SDK checkout in COUNTLY_SDK_PATH (this repository by default), so that CI
# builds the same benchmarks against the base branch's SDK and against the head's. The SDK is built as an app with
# persistence builds it: static, with the vendored SQLite, and with the benchmark's own HTTP client. SQLite gets its
# preupdate hook, which the work counts read; both sides get the same SQLite.
cmake_minimum_required(VERSION 3.13...3.31)
project(countly_benchmarks LANGUAGES C CXX)

set(COUNTLY_SDK_PATH "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH "The SDK checkout to benchmark")
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(COUNTLY_USE_SQLITE ON CACHE BOOL "" FORCE)
set(COUNTLY_USE_CUSTOM_HTTP ON CACHE BOOL "" FORCE)
set(COUNTLY_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(COUNTLY_BUILD_SAMPLE OFF CACHE BOOL "" FORCE)
add_subdirectory(${COUNTLY_SDK_PATH} sdk)
target_compile_definitions(countly PRIVATE SQLITE_ENABLE_PREUPDATE_HOOK)

add_executable(countly-benchmarks main.cpp support.cpp instruction_counter.cpp work_counts.cpp call_cost.cpp)
target_include_directories(countly-benchmarks PRIVATE ${COUNTLY_SDK_PATH}/vendor/sqlite3)
target_compile_definitions(countly-benchmarks PRIVATE SQLITE_ENABLE_PREUPDATE_HOOK)
target_link_libraries(countly-benchmarks countly)
set_target_properties(countly-benchmarks PROPERTIES CXX_STANDARD 14 CXX_STANDARD_REQUIRED YES CXX_EXTENSIONS NO)
