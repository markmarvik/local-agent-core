#pragma once

#include <optional>

#include <string>
#include <vector>

#include "api_limits.hpp"

namespace la {

struct Cli {
    enum class Mode { Repl, Serve, Task };
    enum class TaskCmd { None, Submit, Status, Result, List, Cancel, Run };

    Mode mode = Mode::Repl;
    TaskCmd task = TaskCmd::None;
    std::string task_id;
    std::string prompt;
    std::string prompt_file;
    bool web = false;
    bool local_only = false;
    std::string bind = "0.0.0.0";
    bool bind_set = false;
    bool bind_ignored = false;
    int port = 8080;
    bool port_set = false;
    std::string state_dir;
    std::string llm_url = "http://127.0.0.1:18020/v1";
    std::string model;
    std::string api_key;
    int timeout_ms = 600000;
    bool timeout_set = false;
    std::string index_path;
    bool help = false;
    bool require_approval = false;
    std::optional<bool> supervise;
    std::string title;
    std::string cwd;
    std::string project;
    std::string idempotency_key;
    std::string kind;
    int panel_size = 0;
    std::string personas_file;
};

struct ParseStatus {
    bool ok = true;
    std::string error;
};

ParseStatus parse_cli(const std::vector<std::string>& args, Cli& cli);
std::string usage_text();
std::string read_prompt_source(const Cli& cli, std::string& err);

}  // namespace la
