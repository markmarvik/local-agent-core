#include "llm_client.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <thread>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdint>
#include <fstream>
#include <string>

namespace la {

namespace {

long long steady_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::string make_call_id() {
    std::ifstream in("/dev/urandom", std::ios::binary);
    unsigned char raw[8] = {};
    if (in) in.read(reinterpret_cast<char*>(raw), 8);
    std::uint64_t v = static_cast<std::uint64_t>(steady_ms());
    for (int i = 0; i < 8; ++i) v = (v << 8) ^ raw[i];
    char buf[17];
    static const char* hex = "0123456789abcdef";
    for (int i = 15; i >= 0; --i) {
        buf[i] = hex[v & 0xf];
        v >>= 4;
    }
    return std::string("c") + std::string(buf, 16);
}

std::optional<long long> json_i64(const Json& o, const char* key) {
    if (!o.contains(key)) return std::nullopt;
    const Json& v = o.at(key);
    if (!v.is_number()) return std::nullopt;
    return v.as_int();
}

std::optional<std::string> json_str(const Json& o, const char* key) {
    if (!o.contains(key)) return std::nullopt;
    const Json& v = o.at(key);
    if (!v.is_string()) return std::nullopt;
    std::string s = v.as_string();
    if (s.empty()) return std::nullopt;
    return s;
}

void take_usage(const Json& u, LlmUsage& out) {
    if (!u.is_object()) return;
    if (auto v = json_i64(u, "prompt_tokens")) out.prompt_tokens = v;
    if (auto v = json_i64(u, "completion_tokens")) out.completion_tokens = v;
    if (auto v = json_i64(u, "total_tokens")) out.total_tokens = v;
}

void take_finish(const Json& j, LlmUsage& out) {
    const Json& choices = j.at("choices");
    if (!choices.is_array() || choices.size() == 0) return;
    const Json& c0 = choices.at(0);
    if (auto fr = json_str(c0, "finish_reason")) out.finish_reason = fr;
}

bool looks_like_sse(const std::string& s) {
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n')) ++i;
    if (i + 5 <= s.size() && s.compare(i, 5, "data:") == 0) return true;
    if (i + 6 <= s.size() && s.compare(i, 6, "event:") == 0) return true;
    return false;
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

std::string first_token_text(const Json& j) {
    const Json& choices = j.at("choices");
    if (!choices.is_array() || choices.size() == 0) return {};
    const Json& c0 = choices.at(0);
    const Json& delta = c0.at("delta");
    if (delta.is_object()) {
        for (const char* k : {"content", "reasoning_content", "reasoning"}) {
            const Json& v = delta.at(k);
            if (v.is_string() && !v.as_string().empty()) return v.as_string();
        }
    }
    return {};
}

std::string delta_content(const Json& j) {
    const Json& choices = j.at("choices");
    if (!choices.is_array() || choices.size() == 0) return {};
    const Json& delta = choices.at(0).at("delta");
    if (delta.is_object() && delta.at("content").is_string())
        return delta.at("content").as_string();
    const Json& msg = choices.at(0).at("message");
    if (msg.is_object() && msg.at("content").is_string())
        return msg.at("content").as_string();
    return {};
}

void set_opt_ll(Json& j, const char* k, const std::optional<long long>& v) {
    if (v) j.set(k, *v);
    else j.set(k, nullptr);
}

void set_opt_d(Json& j, const char* k, const std::optional<double>& v) {
    if (v) j.set(k, *v);
    else j.set(k, nullptr);
}

void set_opt_s(Json& j, const char* k, const std::optional<std::string>& v) {
    if (v) j.set(k, *v);
    else j.set(k, nullptr);
}

struct StreamAcc {
    std::string buf;
    std::string data;
    std::string content;
    LlmUsage* usage = nullptr;
    long long t0 = 0;
    bool saw_token = false;

    void feed(const char* p, std::size_t n) {
        buf.append(p, n);
        for (;;) {
            auto nl = buf.find('\n');
            if (nl == std::string::npos) return;
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) {
                flush_event();
                continue;
            }
            if (line.rfind("data:", 0) == 0) {
                std::string v = line.substr(5);
                if (!v.empty() && v[0] == ' ') v.erase(0, 1);
                if (!data.empty()) data += "\n";
                data += v;
            }
        }
    }

    void finish() {
        if (!buf.empty()) {
            std::string line = buf;
            buf.clear();
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.rfind("data:", 0) == 0) {
                std::string v = line.substr(5);
                if (!v.empty() && v[0] == ' ') v.erase(0, 1);
                if (!data.empty()) data += "\n";
                data += v;
            }
        }
        flush_event();
    }

