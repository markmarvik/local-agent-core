#pragma once

#include <string>

#include "json.hpp"

namespace la {

struct GitBaseline {
    std::string sha;
    bool dirty = false;
    bool is_repo = false;
};

GitBaseline capture_git_baseline(const std::string& cwd);
Json git_diff_since(const std::string& cwd, const std::string& base_sha, std::string& err_code,
                    std::string& err_msg);

}  // namespace la
