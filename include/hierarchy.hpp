#pragma once

#include "agent.hpp"
#include "context_manager.hpp"
#include "hyperqwen_client.hpp"
#include <memory>
#include <string>

class Hierarchy {
public:
    Hierarchy(std::shared_ptr<ContextManager> cm, std::shared_ptr<HyperQwenClient> client);

    std::string create_agent(const std::string& role,
                             const std::string& system_prompt,
                             const std::string& parent_id,
                             const std::string& initial_goal);

    void switch_to(const std::string& id);
    AgentContext& current();
    const AgentContext& current() const;

    std::vector<std::string> spawn_workers(const std::string& task,
                                           int count,
                                           const std::string& parent_id);

private:
    std::shared_ptr<ContextManager> cm_;
    std::shared_ptr<HyperQwenClient> client_;
    std::string current_id_;
    AgentContext current_ctx_;
};
