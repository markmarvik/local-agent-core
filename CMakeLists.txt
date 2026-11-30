cmake_minimum_required(VERSION 3.16)
project(local_agent_core CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(lac_core
  src/json.cpp
  src/http.cpp
  src/llm_client.cpp
  src/agent.cpp
  src/web_server.cpp)
target_include_directories(lac_core PUBLIC include)
find_package(Threads REQUIRED)
target_link_libraries(lac_core PUBLIC Threads::Threads)

add_executable(local-agent-core src/main.cpp)
target_link_libraries(local-agent-core PRIVATE lac_core)

add_executable(test_core tests/test_core.cpp)
target_link_libraries(test_core PRIVATE lac_core)

enable_testing()
add_test(NAME core COMMAND test_core)
