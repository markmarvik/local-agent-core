#pragma once

#include <functional>
#include <string>
#include <vector>

#include "llm_client.hpp"

namespace la {

struct PiRunOptions {
    std::string cwd;
    std::string prompt;
    std::string session_dir;
    std::string bin;
    std::string thinking;
    std::string model;
    int timeout_ms = 0;
    long long max_session_tokens = 0;
    std::function<bool()> should_stop;
    std::function<void(const LlmUsage&)> on_usage;
    std::function<void()> on_tick;
    std::function<void(long long pgid)> on_started;
};

struct PiRunResult {
    int exit_code = -1;
    bool settled = false;
    bool aborted = false;
    bool ok = false;
    bool stopped = false;
    bool capped = false;
    std::string text;
    std::string error;
    std::string session_dir;
    std::vector<LlmUsage> usages;
};

std::vector<LlmUsage> read_pi_session_usage(const std::string& session_dir, long long since_ms);

std::string default_pi_bin();
std::string default_pi_thinking();
int default_pi_timeout_ms();
long long pi_session_budget_tokens();
long long pi_step_cap_tokens();
bool pi_session_has_history(const std::string& session_dir);
std::string default_pi_session_dir(const std::string& task_id, const std::string& step_id);
bool valid_step_id(const std::string& id);
bool valid_pi_session_dir(const std::string& dir, const std::string& task_id);
std::string resolve_pi_bin(const std::string& bin, const std::string& path, std::string& err);
std::vector<std::string> pi_child_env(const std::string& path);

PiRunResult run_pi(const PiRunOptions& opts);

using PiRunner = std::function<PiRunResult(const PiRunOptions&)>;
void set_pi_runner_for_test(PiRunner fn);
void clear_pi_runner_for_test();
PiRunner active_pi_runner();

}  // namespace la
