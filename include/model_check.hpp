#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "http.hpp"
#include "llm_client.hpp"

namespace la {

struct ModelRecord {
    std::string id;
    std::string root;
    std::string owned_by;
    std::string metadata_text;
    long long max_model_len = 0;
};

struct ResolvedModel {
    std::string id;
    long long max_model_len = 163840;
};

bool is_qwen_3_8_or_newer(std::string_view text);

std::vector<std::string> parse_models_list(const Json& body);
std::vector<ModelRecord> parse_model_records(const Json& body);

std::vector<std::string> model_allowlist();
bool is_model_allowlisted(std::string_view id);
bool model_is_qwen_3_8_or_newer(const ModelRecord& rec);

std::string pick_model(const std::vector<std::string>& ids, const std::string& preferred);
ResolvedModel pick_resolved_model(const std::vector<ModelRecord>& records, const std::string& preferred);

std::string resolve_model(HttpTransport& transport, const LlmClient::Options& opts);
ResolvedModel resolve_model_info(HttpTransport& transport, const LlmClient::Options& opts);

inline constexpr long long kDefaultContextTokens = 163840;
long long default_context_tokens(long long reported_max_model_len);
long long compact_threshold(long long context_tokens, long long compact_at = 0, long long reply_reserve = 4096);

}  // namespace la
