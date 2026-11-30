#include "hierarchy.hpp"
#include <random>
#include <sstream>

static std::string make_id() {
    static std::mt19937 rng{std::random_device{}()};
    std::uniform_int_distribution<int> dist(0, 15);
    std::stringstream ss;
    for (int i = 0; i < 8; ++i) ss << std::hex << dist(rng);
    return ss.str();
}

Hierarchy::Hierarchy(std::shared_ptr<ContextManager> cm, std::shared_ptr<HyperQwenClient> client)
    : cm_(std::move(cm)), client_(std::move(client)) {}

std::string Hierarchy::create_agent(const std::string& role,
                                    const std::string& system_prompt,
                                    const std::string& parent_id,
                                    const std::string& initial_goal) {
    AgentContext ctx;
    ctx.id = make_id();
    ctx.role = role;
    ctx.system_prompt = system_prompt;
    ctx.parent_id = parent_id;
    ctx.metadata["goal"] = initial_goal;
    ctx.add_message({"system", system_prompt, {}, {}});
    cm_->save(ctx);
    return ctx.id;
}

void Hierarchy::switch_to(const std::string& id) {
    if (!current_id_.empty()) {
        cm_->save(current_ctx_);
    }
    current_ctx_ = cm_->load(id);
    current_id_ = id;
}

AgentContext& Hierarchy::current() { return current_ctx_; }
const AgentContext& Hierarchy::current() const { return current_ctx_; }

std::vector<std::string> Hierarchy::spawn_workers(const std::string&, int, const std::string&) {
    // TODO
    return {};
}
