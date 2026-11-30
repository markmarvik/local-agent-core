#include "hyperqwen_client.hpp"
#include "context_manager.hpp"
#include "hierarchy.hpp"
#include "tool_registry.hpp"
#include "scheduler.hpp"
#include "agent.hpp"

#include <iostream>
#include <string>
#include <memory>
#include <filesystem>

int main() {
    std::cout << "local-agent-core — Head of Staff\n";
    std::cout << "HyperQwen expected at http://127.0.0.1:18020/v1\n\n";

    auto client = std::make_shared<HyperQwenClient>();
    auto data_dir = std::filesystem::path(std::getenv("HOME")) / ".local" / "share" / "local-agent-core";
    std::filesystem::create_directories(data_dir / "agents");

    auto cm = std::make_shared<ContextManager>(data_dir);
    Hierarchy hierarchy(cm, client);
    ToolRegistry tools;
    Scheduler scheduler;

    // TODO: register basic tools here
    // tools.register_tool("read_file", ...);

    // Ensure Head of Staff exists
    std::string hos_id = "head-of-staff";
    try {
        hierarchy.switch_to(hos_id);
    } catch (...) {
        // Create on first run
        std::string prompt = R"(You are the Head of Staff. The human talks only to you.
You manage a hierarchy of agents (Project Managers and Workers).
Break complex work into clear tasks, create the right agents, sequence or parallelize them, and report results clearly.)";
        hos_id = hierarchy.create_agent("head_of_staff", prompt, "", "Main coordination");
        hierarchy.switch_to(hos_id);
    }

    std::string line;
    while (std::cout << "you> " && std::getline(std::cin, line)) {
        if (line == "/exit" || line == "/quit") break;
        if (line.empty()) continue;

        // TODO: full loop — add user message, call client, handle tools, compact if needed, tick scheduler
        auto& ctx = hierarchy.current();
        ctx.add_message({"user", line, {}, {}});

        // Placeholder: direct call for now
        std::string reply = client->chat(ctx.messages);
        ctx.add_message({"assistant", reply, {}, {}});
        cm->save(ctx);

        std::cout << reply << "\n\n";

        if (cm->needs_compaction(ctx)) {
            std::cout << "[compacting...]\n";
            cm->compact(ctx, *client);
        }

        scheduler.tick();
    }

    return 0;
}
