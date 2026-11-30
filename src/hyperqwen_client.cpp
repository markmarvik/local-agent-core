#include "hyperqwen_client.hpp"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <sstream>
#include <stdexcept>

using json = nlohmann::json;

static size_t write_callback(void* contents, size_t size, size_t nmemb, void* userp) {
    ((std::string*)userp)->append((char*)contents, size * nmemb);
    return size * nmemb;
}

HyperQwenClient::HyperQwenClient(std::string base_url, std::string api_key)
    : base_url_(std::move(base_url)), api_key_(std::move(api_key)) {}

std::string HyperQwenClient::chat(const std::vector<Message>& messages, int max_tokens, const std::string& model) {
    json body;
    body["model"] = model;
    body["max_tokens"] = max_tokens;
    body["stream"] = false;

    json msgs = json::array();
    for (const auto& m : messages) {
        json jm;
        jm["role"] = m.role;
        jm["content"] = m.content;
        if (m.tool_call_id) jm["tool_call_id"] = *m.tool_call_id;
        if (m.name) jm["name"] = *m.name;
        msgs.push_back(jm);
    }
    body["messages"] = msgs;

    std::string payload = body.dump();
    std::string response;

    CURL* curl = curl_easy_init();
    if (!curl) throw std::runtime_error("curl init failed");

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    if (!api_key_.empty()) {
        std::string auth = "Authorization: Bearer " + api_key_;
        headers = curl_slist_append(headers, auth.c_str());
    }

    std::string url = base_url_ + "/chat/completions";
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);

    CURLcode res = curl_easy_perform(curl);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        throw std::runtime_error(std::string("curl failed: ") + curl_easy_strerror(res));
    }

    auto j = json::parse(response);
    if (j.contains("choices") && !j["choices"].empty()) {
        return j["choices"][0]["message"]["content"].get<std::string>();
    }
    return response; // fallback
}

std::string HyperQwenClient::chat_stream(const std::vector<Message>&, StreamCallback, int, const std::string&) {
    // TODO: implement SSE streaming
    return chat({}, 0); // placeholder
}
