cmake_minimum_required(VERSION 3.16)

project(tinyweb VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9.0)
  message(FATAL_ERROR
    "TinyWeb needs GCC 9 or newer (a complete C++17 <filesystem> implementation). "
    "Please install a newer toolchain.")
endif()

set(WEB_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/web")
set(WEB_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(WEB_ASSETS_HEADER "${WEB_GEN_DIR}/web_assets.hpp")

add_custom_command(
  OUTPUT "${WEB_ASSETS_HEADER}"
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${WEB_GEN_DIR}"
  COMMAND "${CMAKE_COMMAND}"
          "-DINPUT_DIR=${WEB_SOURCE_DIR}"
          "-DOUTPUT=${WEB_ASSETS_HEADER}"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedWeb.cmake"
  DEPENDS
    "${WEB_SOURCE_DIR}/index.html"
    "${WEB_SOURCE_DIR}/style.css"
    "${WEB_SOURCE_DIR}/app.js"
    "${WEB_SOURCE_DIR}/favicon.svg"
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedWeb.cmake"
  COMMENT "Embedding web assets into a generated C++ header"
  VERBATIM
)

add_custom_target(tinyweb_web_assets DEPENDS "${WEB_ASSETS_HEADER}")

add_executable(tinyweb
  src/main.cpp
  src/net.cpp
  src/util.cpp
  src/http.cpp
  src/multipart.cpp
  src/server.cpp
)

add_dependencies(tinyweb tinyweb_web_assets)

target_include_directories(tinyweb PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${WEB_GEN_DIR}"
)

target_link_libraries(tinyweb PRIVATE Threads::Threads)

if(WIN32)
  target_link_libraries(tinyweb PRIVATE ws2_32)
  target_compile_definitions(tinyweb PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
  )
  if(MSVC)
    target_compile_definitions(tinyweb PRIVATE _WIN32_WINNT=0x0601)
  endif()
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(tinyweb PRIVATE -Wall -Wextra -Wpedantic)
endif()
if(MSVC)
  target_compile_options(tinyweb PRIVATE /W4 /utf-8)
endif()

install(TARGETS tinyweb RUNTIME DESTINATION bin)

option(TINYWEB_BUILD_TESTS "Build and register TinyWeb tests" ON)
if(TINYWEB_BUILD_TESTS)
  enable_testing()

  add_executable(tinyweb_core_tests
    tests/core_test.cpp
    src/util.cpp
    src/multipart.cpp
  )
  target_include_directories(tinyweb_core_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
  )
  target_link_libraries(tinyweb_core_tests PRIVATE Threads::Threads)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(tinyweb_core_tests PRIVATE -Wall -Wextra -Wpedantic)
  endif()
  if(MSVC)
    target_compile_options(tinyweb_core_tests PRIVATE /W4 /utf-8)
  endif()
  add_test(NAME tinyweb_core COMMAND "$<TARGET_FILE:tinyweb_core_tests>")

  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_FOUND)
    add_test(
      NAME tinyweb_smoke
      COMMAND "${Python3_EXECUTABLE}"
              "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke_test.py"
              --binary "$<TARGET_FILE:tinyweb>"
    )
    set_tests_properties(tinyweb_smoke PROPERTIES TIMEOUT 90)
  endif()
endif()
