cmake_minimum_required(VERSION 3.20)
# MiniSWE++ (Chat Completions client and Bash execution environment), built against a published Chromium Foundation release
# package (downloaded on first configure; this repository contains no Chromium source).
#
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build
#   ctest --test-dir build --output-on-failure
#
# Options (all cache variables):
#   FOUNDATION_VERSION          release tag to download            (default v0.3.0)
#   FOUNDATION_ARCH             target CPU: x86_64 (default) or aarch64. The build itself
#                               always runs on x86-64, so aarch64 is a cross build; give
#                               it a build directory of its own.
#   FOUNDATION_PACKAGE_DIR      an already unpacked package (skips the download)
#   FOUNDATION_PACKAGE_SHA256   optional SHA-256 of the package archive
#   MINISWE_INTEGRATION_TESTS   build the mock-server integration tests (default ON). They
#                               need Chromium's net/server sources, which are not in the
#                               prebuilt library; they are extracted from the release's
#                               source snapshot (MINISWE_SNAPSHOT_ARCHIVE selects a local
#                               copy, MINISWE_SNAPSHOT_SHA256 checks a download).
#
# CMAKE_BUILD_TYPE=Debug selects the package's Debug libraries (DCHECKs enabled); anything
# else selects Release. Only single-configuration generators are supported.
set(FOUNDATION_VERSION "v0.3.0" CACHE STRING "Foundation release tag")
set(FOUNDATION_ARCH "x86_64" CACHE STRING "Target CPU: x86_64 or aarch64")
set_property(CACHE FOUNDATION_ARCH PROPERTY STRINGS x86_64 aarch64)
if(NOT FOUNDATION_ARCH MATCHES "^(x86_64|aarch64)$")
  message(FATAL_ERROR "FOUNDATION_ARCH must be x86_64 or aarch64, not \"${FOUNDATION_ARCH}\"")
endif()
set(FOUNDATION_PACKAGE_DIR "" CACHE PATH "Unpacked Foundation package; empty downloads one")
set(FOUNDATION_PACKAGE_SHA256 "" CACHE STRING "Optional SHA-256 of the package archive")
option(MINISWE_INTEGRATION_TESTS "Build the mock-server integration tests" ON)
set(MINISWE_SNAPSHOT_ARCHIVE "" CACHE FILEPATH "Local foundation-snapshot-*-source.tar.zst")
set(MINISWE_SNAPSHOT_SHA256 "" CACHE STRING "Optional SHA-256 of the snapshot download")

set(_base_url "https://github.com/bugparty/chromium-foundation/releases/download/${FOUNDATION_VERSION}")

# Download-and-verify helper; must run before project() for the package.
function(_miniswe_fetch url out sha256)
  if(sha256)
    set(_hash EXPECTED_HASH SHA256=${sha256})
  else()
    set(_hash "")
  endif()
  message(STATUS "Downloading ${url}")
  file(DOWNLOAD "${url}" "${out}" ${_hash} STATUS _status SHOW_PROGRESS)
  list(GET _status 0 _code)
  if(NOT _code EQUAL 0)
    file(REMOVE "${out}")
    message(FATAL_ERROR "Could not download ${url}: ${_status}")
  endif()
endfunction()

if(FOUNDATION_PACKAGE_DIR)
  set(_pkg "${FOUNDATION_PACKAGE_DIR}")
else()
  set(_root "${CMAKE_BINARY_DIR}/foundation-package")
  set(_pkg "${_root}/foundation-prebuilt")
  if(NOT EXISTS "${_pkg}/cmake/FoundationToolchain.cmake")
    set(_archive "${CMAKE_BINARY_DIR}/foundation-prebuilt.tar.zst")
    _miniswe_fetch("${_base_url}/foundation-prebuilt-${FOUNDATION_VERSION}-linux-${FOUNDATION_ARCH}.tar.zst"
                   "${_archive}" "${FOUNDATION_PACKAGE_SHA256}")
    file(ARCHIVE_EXTRACT INPUT "${_archive}" DESTINATION "${_root}")
    file(REMOVE "${_archive}")
  endif()
endif()
if(NOT EXISTS "${_pkg}/cmake/FoundationToolchain.cmake")
  message(FATAL_ERROR "${_pkg} is not a Foundation package (no cmake/FoundationToolchain.cmake)")
endif()
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Release or Debug" FORCE)
endif()
# Before project(): the toolchain file selects the compiler.
set(CMAKE_TOOLCHAIN_FILE "${_pkg}/cmake/FoundationToolchain.cmake")
list(APPEND CMAKE_PREFIX_PATH "${_pkg}")

