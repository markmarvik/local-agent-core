#include "api_v1.hpp"
#include "harness.hpp"

#include "api_auth.hpp"
#include "git_work.hpp"
#include "model_check.hpp"
#include "model_select.hpp"

#include <chrono>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <optional>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace la {

namespace {

int query_limit(const HttpRequest& req) {
    auto v = req.query_arg("limit");
    if (!v) return kLimitDefault;
    try {
        int n = std::stoi(*v);
        if (n < 1) return kLimitDefault;
        if (n > kLimitMax) return kLimitMax;
        return n;
    } catch (...) {
        return kLimitDefault;
    }
}

std::string query_cursor(const HttpRequest& req) {
    auto v = req.query_arg("cursor");
    return v ? *v : "";
}

bool parse_object(const std::string& body, Json& out, HttpResponse& err) {
    if (body.empty()) {
        out = Json::object();
        return true;
    }
    try {
        out = Json::parse(body);
    } catch (...) {
        err = api_error(422, "invalid_json", "body must be JSON");
        return false;
    }
    if (!out.is_object()) {
        err = api_error(422, "invalid_request", "body must be a JSON object");
        return false;
    }
    return true;
}

HttpResponse ok_json(const Json& j, int status = 200) {
    return HttpResponse::json(status, j.dump());
}

HttpResponse unauthorized() {
    return api_error(401, "unauthorized", "missing or invalid bearer token");
}

std::string strip_prefix(const std::string& path) {
    const std::string p = "/api/v1";
    if (path.rfind(p, 0) == 0) return path.substr(p.size());
    return path;
}

HttpResponse health(ApiContext& ctx) {
    Json j = Json::object();
    j.set("api", kApiVersion);
    j.set("version", kServerVersion);
    Json hq = Json::object();
    std::string model;
    try {
        if (ctx.transport) {
            model = resolve_model(*ctx.transport, ctx.llm_opts);
            hq.set("ok", true);
            hq.set("url", "http://127.0.0.1:18020/v1");
            if (ctx.llm_url.rfind("http://127.0.0.1", 0) == 0 || ctx.llm_url.rfind("http://localhost", 0) == 0)
                hq.set("url", ctx.llm_url);
            else
                hq.set("url", "loopback");
        } else {
            hq.set("ok", false);
            hq.set("error", "no transport");
        }
    } catch (const LlmError& e) {
        hq.set("ok", false);
        hq.set("error", e.what());
    }
    if (model.empty())
        j.set("model", nullptr);
    else
        j.set("model", model);
    j.set("hyperqwen", std::move(hq));
    Json feats = Json::array();
    feats.push_back("schedules");
    feats.push_back("plan");
    feats.push_back("diff");
    feats.push_back("rerun");
    feats.push_back("attachments");
    feats.push_back("model_select");
    j.set("features", std::move(feats));
    return ok_json(j);
}


constexpr long long kAttachmentMax = 1024 * 1024;
constexpr int kAttachmentCountMax = 16;
constexpr int kAttachmentNameMax = 200;

bool decode_base64(const std::string& in, std::string& out) {
    auto val = [](unsigned char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::string clean;
    clean.reserve(in.size());
    bool padded = false;
    int pad = 0;
    for (unsigned char c : in) {
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') continue;
        if (c == '=') {
            if (++pad > 2) return false;
            padded = true;
            clean.push_back('=');
            continue;
        }
        if (padded || val(c) < 0) return false;
        clean.push_back(static_cast<char>(c));
    }
    if (clean.size() % 4 != 0) return false;
    out.clear();
    out.reserve(clean.size() / 4 * 3);
    for (std::size_t i = 0; i < clean.size(); i += 4) {
        int v0 = clean[i] == '=' ? 0 : val(static_cast<unsigned char>(clean[i]));
        int v1 = clean[i + 1] == '=' ? 0 : val(static_cast<unsigned char>(clean[i + 1]));
        int v2 = clean[i + 2] == '=' ? 0 : val(static_cast<unsigned char>(clean[i + 2]));
        int v3 = clean[i + 3] == '=' ? 0 : val(static_cast<unsigned char>(clean[i + 3]));
        unsigned triple = (static_cast<unsigned>(v0) << 18) | (static_cast<unsigned>(v1) << 12) |
                          (static_cast<unsigned>(v2) << 6) | static_cast<unsigned>(v3);
        out.push_back(static_cast<char>((triple >> 16) & 0xff));
        if (clean[i + 2] != '=') out.push_back(static_cast<char>((triple >> 8) & 0xff));
        if (clean[i + 3] != '=') out.push_back(static_cast<char>(triple & 0xff));
    }
    return true;
}

bool safe_attachment_name(const std::string& name) {
    if (name.empty() || static_cast<int>(name.size()) > kAttachmentNameMax) return false;
    if (name[0] == '.') return false;
    for (unsigned char c : name) {
        if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-')) return false;
    }
    return name.find("..") == std::string::npos;
}

struct AttachmentIn {
    std::string name;
    std::string mime;
    std::string data;
};

bool parse_attachments(const Json& body, std::vector<AttachmentIn>& out, HttpResponse& err) {
    out.clear();
    if (!body.contains("files") || body.at("files").is_null()) return true;
    if (!body.at("files").is_array()) {
        err = api_error(422, "invalid_request", "files must be an array");
        return false;
    }
    const Json& arr = body.at("files");
    if (static_cast<int>(arr.size()) > kAttachmentCountMax) {
        err = api_error(413, "payload_too_large", "too many files");
        return false;
    }
    std::vector<std::string> seen;
    for (std::size_t i = 0; i < arr.size(); ++i) {
        const Json& f = arr.at(i);
        if (!f.is_object()) {
            err = api_error(422, "invalid_request", "each file must be an object");
            return false;
        }
        if (!f.at("name").is_string() || !safe_attachment_name(f.at("name").as_string())) {
            err = api_error(422, "invalid_request", "invalid file name");
            return false;
        }
        std::string name = f.at("name").as_string();
        for (const auto& s : seen) {
            if (s == name) {
                err = api_error(422, "invalid_request", "duplicate file name");
                return false;
            }
        }
        seen.push_back(name);
        std::string mime;
        if (f.contains("mime") && !f.at("mime").is_null()) {
            if (!f.at("mime").is_string()) {
                err = api_error(422, "invalid_request", "mime must be a string");
                return false;
            }
            mime = f.at("mime").as_string();
        }
        if (!f.at("data_b64").is_string()) {
            err = api_error(422, "invalid_request", "data_b64 is required");
            return false;
        }
        const std::string& b64 = f.at("data_b64").as_string();
        if (b64.size() > static_cast<std::size_t>(kAttachmentMax) * 2 + 8) {
            err = api_error(413, "payload_too_large", "file exceeds 1 MB");
            return false;
        }
        std::string data;
        if (!decode_base64(b64, data)) {
            err = api_error(422, "invalid_request", "invalid data_b64");
            return false;
        }
        if (static_cast<long long>(data.size()) > kAttachmentMax) {
            err = api_error(413, "payload_too_large", "file exceeds 1 MB");
            return false;
        }
        out.push_back({std::move(name), std::move(mime), std::move(data)});
    }
    return true;
}

bool save_attachments(const std::string& dir, const std::vector<AttachmentIn>& files, HttpResponse& err) {
    if (files.empty()) return true;
    std::error_code ec;
    std::string dest = dir + "/attachments";
    std::filesystem::create_directories(dest, ec);
    if (ec) {
        err = api_error(500, "internal_error", "failed to save attachments");
        return false;
    }
    for (const auto& f : files) {
        std::string path = dest + "/" + f.name;
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) {
            err = api_error(500, "internal_error", "failed to save attachments");
            return false;
        }
        out.write(f.data.data(), static_cast<std::streamsize>(f.data.size()));
        out.close();
        ::chmod(path.c_str(), 0600);
    }
    return true;
}


bool parse_positive_int(const Json& body, const char* key, long long& out, HttpResponse& err) {
    out = 0;
    if (!body.contains(key) || body.at(key).is_null()) return true;
    if (!body.at(key).is_number()) {
        err = api_error(422, "invalid_request", std::string(key) + " must be a positive integer");
        return false;
    }
    long long n = body.at(key).as_int();
    if (n < 1 || body.at(key).as_number() != static_cast<double>(n)) {
        err = api_error(422, "invalid_request", std::string(key) + " must be a positive integer");
        return false;
    }
    out = n;
    return true;
}

bool parse_model_field(const Json& body, ApiContext& ctx, std::optional<std::string>& out, HttpResponse& err) {
    out.reset();
    if (!body.contains("model") || body.at("model").is_null()) return true;
    if (!body.at("model").is_string()) {
        err = api_error(422, "invalid_request", "model must be a string");
        return false;
    }
    std::string id = body.at("model").as_string();
    if (id.empty()) return true;
    std::string code, msg;
    if (!validate_model_id(id, ctx.transport.get(), ctx.llm_opts, code, msg)) {
        err = api_error(422, code.empty() ? "invalid_request" : code, msg);
        return false;
    }
    out = std::move(id);
    return true;
}

bool parse_thinking_field(const Json& body, std::optional<bool>& off, HttpResponse& err) {
    off.reset();
    if (!body.contains("thinking") || body.at("thinking").is_null()) return true;
    if (!body.at("thinking").is_bool()) {
        err = api_error(422, "invalid_request", "thinking must be a boolean");
        return false;
    }
    off = !body.at("thinking").as_bool();
    return true;
}

void apply_task_options(WorkItem& item, const std::optional<std::string>& model, long long max_calls,
                        long long max_tokens, long long max_prompt_tokens, const std::optional<bool>& thinking_off) {
    if (model) item.model = *model;
    if (max_calls > 0) item.max_calls = max_calls;
    if (max_tokens > 0) item.max_tokens = max_tokens;
    if (max_prompt_tokens > 0) item.max_prompt_tokens = max_prompt_tokens;
    if (thinking_off && *thinking_off) item.thinking_off = true;
}

HttpResponse post_rerun(const HttpRequest& req, ApiContext& ctx, const std::string& id) {
    auto item = ctx.store->load(id);
    if (!item) return api_error(404, "not_found", "task not found");
    if (item->prompt.empty())
        return api_error(422, "invalid_request", "original task has no prompt");
    Json body;
    HttpResponse err;
    if (!parse_object(req.body, body, err)) return err;
    std::optional<std::string> model;
    if (!parse_model_field(body, ctx, model, err)) return err;
    WorkItem next = ctx.store->create(item->title, item->prompt, "", item->require_approval, item->cwd,
                                      item->project);
    next.supervise = item->supervise;
    next.model = model ? *model : item->model;
    next.max_calls = item->max_calls;
    next.max_tokens = item->max_tokens;
    next.max_prompt_tokens = item->max_prompt_tokens;
    next.thinking_off = item->thinking_off;
    ctx.store->save(next);
    if (ctx.spawn) ctx.spawn(next.id);
    auto saved = ctx.store->load(next.id);
    return ok_json(ctx.store->public_json(saved ? *saved : next), 201);
}

HttpResponse get_diff(ApiContext& ctx, const std::string& id) {
    auto item = ctx.store->load(id);
    if (!item) return api_error(404, "not_found", "task not found");
    std::string code, msg;
    Json j = git_diff_since(item->cwd, item->git_base_sha, code, msg);
    if (!code.empty()) return api_error(422, code, msg);
    return ok_json(j);
}

HttpResponse missing_schedules() {
    return api_error(503, "unavailable", "schedules are not available");
}

HttpResponse get_schedules(ApiContext& ctx) {
    if (!ctx.schedules) return missing_schedules();
    Json arr = Json::array();
    for (const auto& s : ctx.schedules->list()) arr.push_back(ctx.schedules->public_json(s));
    Json j = Json::object();
    j.set("schedules", std::move(arr));
    return ok_json(j);
}

HttpResponse get_plan(ApiContext& ctx) {
    if (!ctx.schedules) return missing_schedules();
    const auto all = ctx.schedules->list();
    const Schedule* cur = nullptr;
    for (const auto& s : all) {
        if (!s.enabled) continue;
        if (!cur || (s.next_run_ms > 0 && cur->next_run_ms == 0) ||
            (s.next_run_ms > 0 && cur->next_run_ms > 0 &&
             (s.next_run_ms < cur->next_run_ms ||
              (s.next_run_ms == cur->next_run_ms && s.updated_ms > cur->updated_ms))))
            cur = &s;
    }
    Json j = Json::object();
    j.set("plan", cur ? ctx.schedules->public_json(*cur) : nullptr);
    return ok_json(j);
}

HttpResponse get_schedule(ApiContext& ctx, const std::string& id) {
    if (!ctx.schedules) return missing_schedules();
    auto s = ctx.schedules->load(id);
    if (!s) return api_error(404, "not_found", "schedule not found");
    return ok_json(ctx.schedules->public_json(*s));
}

HttpResponse post_schedule(const HttpRequest& req, ApiContext& ctx) {
    if (!ctx.schedules) return missing_schedules();
    Json body;
    HttpResponse err;
    if (!parse_object(req.body, body, err)) return err;
    std::string title, prompt, cron, cwd;
    if (body.at("title").is_string()) title = body.at("title").as_string();
    else if (body.contains("title") && !body.at("title").is_null())
        return api_error(422, "invalid_request", "title must be a string");
    if (static_cast<int>(title.size()) > kTitleMax)
        return api_error(413, "payload_too_large", "title exceeds 200 characters");
    if (body.at("prompt").is_string()) prompt = body.at("prompt").as_string();
    if (prompt.empty()) return api_error(422, "invalid_request", "missing or empty prompt");
    if (static_cast<int>(prompt.size()) > kPromptMax)
        return api_error(413, "payload_too_large", "prompt exceeds 65536 characters");
    if (!body.at("cron").is_string()) return api_error(422, "invalid_request", "cron is required");
    cron = body.at("cron").as_string();
    if (body.contains("cwd") && !body.at("cwd").is_null()) {
        if (!body.at("cwd").is_string()) return api_error(422, "invalid_request", "cwd must be a string");
        cwd = body.at("cwd").as_string();
        if (static_cast<int>(cwd.size()) > kCwdMax)
            return api_error(413, "payload_too_large", "cwd exceeds 1024 characters");
    }
    bool enabled = true;
    if (body.contains("enabled") && !body.at("enabled").is_null()) {
        if (!body.at("enabled").is_bool()) return api_error(422, "invalid_request", "enabled must be a boolean");
        enabled = body.at("enabled").as_bool();
    }
    bool require_approval = body.at("require_approval").as_bool(false);
    if (body.contains("require_approval") && !body.at("require_approval").is_null() &&
        !body.at("require_approval").is_bool())
        return api_error(422, "invalid_request", "require_approval must be a boolean");
    std::optional<std::string> model;
    if (!parse_model_field(body, ctx, model, err)) return err;
    std::string code, msg;
    auto s = ctx.schedules->create(title, prompt, cron, cwd, enabled, require_approval,
                                   model ? *model : std::string(), code, msg);
    if (!s) {
        int status = (code == "invalid_cron" || code == "invalid_request" || code == "schedule_limit")
                         ? 422
                         : 500;
        return api_error(status, code.empty() ? "invalid_request" : code, msg);
    }
    return ok_json(ctx.schedules->public_json(*s), 201);
}

HttpResponse post_schedule_verb(const HttpRequest& req, ApiContext& ctx, const std::string& id,
                                const std::string& verb) {
    if (!ctx.schedules) return missing_schedules();
    Json body;
    HttpResponse err;
    if (!parse_object(req.body, body, err)) return err;
    std::string code, msg;
    std::optional<Schedule> s;
    if (verb == "pause")
        s = ctx.schedules->set_enabled(id, false, code, msg);
    else if (verb == "resume")
        s = ctx.schedules->set_enabled(id, true, code, msg);
    else if (verb == "delete")
        s = ctx.schedules->remove(id, code, msg);
    else if (verb == "update") {
        std::optional<std::string> title, prompt, cron, cwd, model;
        std::optional<bool> enabled, require_approval;
        if (body.contains("title")) {
            if (!body.at("title").is_string() && !body.at("title").is_null())
                return api_error(422, "invalid_request", "title must be a string");
            title = body.at("title").is_string() ? body.at("title").as_string() : std::string();
            if (static_cast<int>(title->size()) > kTitleMax)
                return api_error(413, "payload_too_large", "title exceeds 200 characters");
        }
        if (body.contains("prompt")) {
            if (!body.at("prompt").is_string())
                return api_error(422, "invalid_request", "prompt must be a string");
            prompt = body.at("prompt").as_string();
            if (static_cast<int>(prompt->size()) > kPromptMax)
                return api_error(413, "payload_too_large", "prompt exceeds 65536 characters");
        }
        if (body.contains("cron")) {
            if (!body.at("cron").is_string()) return api_error(422, "invalid_request", "cron must be a string");
            cron = body.at("cron").as_string();
        }
        if (body.contains("cwd")) {
            if (!body.at("cwd").is_null() && !body.at("cwd").is_string())
                return api_error(422, "invalid_request", "cwd must be a string");
            cwd = body.at("cwd").is_null() ? std::string() : body.at("cwd").as_string();
            if (static_cast<int>(cwd->size()) > kCwdMax)
                return api_error(413, "payload_too_large", "cwd exceeds 1024 characters");
        }
        if (body.contains("enabled")) {
            if (!body.at("enabled").is_bool())
                return api_error(422, "invalid_request", "enabled must be a boolean");
            enabled = body.at("enabled").as_bool();
        }
        if (body.contains("require_approval")) {
            if (!body.at("require_approval").is_bool())
                return api_error(422, "invalid_request", "require_approval must be a boolean");
            require_approval = body.at("require_approval").as_bool();
        }
        if (!parse_model_field(body, ctx, model, err)) return err;
        s = ctx.schedules->update(id, title, prompt, cron, cwd, enabled, require_approval, model, code, msg);
    } else {
        return api_error(404, "not_found", "unknown schedule path");
    }
    if (!s) {
        int status = 422;
        if (code == "not_found") status = 404;
        else if (code == "internal_error") status = 500;
        return api_error(status, code.empty() ? "invalid_request" : code, msg);
    }
    return ok_json(ctx.schedules->public_json(*s), 200);
}

HttpResponse create_task(const HttpRequest& req, ApiContext& ctx) {
    Json body;
    HttpResponse err;
    if (!parse_object(req.body, body, err)) return err;

    std::string title = body.at("title").is_string() ? body.at("title").as_string() : "";
    std::string prompt;
    if (body.at("prompt").is_string()) prompt = body.at("prompt").as_string();
    else if (body.at("brief").is_string()) prompt = body.at("brief").as_string();
    else if (body.at("topic").is_string()) prompt = body.at("topic").as_string();
    PanelSpec panel;
    std::string panel_err;
    if (!parse_panel_spec(body, panel, panel_err)) return api_error(422, "invalid_request", panel_err);
    if (prompt.empty())
        return api_error(422, "invalid_request", "missing or empty prompt");
    if (static_cast<int>(title.size()) > kTitleMax)
        return api_error(413, "payload_too_large", "title exceeds 200 characters");
    if (static_cast<int>(prompt.size()) > kPromptMax)
        return api_error(413, "payload_too_large", "prompt exceeds 65536 characters");
    std::string parent_id;
    if (body.contains("parent_id") && !body.at("parent_id").is_null()) {
        if (!body.at("parent_id").is_string())
            return api_error(422, "invalid_request", "parent_id must be a string");
        parent_id = body.at("parent_id").as_string();
        if (!parent_id.empty() && !TaskStore::valid_id(parent_id))
            return api_error(422, "invalid_request", "invalid parent_id");
    }
    bool require_approval = body.at("require_approval").as_bool(false);
    bool supervise = supervise_by_default();
    if (body.contains("supervise") && !body.at("supervise").is_null()) {
        if (!body.at("supervise").is_bool())
            return api_error(422, "invalid_request", "supervise must be a boolean");
        supervise = body.at("supervise").as_bool();
    }
    std::string cwd, project;
    if (body.contains("cwd") && !body.at("cwd").is_null()) {
        if (!body.at("cwd").is_string())
            return api_error(422, "invalid_request", "cwd must be a string");
        cwd = body.at("cwd").as_string();
        if (static_cast<int>(cwd.size()) > kCwdMax)
            return api_error(413, "payload_too_large", "cwd exceeds 1024 characters");
    }
    if (body.contains("project") && !body.at("project").is_null()) {
        if (!body.at("project").is_string())
            return api_error(422, "invalid_request", "project must be a string");
        project = body.at("project").as_string();
        if (static_cast<int>(project.size()) > kProjectMax)
            return api_error(413, "payload_too_large", "project exceeds 200 characters");
    }
    std::vector<AttachmentIn> files;
    HttpResponse att_err;
    if (!parse_attachments(body, files, att_err)) return att_err;

    std::optional<std::string> model;
    if (!parse_model_field(body, ctx, model, err)) return err;
    long long max_calls = 0, max_tokens = 0, max_prompt_tokens = 0;
    if (!parse_positive_int(body, "max_calls", max_calls, err)) return err;
    if (!parse_positive_int(body, "max_tokens", max_tokens, err)) return err;
    if (!parse_positive_int(body, "max_prompt_tokens", max_prompt_tokens, err)) return err;
    std::optional<bool> thinking_off;
    if (!parse_thinking_field(body, thinking_off, err)) return err;

    auto idem = req.header("idempotency-key");
    std::string key = idem ? *idem : "";
    if (!key.empty() && !TaskStore::valid_idempotency_key(key))
        return api_error(422, "invalid_request", "invalid Idempotency-Key");
    if (!key.empty()) {
        std::string existing;
        auto kind = ctx.store->check_idempotency(key, req.body, existing);
        if (kind == TaskStore::Idempotency::Replay) {
            auto item = ctx.store->load(existing);
            if (item) return ok_json(ctx.store->public_json(*item), 200);
        }
        if (kind == TaskStore::Idempotency::Conflict)
            return api_error(409, "idempotency_conflict", "Idempotency-Key reused with a different body");
    }

    WorkItem item = ctx.store->create(title, prompt, parent_id, require_approval, cwd, project);
    if (supervise) item.supervise = true;
    if (panel.panel) {
        item.kind = "panel";
        item.panel_size = panel.size;
        item.personas = panel.personas;
    }
    apply_task_options(item, model, max_calls, max_tokens, max_prompt_tokens, thinking_off);
    if (item.supervise || panel.panel || model || max_calls || max_tokens || max_prompt_tokens || (thinking_off && *thinking_off))
        ctx.store->save(item);
    HttpResponse save_err;
    if (!save_attachments(ctx.store->task_dir(item.id), files, save_err)) return save_err;
    if (!key.empty()) ctx.store->remember_idempotency(key, req.body, item.id);
    if (ctx.spawn) ctx.spawn(item.id);
    auto saved = ctx.store->load(item.id);
    return ok_json(ctx.store->public_json(saved ? *saved : item), 201);
}

HttpResponse get_tasks(const HttpRequest& req, ApiContext& ctx) {
    auto page = ctx.store->list(query_limit(req), query_cursor(req));
    Json arr = Json::array();
    for (const auto& t : page.tasks) arr.push_back(ctx.store->public_json(t));
    Json j = Json::object();
    j.set("tasks", std::move(arr));
    if (page.next_cursor.empty())
        j.set("next_cursor", nullptr);
    else
        j.set("next_cursor", page.next_cursor);
    return ok_json(j);
}

HttpResponse get_task(ApiContext& ctx, const std::string& id) {
    auto item = ctx.store->load(id);
    if (!item) return api_error(404, "not_found", "task not found");
    return ok_json(ctx.store->public_json(*item));
}

HttpResponse get_task_events(const HttpRequest& req, ApiContext& ctx, const std::string& id) {
    long long since = 0;
    HttpResponse err;
    if (!parse_event_cursor(req, since, err)) return err;
    if (!ctx.store->load(id)) return api_error(404, "not_found", "task not found");
    auto page = ctx.store->events(id, since, query_limit(req));
    Json arr = Json::array();
    for (const auto& e : page.events) arr.push_back(ctx.store->event_json(e));
    Json j = Json::object();
    j.set("events", std::move(arr));
    j.set("next_since", page.next_since);
    return ok_json(j);
}

HttpResponse post_cancel(ApiContext& ctx, const std::string& id) {
    auto item = ctx.store->load(id);
    if (!item) return api_error(404, "not_found", "task not found");
    if (!ctx.store->request_cancel(id))
        return api_error(409, "conflict", "task is not cancelable");
    auto fresh = ctx.store->load(id);
    return ok_json(ctx.store->public_json(fresh ? *fresh : *item));
}

HttpResponse post_pause(ApiContext& ctx, const std::string& id, bool pause) {
    auto item = ctx.store->load(id);
    if (!item) return api_error(404, "not_found", "task not found");
    if (!ctx.store->set_paused(id, pause))
        return api_error(409, "conflict", pause ? "task is not running" : "task is not paused");
    auto fresh = ctx.store->load(id);
    return ok_json(ctx.store->public_json(fresh ? *fresh : *item));
}

HttpResponse post_approval(const HttpRequest& req, ApiContext& ctx, const std::string& id, bool approve) {
    Json body;
    HttpResponse err;
    if (!parse_object(req.body, body, err)) return err;
    if (!body.at("approval_id").is_string() || body.at("approval_id").as_string().empty())
        return api_error(422, "invalid_request", "approval_id is required");
    std::string aid = body.at("approval_id").as_string();
    if (!TaskStore::valid_approval_id(aid))
        return api_error(422, "invalid_request", "invalid approval_id");
    auto item = ctx.store->load(id);
    if (!item) return api_error(404, "not_found", "task not found");
    std::string code;
    if (!ctx.store->apply_approval(id, aid, approve, code)) {
        if (code == "not_found") return api_error(404, "not_found", "task not found");
        return api_error(409, "stale_approval", "approval_id is stale or does not match");
    }
    auto fresh = ctx.store->load(id);
    return ok_json(ctx.store->public_json(fresh ? *fresh : *item));
}

}  // namespace

