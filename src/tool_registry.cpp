#include "tool_registry.hpp"

void ToolRegistry::register_tool(const std::string& name, ToolFunction fn, const std::string& description) {
    tools_[name] = {std::move(fn), description};
}

bool ToolRegistry::has(const std::string& name) const {
    return tools_.count(name) > 0;
}

std::string ToolRegistry::call(const std::string& name, const std::string& args_json) {
    auto it = tools_.find(name);
    if (it == tools_.end()) return "error: unknown tool " + name;
    return it->second.fn(args_json);
}

std::string ToolRegistry::tools_prompt_fragment() const {
    std::string s = "Available tools:\n";
    for (const auto& [name, tool] : tools_) {
        s += "- " + name + ": " + tool.description + "\n";
    }
    return s;
}
