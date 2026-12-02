#pragma once

#include <string>
#include <vector>

namespace la {

struct CmdResult {
    int status = -1;
    std::string out;
    std::string err;
    bool timed_out = false;
    bool started = false;
};

CmdResult run_cmd(const std::vector<std::string>& argv, const std::string& cwd, int timeout_ms,
                  const std::vector<std::string>& env = {});

}  // namespace la
