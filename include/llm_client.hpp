#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "http.hpp"
#include "json.hpp"

namespace la {

struct LlmUsage {
    std::string call_id;
    std::string task_id;
    std::string subagent_id;
    std::optional<std::string> session_id;
    std::string model;
    std::optional<long long> prompt_tokens;
    std::optional<long long> completion_tokens;
    std::optional<long long> total_tokens;
    std::optional<long long> ttft_ms;
    std::optional<long long> duration_ms;
    std::optional<double> prompt_tok_s;
    std::optional<double> gen_tok_s;
    std::optional<std::string> finish_reason;
    std::optional<std::string> error_code;
};

struct LlmChatResult {
    std::string content;
    LlmUsage usage;
};

void apply_usage_rates(LlmUsage& u);

int max_concurrent_llm();
std::string llm_slot_dir();

class LlmSlot {
public:
    explicit LlmSlot(const std::string& base_url, std::function<bool()> should_stop = {});
    ~LlmSlot();
    LlmSlot(const LlmSlot&) = delete;
    LlmSlot& operator=(const LlmSlot&) = delete;
    bool held() const { return fd_ >= 0; }
    bool canceled() const { return canceled_; }

private:
    int fd_ = -1;
    bool canceled_ = false;
};

void set_llm_slot_stop(std::function<bool()> fn);
bool safe_private_dir(const std::string& dir);
Json llm_usage_to_json(const LlmUsage& u);
LlmUsage llm_usage_from_json(const Json& j);

class LlmError : public std::runtime_error {
public:
    explicit LlmError(const std::string& what) : std::runtime_error(what) {}
    LlmError(const std::string& what, std::string code, LlmUsage usage)
        : std::runtime_error(what), code_(std::move(code)), usage_(std::move(usage)) {}
    const std::string& code() const { return code_; }
    const LlmUsage& usage() const { return usage_; }

private:
    std::string code_;
    LlmUsage usage_;
};

struct LlmMessage {
    std::string role;
    std::string content;

    Json to_json() const {
        Json j = Json::object();
        j.set("role", role);
        j.set("content", content);
        return j;
    }
};

class LlmClient {
public:
    struct Options {
        std::string base_url = "http://127.0.0.1:18020/v1";
        std::string model;
        std::string api_key;
        int timeout_ms = 600000;
        std::function<bool()> should_stop;
        long long max_tokens = 0;
    };

    LlmClient(Options opts, std::shared_ptr<HttpTransport> transport)
        : opts_(std::move(opts)), transport_(std::move(transport)) {}

    std::string chat(const std::vector<LlmMessage>& messages);
    LlmChatResult chat_detailed(const std::vector<LlmMessage>& messages);

    const Options& options() const { return opts_; }

private:
    Options opts_;
    std::shared_ptr<HttpTransport> transport_;
};

}  // namespace la
