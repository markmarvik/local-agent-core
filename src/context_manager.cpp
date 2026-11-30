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
    // TODO: deserialize messages, children, metadata
    return ctx;
}

void ContextManager::save(const AgentContext& ctx) {
    auto path = agent_path(ctx.id);
    json j;
    j["id"] = ctx.id;
    j["role"] = ctx.role;
    j["system_prompt"] = ctx.system_prompt;
    j["estimated_tokens"] = ctx.estimated_tokens;
    j["parent_id"] = ctx.parent_id;
    j["status"] = ctx.status;
    // TODO: serialize messages etc.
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
