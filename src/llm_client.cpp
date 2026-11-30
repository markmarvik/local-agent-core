#include "llm_client.hpp"

namespace la {

std::string LlmClient::chat(const std::vector<LlmMessage>& messages) {
    std::string host;
    int port = 0;
    std::string base;
    parse_http_url(opts_.base_url, host, port, base);
    std::string path = base;
    if (!path.empty() && path.back() == '/') path.pop_back();
    path += "/chat/completions";

    Json msgs = Json::array();
    for (const auto& m : messages)
        msgs.push_back(m.to_json());

    Json body = Json::object();
    body.set("model", opts_.model);
    body.set("messages", std::move(msgs));

    std::vector<std::pair<std::string, std::string>> headers = {
        {"Content-Type", "application/json"},
    };
    if (!opts_.api_key.empty())
        headers.push_back({"Authorization", "Bearer " + opts_.api_key});

    auto resp = transport_->request(host, port, "POST", path, headers, body.dump());
    if (!resp)
        throw LlmError("upstream LLM unreachable or busy: " + host + ":" + std::to_string(port));

    if (resp->status != 200)
        throw LlmError("upstream LLM returned HTTP " + std::to_string(resp->status));

    Json j;
    try {
        j = Json::parse(resp->body);
    } catch (const std::exception& e) {
        throw LlmError(std::string("upstream LLM returned non-JSON body: ") + e.what());
    }

    // Strict envelope check: an "error" member or a missing
    // choices[0].message envelope is always a failure. Never fall back to
    // returning the raw response body.
    if (j.contains("error")) {
        std::string detail = j.at("error").is_string() ? j.at("error").as_string() : j.at("error").dump();
        throw LlmError("upstream LLM error: " + detail);
    }
    const Json& choices = j.at("choices");
    if (!choices.is_array() || choices.size() == 0)
        throw LlmError("bad response shape: missing choices");
    const Json& message = choices.at(0).at("message");
    if (!message.is_object())
        throw LlmError("bad response shape: choices[0].message missing");
    const Json& content = message.at("content");
    if (!content.is_string())
        throw LlmError("bad response shape: choices[0].message.content missing");
    return content.as_string();
}

}  // namespace la
