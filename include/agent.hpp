#pragma once

#include <string>
#include <vector>
#include <map>
#include <optional>

struct Message {
    std::string role;          // "system", "user", "assistant", "tool"
    std::string content;
    std::optional<std::string> tool_call_id;
    std::optional<std::string> name;  // tool name when role == "tool"
};

struct AgentContext {
    std::string id;
    std::string role;                  // "head_of_staff", "project_manager", "worker"
    std::string system_prompt;
    std::vector<Message> messages;
    size_t estimated_tokens = 0;
    std::string parent_id;
    std::vector<std::string> children;
    std::string status = "active";     // active, waiting, done, compacted
    std::map<std::string, std::string> metadata;

    // Helper
    void add_message(const Message& m) { messages.push_back(m); }
};
