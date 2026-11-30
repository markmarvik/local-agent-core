#pragma once

#include <functional>
#include <map>
#include <string>
#include <vector>

using ToolFunction = std::function<std::string(const std::string& args_json)>;

class ToolRegistry {
public:
    void register_tool(const std::string& name, ToolFunction fn, const std::string& description);

    bool has(const std::string& name) const;
    std::string call(const std::string& name, const std::string& args_json);

    // Returns a system-prompt fragment describing available tools
    std::string tools_prompt_fragment() const;

private:
    struct Tool {
        ToolFunction fn;
        std::string description;
    };
    std::map<std::string, Tool> tools_;
};
