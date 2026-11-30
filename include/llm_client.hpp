#pragma once

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "http.hpp"
#include "json.hpp"

namespace la {

// Thrown for every LLM failure: unreachable/busy upstream, timeout,
// non-200 status, malformed JSON, an "error" member, or a body that lacks
// a valid choices[0].message envelope.
class LlmError : public std::runtime_error {
public:
    explicit LlmError(const std::string& what) : std::runtime_error(what) {}
};

struct LlmMessage {
    std::string role;     // "system" | "user" | "assistant"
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
        std::string model = "local";
        std::string api_key;  // optional; sent as "Authorization: Bearer <key>"
        int timeout_ms = 30000;
    };

    LlmClient(Options opts, std::shared_ptr<HttpTransport> transport)
        : opts_(std::move(opts)), transport_(std::move(transport)) {}

    // Returns the assistant message content.
    // Throws LlmError when:
    //   - the transport fails (unreachable peer or timeout),
    //   - the upstream returns a non-200 status,
    //   - the body is not valid JSON,
    //   - the body contains an "error" member,
    //   - the body lacks a valid choices[0].message envelope.
    std::string chat(const std::vector<LlmMessage>& messages);

    const Options& options() const { return opts_; }

private:
    Options opts_;
    std::shared_ptr<HttpTransport> transport_;
};

}  // namespace la
