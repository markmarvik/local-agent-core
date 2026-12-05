cmake_minimum_required(VERSION 3.16)
project(local_agent_core CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(lac_core
  src/json.cpp
  src/http.cpp
  src/llm_client.cpp
  src/agent.cpp
  src/web_server.cpp
  src/model_check.cpp
  src/api_auth.cpp
  src/task_store.cpp
  src/cli.cpp
  src/task_runner.cpp
  src/api_v1.cpp
  src/pi_invoker.cpp
  src/harness.cpp
  src/cron.cpp
  src/run_cmd.cpp
  src/git_work.cpp
  src/schedule_store.cpp
  src/model_select.cpp
  src/session_store.cpp)
target_include_directories(lac_core PUBLIC include)
find_package(Threads REQUIRED)
find_package(SQLite3 REQUIRED)
target_link_libraries(lac_core PUBLIC Threads::Threads SQLite3::SQLite3)

add_executable(local-agent-core src/main.cpp)
target_link_libraries(local-agent-core PRIVATE lac_core)

add_executable(test_core tests/test_core.cpp)
target_link_libraries(test_core PRIVATE lac_core)

add_executable(test_api tests/test_api.cpp)
target_link_libraries(test_api PRIVATE lac_core)

enable_testing()
add_test(NAME core COMMAND test_core)
add_test(NAME api COMMAND test_api)