    void flush_event() {
        if (data.empty() || !usage) {
            data.clear();
            return;
        }
        if (data == "[DONE]") {
            data.clear();
            return;
        }
        if (!json_nesting_ok(data)) {
            data.clear();
            return;
        }
        Json j;
        try {
            j = Json::parse(data);
        } catch (...) {
            data.clear();
            return;
        }
        data.clear();
        if (j.contains("usage")) take_usage(j.at("usage"), *usage);
        take_finish(j, *usage);
        if (auto sid = json_str(j, "session_id")) usage->session_id = sid;
        if (usage->call_id.empty()) {
            if (auto id = json_str(j, "id")) usage->call_id = *id;
        }
        std::string tok = first_token_text(j);
        if (!tok.empty() && !saw_token) {
            saw_token = true;
            usage->ttft_ms = steady_ms() - t0;
        }
        content += delta_content(j);
    }
};

std::string error_detail(const Json& j) {
    if (!j.contains("error")) return {};
    const Json& e = j.at("error");
    if (e.is_string()) return e.as_string();
    if (e.is_object() && e.at("message").is_string()) return e.at("message").as_string();
    return {};
}

}  // namespace

void apply_usage_rates(LlmUsage& u) {
    u.prompt_tok_s.reset();
    u.gen_tok_s.reset();
    if (u.prompt_tokens && u.ttft_ms && *u.ttft_ms > 0)
        u.prompt_tok_s = static_cast<double>(*u.prompt_tokens) / (static_cast<double>(*u.ttft_ms) / 1000.0);
    if (u.completion_tokens && u.ttft_ms && u.duration_ms) {
        long long gen = *u.duration_ms - *u.ttft_ms;
        if (gen > 0)
            u.gen_tok_s = static_cast<double>(*u.completion_tokens) / (static_cast<double>(gen) / 1000.0);
    }
}

Json llm_usage_to_json(const LlmUsage& u) {
    Json j = Json::object();
    j.set("call_id", u.call_id);
    j.set("task_id", u.task_id);
    if (u.subagent_id.empty())
        j.set("subagent_id", nullptr);
    else
        j.set("subagent_id", u.subagent_id);
    set_opt_s(j, "session_id", u.session_id);
    j.set("model", u.model);
    set_opt_ll(j, "prompt_tokens", u.prompt_tokens);
    set_opt_ll(j, "completion_tokens", u.completion_tokens);
    set_opt_ll(j, "total_tokens", u.total_tokens);
    set_opt_ll(j, "ttft_ms", u.ttft_ms);
    set_opt_ll(j, "duration_ms", u.duration_ms);
    set_opt_d(j, "prompt_tok_s", u.prompt_tok_s);
    set_opt_d(j, "gen_tok_s", u.gen_tok_s);
    set_opt_s(j, "finish_reason", u.finish_reason);
    set_opt_s(j, "error_code", u.error_code);
    return j;
}

LlmUsage llm_usage_from_json(const Json& j) {
    LlmUsage u;
    if (!j.is_object()) return u;
    u.call_id = j.at("call_id").as_string();
    u.task_id = j.at("task_id").as_string();
    u.subagent_id = j.at("subagent_id").as_string();
    u.session_id = json_str(j, "session_id");
    u.model = j.at("model").as_string();
    u.prompt_tokens = json_i64(j, "prompt_tokens");
    u.completion_tokens = json_i64(j, "completion_tokens");
    u.total_tokens = json_i64(j, "total_tokens");
    u.ttft_ms = json_i64(j, "ttft_ms");
    u.duration_ms = json_i64(j, "duration_ms");
    if (j.contains("prompt_tok_s") && j.at("prompt_tok_s").is_number())
        u.prompt_tok_s = j.at("prompt_tok_s").as_number();
    if (j.contains("gen_tok_s") && j.at("gen_tok_s").is_number())
        u.gen_tok_s = j.at("gen_tok_s").as_number();
    u.finish_reason = json_str(j, "finish_reason");
    u.error_code = json_str(j, "error_code");
    return u;
}

int max_concurrent_llm() {
    if (const char* env = std::getenv("LAC_MAX_CONCURRENT_LLM")) {
        try {
            int n = std::stoi(env);
            if (n >= 0) return n;
        } catch (...) {
        }
    }
    return 1;
}

