#pragma once

#include <string>
#include <vector>

#include "http.hpp"
#include "llm_client.hpp"

namespace la {

struct CatalogModel {
    std::string id;
    bool enabled = true;
};

struct ModelCatalog {
    std::vector<CatalogModel> models;
    std::string source;
};

std::string pi_models_file();

ModelCatalog load_model_catalog(HttpTransport* transport, const LlmClient::Options& llm_opts);

bool validate_model_id(const std::string& id, HttpTransport* transport, const LlmClient::Options& llm_opts,
                       std::string& err_code, std::string& err_msg);

inline constexpr long long kDefaultTaskMaxCalls = 256;
inline constexpr long long kDefaultTaskMaxPromptTokens = 1500000;

long long env_task_max_calls();
long long env_task_max_prompt_tokens();
long long effective_max_calls(long long per_task);
long long effective_max_prompt_tokens(long long per_task);

}  // namespace la