bool resolve_expected_token(ApiContext& ctx, std::string& expected, HttpResponse& err) {
    expected = ctx.token;
    if (!ctx.token_path.empty()) {
        try {
            expected = load_api_token(ctx.token_path);
        } catch (const std::exception&) {
            err = api_error(500, "token_unreadable", "API token is unavailable");
            return false;
        }
    }
    if (expected.empty()) {
        err = unauthorized();
        return false;
    }
    return true;
}

bool authorize_ctx(const HttpRequest& req, ApiContext& ctx, HttpResponse& err) {
    std::string expected;
    if (!resolve_expected_token(ctx, expected, err)) return false;
    if (!authorize_bearer(req, expected)) {
        err = unauthorized();
        return false;
    }
    return true;
}

bool parse_nonneg_ll(const std::string& raw, long long& out) {
    if (raw.empty()) return false;
    std::size_t idx = 0;
    while (idx < raw.size() && (raw[idx] == ' ' || raw[idx] == '\t')) ++idx;
    if (idx >= raw.size() || raw[idx] == '+' || raw[idx] == '-') return false;
    try {
        std::size_t end = 0;
        long long n = std::stoll(raw.substr(idx), &end);
        end += idx;
        while (end < raw.size() && (raw[end] == ' ' || raw[end] == '\t')) ++end;
        if (end != raw.size() || n < 0) return false;
        out = n;
        return true;
    } catch (...) {
        return false;
    }
}

