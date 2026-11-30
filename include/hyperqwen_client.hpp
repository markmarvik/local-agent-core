#pragma once

#include "agent.hpp"
#include <string>
#include <functional>

class HyperQwenClient {
public:
    explicit HyperQwenClient(std::string base_url = "http://127.0.0.1:18020/v1",
                             std::string api_key = "");

    // Non-streaming for simplicity in early versions; streaming can be added later.
    std::string chat(const std::vector<Message>& messages,
                     int max_tokens = 4096,
                     const std::string& model = "hyperqwen");

    // Optional streaming callback
    using StreamCallback = std::function<void(const std::string& delta)>;
    std::string chat_stream(const std::vector<Message>& messages,
                            StreamCallback cb,
                            int max_tokens = 4096,
                            const std::string& model = "hyperqwen");

private:
    std::string base_url_;
    std::string api_key_;
};
