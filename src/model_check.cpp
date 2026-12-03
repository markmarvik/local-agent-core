#include "model_check.hpp"

#include <algorithm>

#include <cctype>
#include <cstdlib>
#include <sstream>

namespace la {

namespace {

std::string lower_copy(std::string_view s) {
    std::string out(s);
    for (char& c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

void append_strings(const Json& j, std::string& acc) {
    if (j.is_string()) {
        if (!acc.empty()) acc.push_back('\n');
        acc += j.as_string();
        return;
    }
    if (j.is_array()) {
        for (std::size_t i = 0; i < j.size(); ++i) append_strings(j.at(i), acc);
        return;
    }
    if (j.is_object()) {
        for (const auto& kv : j.items()) append_strings(kv.second, acc);
    }
}

void consider_len(const std::string& key, const Json& val, long long& out) {
    std::string k = lower_copy(key);
    if (k != "max_model_len" && k != "max_model_length" && k != "context_length" &&
        k != "context_window" && k != "max_len" && k != "max_sequence_length")
        return;
    if (val.is_number()) {
        long long n = val.as_int();
        if (n > out) out = n;
    }
}

void walk_lens(const Json& j, const std::string& key, long long& out) {
    consider_len(key, j, out);
    if (j.is_array()) {
        for (std::size_t i = 0; i < j.size(); ++i) walk_lens(j.at(i), "", out);
        return;
    }
    if (j.is_object()) {
        for (const auto& kv : j.items()) walk_lens(kv.second, kv.first, out);
    }
}

std::vector<std::string> split_csv(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) {
        if (c == ',' || c == ';' || c == ' ' || c == '\t' || c == '\n') {
            if (!cur.empty()) {
                out.push_back(cur);
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

ModelRecord record_from_entry(const Json& m) {
    ModelRecord rec;
    if (m.is_string()) {
        rec.id = m.as_string();
        rec.metadata_text = rec.id;
        return rec;
    }
    if (!m.is_object()) return rec;
    rec.id = m.at("id").as_string();
    rec.root = m.at("root").as_string();
    rec.owned_by = m.at("owned_by").as_string();
    append_strings(m, rec.metadata_text);
    walk_lens(m, "", rec.max_model_len);
    return rec;
}

}  // namespace

bool is_qwen_3_8_or_newer(std::string_view text) {
    const std::string s = lower_copy(text);
    std::size_t search = 0;
    while (search < s.size()) {
        auto pos = s.find("qwen", search);
        if (pos == std::string::npos) return false;
        pos += 4;
        while (pos < s.size() && (s[pos] == '-' || s[pos] == '_' || s[pos] == '/' || s[pos] == ' '))
            ++pos;
        search = pos;
        if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) continue;
        int major = 0;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
            if (major < 9999) major = major * 10 + (s[pos] - '0');
            ++pos;
        }
        int minor = 0;
        if (pos < s.size() && s[pos] == '.') {
            ++pos;
            if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) continue;
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
                if (minor < 9999) minor = minor * 10 + (s[pos] - '0');
                ++pos;
            }
        }
        if (major > 3) return true;
        if (major == 3 && minor >= 8) return true;
    }
    return false;
}

std::vector<std::string> parse_models_list(const Json& body) {
    std::vector<std::string> ids;
    for (const auto& rec : parse_model_records(body)) {
        if (!rec.id.empty()) ids.push_back(rec.id);
    }
    return ids;
}

std::vector<ModelRecord> parse_model_records(const Json& body) {
    std::vector<ModelRecord> out;
    const Json& data = body.at("data");
    if (!data.is_array()) return out;
    for (std::size_t i = 0; i < data.size(); ++i) {
        ModelRecord rec = record_from_entry(data.at(i));
        if (!rec.id.empty()) out.push_back(std::move(rec));
    }
    return out;
}

std::vector<std::string> model_allowlist() {
    std::vector<std::string> out;
    out.push_back("hyperqwen");
    if (const char* env = std::getenv("LAC_MODEL_ALLOWLIST")) {
        for (auto& id : split_csv(env)) out.push_back(id);
    }
    if (const char* env = std::getenv("LAC_MODEL")) {
        if (*env) out.push_back(env);
    }
    return out;
}

bool is_model_allowlisted(std::string_view id) {
    for (const auto& a : model_allowlist()) {
        if (a == id) return true;
    }
    return false;
}

bool model_is_qwen_3_8_or_newer(const ModelRecord& rec) {
    return is_qwen_3_8_or_newer(rec.id) || is_qwen_3_8_or_newer(rec.root) ||
           is_qwen_3_8_or_newer(rec.owned_by) || is_qwen_3_8_or_newer(rec.metadata_text);
}

bool model_acceptable(const ModelRecord& rec) {
    return model_is_qwen_3_8_or_newer(rec) || is_model_allowlisted(rec.id);
}

std::string pick_model(const std::vector<std::string>& ids, const std::string& preferred) {
    std::vector<ModelRecord> recs;
    for (const auto& id : ids) {
        ModelRecord r;
        r.id = id;
        r.metadata_text = id;
        recs.push_back(std::move(r));
    }
    return pick_resolved_model(recs, preferred).id;
}

ResolvedModel pick_resolved_model(const std::vector<ModelRecord>& records, const std::string& preferred) {
    auto len_for = [](const ModelRecord& r) { return default_context_tokens(r.max_model_len); };

    auto find_id = [&](const std::string& id) -> const ModelRecord* {
        for (const auto& r : records)
            if (r.id == id) return &r;
        return nullptr;
    };

    auto accept = [&](const ModelRecord& r) -> ResolvedModel {
        if (!model_acceptable(r))
            throw LlmError("served model is not Qwen 3.8 or newer: " + r.id);
        return ResolvedModel{r.id, len_for(r)};
    };

    if (!preferred.empty()) {
        const ModelRecord* r = find_id(preferred);
        if (!records.empty() && !r)
            throw LlmError("requested model is not served: " + preferred);
        if (r) return accept(*r);
        ModelRecord tmp;
        tmp.id = preferred;
        tmp.metadata_text = preferred;
        return accept(tmp);
    }

    if (const char* env = std::getenv("LAC_MODEL")) {
        if (*env) {
            if (const ModelRecord* r = find_id(env)) return accept(*r);
        }
    }

    if (const ModelRecord* r = find_id("hyperqwen")) {
        if (model_acceptable(*r)) return ResolvedModel{r->id, len_for(*r)};
    }
    for (const auto& r : records) {
        if (model_is_qwen_3_8_or_newer(r)) return ResolvedModel{r.id, len_for(r)};
    }
    for (const auto& r : records) {
        if (is_model_allowlisted(r.id)) return ResolvedModel{r.id, len_for(r)};
    }

    std::string listed;
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (i) listed += ", ";
        listed += records[i].id;
    }
    throw LlmError(records.empty() ? "upstream /v1/models returned no models"
                                   : "no served model is Qwen 3.8 or newer (got: " + listed + ")");
}

long long default_context_tokens(long long reported_max_model_len) {
    long long base = reported_max_model_len >= 1024 ? reported_max_model_len : kDefaultContextTokens;
    if (const char* env = std::getenv("LAC_CONTEXT_LEN")) {
        try {
            long long n = std::stoll(env);
            if (n >= 1024) return reported_max_model_len >= 1024 ? std::min(n, reported_max_model_len) : n;
        } catch (...) {
        }
    }
    return base;
}

long long compact_threshold(long long context_tokens, long long compact_at, long long reply_reserve) {
    if (const char* env = std::getenv("LAC_COMPACT_AT")) {
        try {
            long long n = std::stoll(env);
            if (n > 0) return n;
        } catch (...) {
        }
    }
    if (compact_at > 0) return compact_at;
    if (reply_reserve < 0) reply_reserve = 0;
    long long t = context_tokens * 70 / 100 - reply_reserve;
    if (t < 1024) t = 1024;
    return t;
}

ResolvedModel fetch_models(HttpTransport& transport, const LlmClient::Options& opts,
                           std::vector<ModelRecord>& records) {
    std::string host;
    int port = 0;
    std::string base;
    parse_http_url(opts.base_url, host, port, base);
    std::string path = base;
    if (!path.empty() && path.back() == '/') path.pop_back();
    path += "/models";

    std::vector<std::pair<std::string, std::string>> headers;
    if (!opts.api_key.empty())
        headers.push_back({"Authorization", "Bearer " + opts.api_key});

    auto resp = transport.request(host, port, "GET", path, headers, "");
    if (!resp)
        throw LlmError("upstream LLM unreachable or busy");
    if (resp->status != 200)
        throw LlmError("upstream /v1/models returned HTTP " + std::to_string(resp->status));

    Json j;
    try {
        j = Json::parse(resp->body);
    } catch (const std::exception& e) {
        throw LlmError(std::string("upstream /v1/models returned non-JSON body: ") + e.what());
    }
    if (j.contains("error")) {
        std::string detail = j.at("error").is_string() ? j.at("error").as_string() : j.at("error").dump();
        throw LlmError("upstream LLM error: " + detail);
    }
    records = parse_model_records(j);
    return pick_resolved_model(records, opts.model);
}

std::string resolve_model(HttpTransport& transport, const LlmClient::Options& opts) {
    return resolve_model_info(transport, opts).id;
}

ResolvedModel resolve_model_info(HttpTransport& transport, const LlmClient::Options& opts) {
    std::vector<ModelRecord> records;
    return fetch_models(transport, opts, records);
}

}  // namespace la
