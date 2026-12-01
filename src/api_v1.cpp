#include "api_v1.hpp"
#include "harness.hpp"

#include "api_auth.hpp"
#include "model_check.hpp"

#include <chrono>
#include <optional>
#include <thread>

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
    return ok_json(j);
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
    if (item.supervise || panel.panel) {
        ctx.store->save(item);
    }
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
        if (m == "POST" && verb == "cancel") return post_cancel(ctx, id);
        if (m == "POST" && verb == "pause") return post_pause(ctx, id, true);
        if (m == "POST" && verb == "resume") return post_pause(ctx, id, false);
        if (m == "POST" && verb == "approve") return post_approval(req, ctx, id, true);
        if (m == "POST" && verb == "deny") return post_approval(req, ctx, id, false);
        if (m == "GET" && !verb.empty()) return api_error(404, "not_found", "unknown task path");
        if (m == "POST" && verb.empty()) return api_error(405, "method_not_allowed", "use a control verb");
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
            std::string chunk = "id: " + std::to_string(ev.seq) + "\n" + "event: " + ev.type + "\n" +
                                "data: " + data + "\n\n";
            if (::write(fd, chunk.data(), chunk.size()) <= 0) return;
            since = ev.seq;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

}  // namespace la
