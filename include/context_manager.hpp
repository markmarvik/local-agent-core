#pragma once

#include "agent.hpp"
#include <filesystem>
#include <string>

class ContextManager {
public:
    explicit ContextManager(std::filesystem::path data_dir);

    AgentContext load(const std::string& id);
    void save(const AgentContext& ctx);

    size_t estimate_tokens(const AgentContext& ctx) const;
    bool needs_compaction(const AgentContext& ctx, size_t threshold = 80000) const;

    // Calls HyperQwen to produce a structured summary, then rewrites the context.
    // Returns true if compaction happened.
    bool compact(AgentContext& ctx, class HyperQwenClient& client);

private:
    std::filesystem::path data_dir_;
    std::filesystem::path agent_path(const std::string& id) const;
};
