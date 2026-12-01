#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "http.hpp"

namespace la {

bool token_equals(std::string_view a, std::string_view b);

enum class PrivateRead { ok, missing, unsafe, error };
PrivateRead read_private_file(const std::string& path, std::string& out);

std::string load_api_token(const std::string& path);
std::string load_or_create_api_token(const std::string& path);

std::string llm_key_path_from_env();
std::string resolve_llm_api_key(const std::string& explicit_key, std::string& warning);

std::optional<std::string> bearer_token(const HttpRequest& req);

bool authorize_bearer(const HttpRequest& req, const std::string& expected);

}  // namespace la