project(miniswe_cpp CXX)
# A package unpacked earlier, or given by FOUNDATION_PACKAGE_DIR, may be for the other CPU.
if(NOT CMAKE_SYSTEM_PROCESSOR STREQUAL FOUNDATION_ARCH)
  message(FATAL_ERROR "${_pkg} is for ${CMAKE_SYSTEM_PROCESSOR}, but FOUNDATION_ARCH is "
                      "${FOUNDATION_ARCH}. Use a build directory for each CPU.")
endif()
find_package(Foundation REQUIRED CONFIG)

add_library(chat_completion_client STATIC
  src/miniswe/model/openai/chat_completion_client.cc
  src/miniswe/model/openai/chat_completion_decoder.cc
  src/miniswe/model/openai/chat_completion_encoder.cc
  src/miniswe/model/openai/chat_completion_types.cc
  src/miniswe/model/openai/model_info.cc
  src/miniswe/model/openai/stream_accumulator.cc
  src/miniswe/transport/http_client.cc
  src/miniswe/transport/sse_decoder.cc)
target_include_directories(chat_completion_client PUBLIC "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}")
target_link_libraries(chat_completion_client PUBLIC foundation::foundation)

# Command execution environment: independent of the Chat Completions client.
add_library(environment STATIC src/miniswe/environment/environment_types.cc)
target_include_directories(environment PUBLIC "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}")
target_link_libraries(environment PUBLIC foundation::foundation)
add_library(local_environment STATIC
  src/miniswe/environment/local/local_environment.cc
  src/miniswe/environment/local/output_collector.cc
  src/miniswe/environment/local/process_lifecycle.cc)
target_link_libraries(local_environment PUBLIC environment)

# Coroutine Task, stop, and awaiters. Depends only on the Foundation (ADR 0008).
add_library(async STATIC
  src/miniswe/async/stop_signal.cc
  src/miniswe/async/task.cc)
target_include_directories(async PUBLIC "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}")
target_link_libraries(async PUBLIC foundation::foundation)

add_executable(bash_cli examples/bash_cli.cc)
target_link_libraries(bash_cli PRIVATE local_environment)

add_executable(environment_bench bench/environment_bench.cc)
target_link_libraries(environment_bench PRIVATE local_environment)

# Jinja templates: minja (the maintained fork) and the nlohmann/json it needs, both
# header-only, pinned by hash. Only template_renderer.cc sees them (ADR 0003).
set(_third "${CMAKE_BINARY_DIR}/third_party")
if(NOT EXISTS "${_third}/minja/minja.hpp")
  _miniswe_fetch(
    "https://raw.githubusercontent.com/ochafik/minja/143465ab2f924f7729a8ca5313a12fb83a106d6d/include/minja/minja.hpp"
    "${_third}/minja/minja.hpp" ac3bb2d3faee7b4b41467feef70a0b7ed6010bf4a32996db836016bcabe94c1b)
endif()
if(NOT EXISTS "${_third}/nlohmann/json.hpp")
  _miniswe_fetch("https://github.com/nlohmann/json/releases/download/v3.12.0/json.hpp"
    "${_third}/nlohmann/json.hpp" aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63)
