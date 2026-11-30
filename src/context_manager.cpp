#include "context_manager.hpp"
#include "hyperqwen_client.hpp"
#include <nlohmann/json.hpp>
#include <fstream>
#include <stdexcept>

using json = nlohmann::json;

ContextManager::ContextManager(std::filesystem::path data_dir) : data_dir_(std::move(data_dir)) {}

std::filesystem::path ContextManager::agent_path(const std::string& id) const {
    return data_dir_ / "agents" / (id + ".json");
}

AgentContext ContextManager::load(const std::string& id) {
    auto path = agent_path(id);
    if (!std::filesystem::exists(path)) {
        throw std::runtime_error("agent not found: " + id);
    }
    std::ifstream f(path);
    json j;
    f >> j;
    AgentContext ctx;
    ctx.id = j.value("id", id);
    ctx.role = j.value("role", "");
    ctx.system_prompt = j.value("system_prompt", "");
    ctx.estimated_tokens = j.value("estimated_tokens", 0);
    ctx.parent_id = j.value("parent_id", "");
    ctx.status = j.value("status", "active");

    if (j.contains("messages") && j["messages"].is_array()) {
        for (const auto& jm : j["messages"]) {
            Message m;
            m.role = jm.value("role", "");
            m.content = jm.value("content", "");
            if (jm.contains("tool_call_id") && !jm["tool_call_id"].is_null())
                m.tool_call_id = jm["tool_call_id"].get<std::string>();
            if (jm.contains("name") && !jm["name"].is_null())
                m.name = jm["name"].get<std::string>();
            ctx.messages.push_back(std::move(m));
        }
    }

    if (j.contains("children") && j["children"].is_array()) {
        for (const auto& c : j["children"]) {
            if (c.is_string()) ctx.children.push_back(c.get<std::string>());
        }
    }

    if (j.contains("metadata") && j["metadata"].is_object()) {
        for (auto& [k, v] : j["metadata"].items()) {
            if (v.is_string()) ctx.metadata[k] = v.get<std::string>();
        }
    }

    // Recalculate estimate
    ctx.estimated_tokens = estimate_tokens(ctx);
    return ctx;
}

void ContextManager::save(const AgentContext& ctx) {
    auto path = agent_path(ctx.id);
    json j;
    j["id"] = ctx.id;
    j["role"] = ctx.role;
    j["system_prompt"] = ctx.system_prompt;
    j["estimated_tokens"] = estimate_tokens(ctx);  // always fresh
    j["parent_id"] = ctx.parent_id;
    j["status"] = ctx.status;

    json msgs = json::array();
    for (const auto& m : ctx.messages) {
        json jm;
        jm["role"] = m.role;
        jm["content"] = m.content;
        if (m.tool_call_id) jm["tool_call_id"] = *m.tool_call_id;
        if (m.name) jm["name"] = *m.name;
        msgs.push_back(jm);
    }
    j["messages"] = msgs;

    j["children"] = ctx.children;

    json meta = json::object();
    for (const auto& [k, v] : ctx.metadata) meta[k] = v;
    j["metadata"] = meta;

    std::ofstream f(path);
    f << j.dump(2);
}

size_t ContextManager::estimate_tokens(const AgentContext& ctx) const {
    size_t chars = ctx.system_prompt.size();
    for (const auto& m : ctx.messages) chars += m.content.size();
    return chars / 4;  // rough
}

bool ContextManager::needs_compaction(const AgentContext& ctx, size_t threshold) const {
    return estimate_tokens(ctx) > threshold;
}

bool ContextManager::compact(AgentContext& ctx, HyperQwenClient& client) {
    // TODO: implement structured compaction call
    // For now, just mark and truncate
    if (ctx.messages.size() > 10) {
        ctx.messages.erase(ctx.messages.begin(), ctx.messages.end() - 5);
        ctx.status = "compacted";
        return true;
    }
    return false;
}
