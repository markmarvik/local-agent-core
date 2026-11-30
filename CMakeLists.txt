cmake_minimum_required(VERSION 3.20)
project(local-agent-core LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)

# nlohmann/json
FetchContent_Declare(
  nlohmann_json
  GIT_REPOSITORY https://github.com/nlohmann/json.git
  GIT_TAG v3.11.3
)
FetchContent_MakeAvailable(nlohmann_json)

# cpp-httplib (header-only)
FetchContent_Declare(
  httplib
  GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
  GIT_TAG v0.18.3
)
FetchContent_MakeAvailable(httplib)

# libcurl
find_package(CURL REQUIRED)

add_executable(local-agent-core
  src/main.cpp
  src/hyperqwen_client.cpp
  src/context_manager.cpp
  src/hierarchy.cpp
  src/scheduler.cpp
  src/tool_registry.cpp
)

target_include_directories(local-agent-core PRIVATE include)
target_link_libraries(local-agent-core PRIVATE
  nlohmann_json::nlohmann_json
  httplib::httplib
  CURL::libcurl
)

# Optional: sqlite3 later for timeline
# find_package(SQLite3)
# if(SQLite3_FOUND)
#   target_link_libraries(local-agent-core PRIVATE SQLite::SQLite3)
#   target_compile_definitions(local-agent-core PRIVATE HAVE_SQLITE)
# endif()