endif()
add_library(template_renderer STATIC src/miniswe/harness/mini/template_renderer.cc)
target_include_directories(template_renderer SYSTEM PRIVATE "${_third}")
target_include_directories(template_renderer PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_include_directories(template_renderer PRIVATE "${CMAKE_SOURCE_DIR}/src")
set_source_files_properties(src/miniswe/harness/mini/template_renderer.cc
  PROPERTIES COMPILE_OPTIONS "-fexceptions;-frtti")
target_link_libraries(template_renderer PRIVATE foundation::foundation)

# Keys, text editing and drawing of the interactive terminal: no I/O, no agent.
add_library(terminal STATIC
  src/miniswe/terminal/editor.cc
  src/miniswe/terminal/key_decoder.cc
  src/miniswe/terminal/live_screen.cc
  src/miniswe/terminal/menu.cc)
target_include_directories(terminal PUBLIC "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}")
target_link_libraries(terminal PUBLIC foundation::foundation)

# ACP (Agent Client Protocol): JSON-RPC over a pair of file descriptors.
add_library(acp STATIC
  src/miniswe/acp/connection.cc
  src/miniswe/acp/json_line.cc)
target_include_directories(acp PUBLIC "${CMAKE_SOURCE_DIR}/src" "${CMAKE_SOURCE_DIR}")
target_link_libraries(acp PUBLIC foundation::foundation)

# What the two agent harnesses share. They do not depend on each other.
add_library(harness_common STATIC
  src/miniswe/harness/common/chat_history.cc
  src/miniswe/harness/common/sanitize.cc
  src/miniswe/harness/common/shell_command.cc)
target_link_libraries(harness_common PUBLIC chat_completion_client environment)

# A port of mini-swe-agent.
add_library(mini STATIC
  src/miniswe/harness/mini/default_agent.cc
  src/miniswe/harness/mini/interactive_agent.cc
  src/miniswe/harness/mini/toolcall.cc)
target_link_libraries(mini PUBLIC harness_common
                      PRIVATE template_renderer async)

# A port of pi's agent harness.
add_library(pi STATIC
  src/miniswe/harness/pi/agent.cc
  src/miniswe/harness/pi/commands.cc
  src/miniswe/harness/pi/compaction.cc
  src/miniswe/harness/pi/session.cc
  src/miniswe/harness/pi/session_store.cc
  src/miniswe/harness/pi/skill_frontmatter.cc
  src/miniswe/harness/pi/skills.cc
  src/miniswe/harness/pi/system_prompt.cc
  src/miniswe/harness/pi/text_view.cc
  src/miniswe/harness/pi/tool.cc
  src/miniswe/harness/pi/tools/bash_tool.cc
  src/miniswe/harness/pi/tools/edit_diff.cc
  src/miniswe/harness/pi/tools/file_tools.cc
  src/miniswe/harness/pi/tools/output_accumulator.cc
  src/miniswe/harness/pi/tools/path_utils.cc
  src/miniswe/harness/pi/tools/truncate.cc)
target_link_libraries(pi PUBLIC harness_common
                      PRIVATE async)

add_executable(miniswe
  src/miniswe/cli/miniswe_main.cc
  src/miniswe/cli/pi_acp.cc
  src/miniswe/cli/pi_terminal_ui.cc
  src/miniswe/cli/terminal_mode.cc)
target_link_libraries(miniswe PRIVATE mini pi local_environment terminal acp)

add_executable(chat_cli examples/chat_cli.cc)
target_link_libraries(chat_cli PRIVATE chat_completion_client)

enable_testing()
add_executable(chat_completion_unittests
  tests/unit/protocol_unittest.cc
  tests/unit/sse_decoder_unittest.cc
  tests/unit/unittest_main.cc)
target_link_libraries(chat_completion_unittests PRIVATE chat_completion_client)
add_test(NAME chat_completion_unittests COMMAND chat_completion_unittests)

add_executable(environment_unittests
  tests/unit/environment_unittest.cc
  tests/unit/unittest_main.cc)
target_link_libraries(environment_unittests PRIVATE local_environment)
add_test(NAME environment_unittests COMMAND environment_unittests)

add_executable(agent_unittests
  tests/unit/agent_unittest.cc
  tests/unit/unittest_main.cc)
target_link_libraries(agent_unittests PRIVATE mini)
add_test(NAME agent_unittests COMMAND agent_unittests)

add_executable(async_unittests
  tests/unit/async_unittest.cc
  tests/integration/environment_integration_main.cc)
target_link_libraries(async_unittests PRIVATE async)
add_test(NAME async_unittests COMMAND async_unittests)

add_executable(terminal_unittests
  tests/unit/terminal_unittest.cc
  tests/unit/unittest_main.cc)
target_link_libraries(terminal_unittests PRIVATE terminal)
add_test(NAME terminal_unittests COMMAND terminal_unittests)

add_executable(pi_unittests
  tests/unit/pi_unittest.cc
  tests/unit/unittest_main.cc)
target_link_libraries(pi_unittests PRIVATE pi)
add_test(NAME pi_unittests COMMAND pi_unittests)

add_executable(acp_unittests
  tests/unit/acp_unittest.cc
  tests/integration/environment_integration_main.cc)
target_link_libraries(acp_unittests PRIVATE acp)
add_test(NAME acp_unittests COMMAND acp_unittests)

add_executable(environment_integration_tests
  tests/integration/environment_integration_test.cc
  tests/integration/environment_integration_main.cc)
target_link_libraries(environment_integration_tests PRIVATE local_environment)
add_test(NAME environment_integration_tests COMMAND environment_integration_tests)

if(MINISWE_INTEGRATION_TESTS)
  # Chromium's net/server (an in-process HTTP server) is the mock provider.
  set(_snap_root "${CMAKE_BINARY_DIR}/snapshot-files")
  if(NOT EXISTS "${_snap_root}/snapshot/src/net/server/http_server.cc")
    set(_snap "${MINISWE_SNAPSHOT_ARCHIVE}")
    if(NOT _snap)
      set(_snap "${CMAKE_BINARY_DIR}/foundation-snapshot.tar.zst")
      if(NOT EXISTS "${_snap}")
        _miniswe_fetch("${_base_url}/foundation-snapshot-${FOUNDATION_VERSION}-source.tar.zst"
                       "${_snap}" "${MINISWE_SNAPSHOT_SHA256}")
      endif()
    endif()
    file(ARCHIVE_EXTRACT INPUT "${_snap}" DESTINATION "${_snap_root}"
         PATTERNS
           "snapshot/src/net/server/*"
           "snapshot/src/net/websockets/websocket_deflater.*"
           "snapshot/src/net/websockets/websocket_inflater.*"
           "snapshot/src/net/websockets/websocket_deflate_parameters.*"
           "snapshot/src/net/websockets/websocket_extension.*"
           "snapshot/src/net/websockets/websocket_extension_parser.*"
           "snapshot/src/net/websockets/websocket_handshake_challenge.*")
  endif()
  set(_net "${_snap_root}/snapshot/src/net")
  add_library(test_http_server STATIC
    "${_net}/server/http_connection.cc"
    "${_net}/server/http_server.cc"
    "${_net}/server/http_server_request_info.cc"
    "${_net}/server/http_server_response_info.cc"
    "${_net}/server/web_socket.cc"
    "${_net}/server/web_socket_encoder.cc"
    "${_net}/websockets/websocket_deflate_parameters.cc"
    "${_net}/websockets/websocket_deflater.cc"
    "${_net}/websockets/websocket_extension.cc"
    "${_net}/websockets/websocket_extension_parser.cc"
    "${_net}/websockets/websocket_handshake_challenge.cc"
    "${_net}/websockets/websocket_inflater.cc")
  target_link_libraries(test_http_server PUBLIC foundation::foundation)

  add_executable(chat_completion_integration_tests
    tests/integration/client_integration_test.cc
    tests/integration/integration_main.cc
    tests/integration/live_smoke_test.cc)
  target_link_libraries(chat_completion_integration_tests
    PRIVATE chat_completion_client test_http_server)
  add_test(NAME chat_completion_integration_tests
           COMMAND chat_completion_integration_tests)

  # The scripted model of the agent tests is the same mock server.
  add_executable(agent_integration_tests
    tests/integration/agent_integration_test.cc
    tests/integration/environment_integration_main.cc)
  target_link_libraries(agent_integration_tests
    PRIVATE mini local_environment test_http_server)
  add_test(NAME agent_integration_tests COMMAND agent_integration_tests)

  add_executable(pi_integration_tests
    tests/integration/pi_agent_test.cc
    tests/integration/pi_session_test.cc
    tests/integration/pi_tools_test.cc
    tests/integration/environment_integration_main.cc)
  target_link_libraries(pi_integration_tests PRIVATE pi local_environment test_http_server)
  add_test(NAME pi_integration_tests COMMAND pi_integration_tests)

  # The real program on a pseudo-terminal, against the scripted model.
  add_executable(terminal_ui_tests
    tests/integration/terminal_ui_test.cc
    tests/integration/environment_integration_main.cc)
  target_link_libraries(terminal_ui_tests
    PRIVATE chat_completion_client environment test_http_server)
  target_compile_definitions(terminal_ui_tests PRIVATE MINISWE_PROGRAM="$<TARGET_FILE:miniswe>")
  add_dependencies(terminal_ui_tests miniswe)
  add_test(NAME terminal_ui_tests COMMAND terminal_ui_tests)

  # The real program on pipes, as an ACP agent, against the scripted model.
  add_executable(acp_tests
    tests/integration/acp_test.cc
    tests/integration/environment_integration_main.cc)
  target_link_libraries(acp_tests
    PRIVATE chat_completion_client environment test_http_server)
  target_compile_definitions(acp_tests PRIVATE MINISWE_PROGRAM="$<TARGET_FILE:miniswe>")
  add_dependencies(acp_tests miniswe)
  add_test(NAME acp_tests COMMAND acp_tests)
endif()