std::string llm_slot_dir() {
    if (const char* env = std::getenv("LAC_LLM_SLOT_DIR"); env && *env) return env;
    if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt && *rt) return std::string(rt) + "/local-agent-core";
    return "/tmp/local-agent-core-" + std::to_string(::getuid());
}

namespace {
std::function<bool()> g_slot_stop;
}

void set_llm_slot_stop(std::function<bool()> fn) { g_slot_stop = std::move(fn); }

bool safe_private_dir(const std::string& dir) {
    struct stat st {};
    if (::lstat(dir.c_str(), &st) != 0) return false;
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::getuid()) return false;
    if ((st.st_mode & 0777) != 0700 && ::chmod(dir.c_str(), S_IRWXU) != 0) return false;
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || (st.st_mode & 0777) != 0700) return false;
    return true;
}

LlmSlot::LlmSlot(const std::string& base_url, std::function<bool()> should_stop) {
    int n = max_concurrent_llm();
    if (n <= 0) return;
    std::string dir = llm_slot_dir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (!safe_private_dir(dir)) throw LlmError("llm slot directory is not private", "slot_unsafe", LlmUsage{});
    unsigned long long h = 1469598103934665603ULL;
    for (unsigned char c : base_url) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    std::string prefix = dir + "/llm-" + std::to_string(h % 1000000007ULL) + "-";
    for (;;) {
        if (g_slot_stop && g_slot_stop()) {
            canceled_ = true;
            return;
        }
        if (should_stop && should_stop()) {
            canceled_ = true;
            return;
        }
        bool opened_any = false;
        for (int i = 0; i < n; ++i) {
            int fd = ::open((prefix + std::to_string(i)).c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd < 0) continue;
            opened_any = true;
            if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
                fd_ = fd;
                return;
            }
            ::close(fd);
        }
        if (!opened_any) throw LlmError("llm slot is unavailable", "slot_unsafe", LlmUsage{});
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

LlmSlot::~LlmSlot() {
    if (fd_ >= 0) {
        ::flock(fd_, LOCK_UN);
        ::close(fd_);
    }
}

std::string LlmClient::chat(const std::vector<LlmMessage>& messages) {
    return chat_detailed(messages).content;
}

LlmChatResult LlmClient::chat_detailed(const std::vector<LlmMessage>& messages) {
    LlmSlot slot(opts_.base_url, opts_.should_stop);
    if (slot.canceled()) throw LlmError("canceled", "canceled", LlmUsage{});
    LlmChatResult out;
    out.usage.call_id = make_call_id();
    out.usage.model = opts_.model;
    out.usage.error_code = std::nullopt;

    std::string host;
    int port = 0;
    std::string base;
    try {
        parse_http_url(opts_.base_url, host, port, base);
    } catch (const std::exception& e) {
        out.usage.error_code = "invalid_url";
        throw LlmError(std::string("bad LLM URL: ") + e.what(), "invalid_url", out.usage);
    }
    std::string path = base;
    if (!path.empty() && path.back() == '/') path.pop_back();
    path += "/chat/completions";

    auto build_body = [&](bool stream) {
        Json msgs = Json::array();
        for (const auto& m : messages)
            msgs.push_back(m.to_json());
        Json body = Json::object();
        body.set("model", opts_.model);
        body.set("messages", std::move(msgs));
        long long max_tok = opts_.max_tokens;
        if (max_tok <= 0) {
            if (const char* v = std::getenv("LAC_LLM_MAX_TOKENS")) {
                try {
                    long long n = std::stoll(v);
                    if (n > 0) max_tok = n;
                } catch (...) {
                }
            }
        }
        if (max_tok > 0) body.set("max_tokens", max_tok);
        if (stream) {
            body.set("stream", true);
            Json so = Json::object();
            so.set("include_usage", true);
            body.set("stream_options", std::move(so));
        }
        return body.dump();
    };

    auto headers = [&]() {
        std::vector<std::pair<std::string, std::string>> h = {
            {"Content-Type", "application/json"},
            {"Accept", "text/event-stream, application/json"},
        };
        if (!opts_.api_key.empty())
            h.push_back({"Authorization", "Bearer " + opts_.api_key});
        return h;
    };

    auto fail = [&](const std::string& msg, const std::string& code) -> LlmChatResult {
        apply_usage_rates(out.usage);
        out.usage.error_code = code;
        throw LlmError(msg, code, out.usage);
    };

    auto parse_json_completion = [&](const Json& j, bool streamed) {
        if (j.contains("error")) {
            std::string detail = error_detail(j);
            fail(detail.empty() ? "upstream LLM error" : ("upstream LLM error: " + detail),
                 "upstream_error");
        }
        if (j.contains("usage")) take_usage(j.at("usage"), out.usage);
        take_finish(j, out.usage);
        if (auto sid = json_str(j, "session_id")) out.usage.session_id = sid;
        if (auto id = json_str(j, "id")) {
            if (out.usage.call_id.empty()) out.usage.call_id = *id;
        }
        const Json& choices = j.at("choices");
        if (!choices.is_array() || choices.size() == 0)
            fail("bad response shape: missing choices", "invalid_response");
        const Json& message = choices.at(0).at("message");
        if (!message.is_object())
            fail("bad response shape: choices[0].message missing", "invalid_response");
        const Json& content = message.at("content");
        if (!content.is_string())
            fail("bad response shape: choices[0].message.content missing", "invalid_response");
        (void)streamed;
        out.content = content.as_string();
    };

    long long t0 = steady_ms();
    StreamAcc acc;
    acc.usage = &out.usage;
    acc.t0 = t0;
    auto on_chunk = [&](const char* p, std::size_t n) { acc.feed(p, n); };

    auto resp = transport_->request_stream(host, port, "POST", path, headers(), build_body(true), on_chunk);
    acc.finish();
    long long t1 = steady_ms();
    out.usage.duration_ms = t1 - t0;

    if (!resp)
        fail("upstream LLM unreachable or busy: " + host + ":" + std::to_string(port), "unreachable");

    if (resp->status == 200 && (acc.saw_token || !acc.content.empty() || looks_like_sse(resp->body))) {
        if (out.content.empty()) out.content = acc.content;
        if (out.content.empty() && looks_like_sse(resp->body) && acc.content.empty())
            fail("bad response shape: missing choices", "invalid_response");
        if (out.content.empty() && !looks_like_sse(resp->body)) {
            if (!json_nesting_ok(resp->body))
                fail("upstream LLM returned non-JSON body: nesting too deep", "invalid_response");
            Json j;
            try {
                j = Json::parse(resp->body);
            } catch (const std::exception& e) {
                fail(std::string("upstream LLM returned non-JSON body: ") + e.what(), "invalid_response");
            }
            out.usage.ttft_ms.reset();
            parse_json_completion(j, false);
        }
        apply_usage_rates(out.usage);
        out.usage.error_code = std::nullopt;
        return out;
    }

    if (resp->status == 200) {
        if (!json_nesting_ok(resp->body))
            fail("upstream LLM returned non-JSON body: nesting too deep", "invalid_response");
        Json j;
        try {
            j = Json::parse(resp->body);
        } catch (const std::exception& e) {
            fail(std::string("upstream LLM returned non-JSON body: ") + e.what(), "invalid_response");
        }
        out.usage.ttft_ms.reset();
        parse_json_completion(j, false);
        apply_usage_rates(out.usage);
        out.usage.error_code = std::nullopt;
        return out;
    }

    if (resp->status != 400 && resp->status != 415 && resp->status != 422)
        fail("upstream LLM returned HTTP " + std::to_string(resp->status), "http_error");

    t0 = steady_ms();
    auto fallback = transport_->request(host, port, "POST", path, headers(), build_body(false));
    t1 = steady_ms();
    out.usage.duration_ms = t1 - t0;
    out.usage.ttft_ms.reset();
    acc.content.clear();
    if (!fallback)
        fail("upstream LLM unreachable or busy: " + host + ":" + std::to_string(port), "unreachable");
    if (fallback->status != 200)
        fail("upstream LLM returned HTTP " + std::to_string(fallback->status), "http_error");
    if (!json_nesting_ok(fallback->body))
        fail("upstream LLM returned non-JSON body: nesting too deep", "invalid_response");
    Json j;
    try {
        j = Json::parse(fallback->body);
    } catch (const std::exception& e) {
        fail(std::string("upstream LLM returned non-JSON body: ") + e.what(), "invalid_response");
    }
    parse_json_completion(j, false);
    apply_usage_rates(out.usage);
    out.usage.error_code = std::nullopt;
    return out;
}

}  // namespace la