bool is_api_v1_path(const std::string& path) {
    return path == "/api/v1" || path.rfind("/api/v1/", 0) == 0;
}

bool is_sse_path(const std::string& method, const std::string& path) {
    return method == "GET" && path == "/api/v1/events";
}

bool parse_event_cursor(const HttpRequest& req, long long& since, HttpResponse& err) {
    since = 0;
    if (auto v = req.query_arg("since")) {
        if (!parse_nonneg_ll(*v, since)) {
            err = api_error(400, "invalid_request", "invalid since");
            return false;
        }
    }
    if (auto hid = req.header("last-event-id")) {
        long long n = 0;
        if (!parse_nonneg_ll(*hid, n)) {
            err = api_error(400, "invalid_request", "invalid Last-Event-ID");
            return false;
        }
        since = n;
    }
    return true;
}

HttpResponse handle_v1(const HttpRequest& req, ApiContext& ctx) {
    HttpResponse auth_err;
    if (!authorize_ctx(req, ctx, auth_err)) return auth_err;

    const std::string rest = strip_prefix(req.path);
    const std::string& m = req.method;

    if (m == "GET" && (rest == "/health" || rest == "/health/"))
        return health(ctx);
    if (m == "GET" && rest == "/state") {
        if (!ctx.agent) return api_error(503, "unavailable", "agent is not ready");
        return HttpResponse::json(200, ctx.agent->state_json().dump());
    }
    if (m == "GET" && rest == "/tasks") return get_tasks(req, ctx);
    if (m == "POST" && rest == "/tasks") return create_task(req, ctx);
    if (m == "GET" && rest == "/schedules") return get_schedules(ctx);
    if (m == "POST" && rest == "/schedules") return post_schedule(req, ctx);
    if (m == "GET" && rest == "/plan") return get_plan(ctx);
    if (m == "GET" && rest == "/events")
        return api_error(415, "invalid_request", "use the SSE stream on this path");

    if (rest.rfind("/tasks/", 0) == 0) {
        std::string tail = rest.substr(7);
        auto slash = tail.find('/');
        std::string id = slash == std::string::npos ? tail : tail.substr(0, slash);
        std::string verb = slash == std::string::npos ? "" : tail.substr(slash + 1);
        if (!TaskStore::valid_id(id)) return api_error(404, "not_found", "task not found");
        if (m == "GET" && verb.empty()) return get_task(ctx, id);
        if (m == "GET" && verb == "events") return get_task_events(req, ctx, id);
        if (m == "GET" && verb == "diff") return get_diff(ctx, id);
        if (m == "POST" && verb == "cancel") return post_cancel(ctx, id);
        if (m == "POST" && verb == "pause") return post_pause(ctx, id, true);
        if (m == "POST" && verb == "resume") return post_pause(ctx, id, false);
        if (m == "POST" && verb == "approve") return post_approval(req, ctx, id, true);
        if (m == "POST" && verb == "deny") return post_approval(req, ctx, id, false);
        if (m == "POST" && verb == "rerun") return post_rerun(req, ctx, id);
        if (m == "GET" && !verb.empty()) return api_error(404, "not_found", "unknown task path");
        if (m == "POST" && verb.empty()) return api_error(405, "method_not_allowed", "use a control verb");
        return api_error(405, "method_not_allowed", "method not allowed");
    }

    if (rest.rfind("/schedules/", 0) == 0) {
        std::string tail = rest.substr(11);
        auto slash = tail.find('/');
        std::string id = slash == std::string::npos ? tail : tail.substr(0, slash);
        std::string verb = slash == std::string::npos ? "" : tail.substr(slash + 1);
        if (!ScheduleStore::valid_id(id)) return api_error(404, "not_found", "schedule not found");
        if (m == "POST" && (verb == "update" || verb == "pause" || verb == "resume" || verb == "delete"))
            return post_schedule_verb(req, ctx, id, verb);
        if (m == "GET" && verb.empty()) return get_schedule(ctx, id);
        if (m == "GET") return api_error(404, "not_found", "unknown schedule path");
        return api_error(405, "method_not_allowed", "method not allowed");
    }

    if (m != "GET" && m != "POST")
        return api_error(405, "method_not_allowed", "method not allowed");
    return api_error(404, "not_found", "not found");
}

void stream_sse(int fd, const HttpRequest& req, ApiContext& ctx, std::atomic<bool>& running) {
    HttpResponse pre;
    if (!authorize_ctx(req, ctx, pre)) {
        std::string out = pre.render();
        ::write(fd, out.data(), out.size());
        return;
    }
    long long since = 0;
    if (!parse_event_cursor(req, since, pre)) {
        std::string out = pre.render();
        ::write(fd, out.data(), out.size());
        return;
    }
    const std::string headers =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/event-stream\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: keep-alive\r\n"
        "X-Accel-Buffering: no\r\n"
        "\r\n";
    if (::write(fd, headers.data(), headers.size()) <= 0) return;

    int limit = query_limit(req);
    while (running.load()) {
        auto page = ctx.store->all_events(since, limit);
        for (const auto& ev : page.events) {
            std::string data = ctx.store->event_json(ev).dump();
            std::string etype = ev.type;
            for (char& c : etype)
                if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) == 0x7f) c = ' ';
            std::string chunk = "id: " + std::to_string(ev.seq) + "\n" + "event: " + etype + "\n" +
                                "data: " + data + "\n\n";
            if (::write(fd, chunk.data(), chunk.size()) <= 0) return;
            since = ev.seq;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

}  // namespace la
