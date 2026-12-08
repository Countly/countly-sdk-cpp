# The App impact benchmark's app, built three times from the SDK checkout in COUNTLY_SDK_PATH (this repository by
# default): without the SDK, with it, and with it and no connection (FULL_QUEUE). The SDK is linked statically as an
# app gets it from its package manager: SQLite for its queue, the system's libcurl and OpenSSL. APP_SCREENS sets how
# many screens the app has, which sets its size; they are compiled once and linked into all three builds.
cmake_minimum_required(VERSION 3.13...3.31)
project(countly_launch_app LANGUAGES C CXX)

set(COUNTLY_SDK_PATH "${CMAKE_CURRENT_SOURCE_DIR}/../.." CACHE PATH "The SDK checkout to link")
set(APP_SCREENS 1000 CACHE STRING "How many screens the app has")
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED YES)
set(CMAKE_CXX_EXTENSIONS NO)

set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(COUNTLY_USE_SQLITE ON CACHE BOOL "" FORCE)
set(COUNTLY_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(COUNTLY_BUILD_SAMPLE OFF CACHE BOOL "" FORCE)
add_subdirectory(${COUNTLY_SDK_PATH} sdk)

set(SCREENS_DIR ${CMAKE_CURRENT_BINARY_DIR}/screens)
set(SCREEN_SOURCES ${SCREENS_DIR}/catalog.cpp)
math(EXPR LAST_SCREEN "${APP_SCREENS} - 1")
foreach(index RANGE ${LAST_SCREEN})
  list(APPEND SCREEN_SOURCES ${SCREENS_DIR}/screen_${index}.cpp)
endforeach()
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_command(
  OUTPUT ${SCREEN_SOURCES} ${SCREENS_DIR}/screens.hpp
  COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/screens.py ${SCREENS_DIR} ${APP_SCREENS}
  DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/screens.py
  COMMENT "Writing ${APP_SCREENS} screens")
add_library(app_screens STATIC ${SCREEN_SOURCES})
target_include_directories(app_screens PUBLIC ${SCREENS_DIR})

add_executable(launch-none launch_app.cpp)
target_link_libraries(launch-none app_screens)

add_executable(launch-sdk launch_app.cpp)
target_compile_definitions(launch-sdk PRIVATE WITH_SDK)
target_link_libraries(launch-sdk app_screens countly)

add_executable(launch-fullqueue launch_app.cpp)
target_compile_definitions(launch-fullqueue PRIVATE WITH_SDK FULL_QUEUE)
target_link_libraries(launch-fullqueue app_screens countly)
