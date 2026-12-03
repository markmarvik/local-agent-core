#include "model_select.hpp"

#include "json.hpp"
#include "model_check.hpp"

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace la {

namespace {

std::string slurp(const std::string& path) {
    std::ifstream in(path);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool json_nesting_ok(const std::string& s) {
    int depth = 0;
    bool in_str = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (in_str) {
            if (c == '\\') ++i;
            else if (c == '"') in_str = false;
        } else if (c == '"') {
            in_str = true;
        } else if (c == '[' || c == '{') {
            if (++depth > 64) return false;
        } else if (c == ']' || c == '}') {
            --depth;
        }
    }
    return true;
}

bool valid_model_id_shape(const std::string& id) {
    if (id.empty() || id.size() > 80) return false;
    if (id == "." || id == "..") return false;
    for (unsigned char c : id) {
        if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-' || c == '/')) return false;
    }
    if (id.find("..") != std::string::npos) return false;
    return true;
}

void add_unique(ModelCatalog& cat, std::string id, bool enabled) {
    if (!valid_model_id_shape(id)) return;
    for (auto& m : cat.models) {
        if (m.id == id) {
            if (!enabled) m.enabled = false;
            return;
        }
    }
    cat.models.push_back({std::move(id), enabled});
}

bool model_enabled_flags(const Json& m, bool& enabled) {
    enabled = true;
    if (!m.is_object()) return true;
    if (m.contains("disabled") && m.at("disabled").is_bool() && m.at("disabled").as_bool()) enabled = false;
    if (m.contains("enabled") && m.at("enabled").is_bool() && !m.at("enabled").as_bool()) enabled = false;
    if (m.contains("present") && m.at("present").is_bool() && !m.at("present").as_bool()) enabled = false;
    return true;
}

void add_model_entry(const Json& m, ModelCatalog& cat) {
    if (m.is_string()) {
        add_unique(cat, m.as_string(), true);
        return;
    }
    if (!m.is_object()) return;
    if (!m.at("id").is_string()) return;
    bool enabled = true;
    model_enabled_flags(m, enabled);
    add_unique(cat, m.at("id").as_string(), enabled);
}

void parse_models_array(const Json& arr, ModelCatalog& cat) {
    if (!arr.is_array()) return;
    for (std::size_t i = 0; i < arr.size(); ++i) add_model_entry(arr.at(i), cat);
}

bool load_from_pi_file(ModelCatalog& cat) {
    std::string path = pi_models_file();
    if (path.empty()) return false;
    std::string body = slurp(path);
    if (body.empty() || !json_nesting_ok(body)) return false;
    Json j;
    try {
        j = Json::parse(body);
    } catch (...) {
        return false;
    }
    if (j.at("models").is_array()) parse_models_array(j.at("models"), cat);
    const Json& providers = j.at("providers");
    if (providers.is_object()) {
        for (const auto& kv : providers.items()) parse_models_array(kv.second.at("models"), cat);
    }
    return !cat.models.empty();
}

std::string companion_url() {
    if (const char* v = std::getenv("LAC_COMPANION_URL")) {
        if (*v) return v;
    }
    return {};
}

bool load_from_companion(ModelCatalog& cat) {
    std::string url = companion_url();
    if (url.empty()) return false;
    std::string host, base;
    int port = 0;
    try {
        parse_http_url(url, host, port, base);
    } catch (...) {
        return false;
    }
    std::string path = base;
    if (path.empty() || path.back() != '/') path.push_back('/');
    path += "api/pi/models";
    std::vector<std::pair<std::string, std::string>> headers = {{"accept", "application/json"}};
    if (const char* tok = std::getenv("LAC_COMPANION_TOKEN")) {
        if (*tok) headers.push_back({"authorization", std::string("Bearer ") + tok});
    }
    SocketTransport tp(800);
    auto resp = tp.request(host, port, "GET", path, headers, "");
    if (!resp || resp->status != 200) return false;
    if (!json_nesting_ok(resp->body)) return false;
    Json j;
    try {
        j = Json::parse(resp->body);
    } catch (...) {
        return false;
    }
    parse_models_array(j.at("models"), cat);
    return !cat.models.empty();
}

bool load_from_llm(HttpTransport* transport, const LlmClient::Options& llm_opts, ModelCatalog& cat) {
    if (!transport) return false;
    std::string host, base;
    int port = 0;
    try {
        parse_http_url(llm_opts.base_url, host, port, base);
    } catch (...) {
        return false;
    }
    std::string path = base;
    if (!path.empty() && path.back() == '/') path.pop_back();
    path += "/models";
    std::vector<std::pair<std::string, std::string>> headers = {{"accept", "application/json"}};
    auto resp = transport->request(host, port, "GET", path, headers, "");
    if (!resp || resp->status != 200) return false;
    if (!json_nesting_ok(resp->body)) return false;
    Json j;
    try {
        j = Json::parse(resp->body);
    } catch (...) {
        return false;
    }
    for (const auto& rec : parse_model_records(j)) {
        if (!rec.id.empty()) add_unique(cat, rec.id, true);
    }
    return !cat.models.empty();
}

long long env_positive(const char* name, long long fallback) {
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    try {
        long long n = std::stoll(v);
        if (n > 0) return n;
    } catch (...) {
    }
    return fallback;
}

}  // namespace

std::string pi_models_file() {
    if (const char* v = std::getenv("LAC_PI_MODELS")) {
        if (*v) return v;
    }
    if (const char* v = std::getenv("ARTIXRICE_PI_MODELS")) {
        if (*v) return v;
    }
    if (const char* home = std::getenv("HOME")) {
        if (*home) return std::string(home) + "/.pi/agent/models.json";
    }
    return {};
}

ModelCatalog load_model_catalog(HttpTransport* transport, const LlmClient::Options& llm_opts) {
    ModelCatalog cat;
    if (load_from_companion(cat)) {
        cat.source = "companion";
        return cat;
    }
    cat.models.clear();
    if (load_from_pi_file(cat)) {
        cat.source = "pi_models";
        return cat;
    }
    cat.models.clear();
    if (load_from_llm(transport, llm_opts, cat)) {
        cat.source = "llm";
        return cat;
    }
    cat.models.clear();
    cat.source.clear();
    return cat;
}

bool validate_model_id(const std::string& id, HttpTransport* transport, const LlmClient::Options& llm_opts,
                       std::string& err_code, std::string& err_msg) {
    err_code.clear();
    err_msg.clear();
    if (id.empty()) return true;
    if (!valid_model_id_shape(id)) {
        err_code = "invalid_request";
        err_msg = "invalid model id";
        return false;
    }
    ModelCatalog cat = load_model_catalog(transport, llm_opts);
    if (cat.models.empty()) {
        err_code = "models_unavailable";
        err_msg = "no model list is available";
        return false;
    }
    for (const auto& m : cat.models) {
        if (m.id == id) {
            if (!m.enabled) {
                err_code = "model_disabled";
                err_msg = "model is disabled";
                return false;
            }
            return true;
        }
    }
    err_code = "unknown_model";
    err_msg = "unknown model";
    return false;
}

long long env_task_max_calls() { return env_positive("LAC_TASK_MAX_CALLS", kDefaultTaskMaxCalls); }

long long env_task_max_prompt_tokens() {
    return env_positive("LAC_TASK_MAX_PROMPT_TOKENS", kDefaultTaskMaxPromptTokens);
}

long long effective_max_calls(long long per_task) {
    return per_task > 0 ? per_task : env_task_max_calls();
}

long long effective_max_prompt_tokens(long long per_task) {
    return per_task > 0 ? per_task : env_task_max_prompt_tokens();
}

}  // namespace la
