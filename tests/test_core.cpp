// 100% offline unit tests: no vLLM, no network. All upstream interaction
// goes through a mocked HttpTransport.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "agent.hpp"
#include "cron.hpp"
#include "git_work.hpp"
#include "http.hpp"
#include "json.hpp"
#include "llm_client.hpp"
#include "model_select.hpp"
#include "run_cmd.hpp"
#include "web_server.hpp"

using namespace la;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        ++g_checks;                                                                 \
        if (!(cond)) {                                                              \
            ++g_failures;                                                           \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << "  " #cond "\n"; \
        }                                                                           \
    } while (0)

#define CHECK_EQ(a, b)                                                              \
    do {                                                                            \
        ++g_checks;                                                                 \
        if (!((a) == (b))) {                                                        \
            ++g_failures;                                                           \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << "  " #a " == "   \
                      << #b "  (got: " << (a) << " vs " << (b) << ")\n";            \
        }                                                                           \
    } while (0)

#define CHECK_THROWS(expr)                                                          \
    do {                                                                            \
        ++g_checks;                                                                 \
        bool threw = false;                                                         \
        try {                                                                       \
            (void)(expr);                                                           \
        } catch (...) {                                                             \
            threw = true;                                                           \
        }                                                                           \
        if (!threw) {                                                               \
            ++g_failures;                                                           \
            std::cerr << "FAIL " << __FILE__ << ":" << __LINE__ << "  " #expr       \
                      << " did not throw\n";                                       \
        }                                                                           \
    } while (0)

// A canned-response mock transport: no live vLLM call is ever made.
struct MockTransport : HttpTransport {
    struct Reply {
        int status = 200;
        std::string body;
    };
    std::vector<Reply> queue;
    bool unreachable = false;
    int calls = 0;
    std::string last_method;
    std::string last_path;
    std::string last_body;
    std::vector<std::pair<std::string, std::string>> last_headers;

    std::optional<UpstreamResponse> request(
        const std::string& host, int port, const std::string& method,
        const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& headers,
        const std::string& body) override {
        (void)host;
        (void)port;
        last_headers = headers;
        ++calls;
        last_method = method;
        last_path = path;
        last_body = body;
        if (unreachable) return std::nullopt;
        if (queue.empty())
            return UpstreamResponse{200,
                "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"ok\"}}]}"};
        Reply r = queue.front();
        queue.erase(queue.begin());
        return UpstreamResponse{r.status, r.body};
    }
};

static std::shared_ptr<MockTransport> make_mock() {
    return std::make_shared<MockTransport>();
}

static std::shared_ptr<LlmClient> make_client(std::shared_ptr<MockTransport> m,
                                              const std::string& base = "http://127.0.0.1:18020/v1") {
    LlmClient::Options o;
    o.base_url = base;
    o.model = "local";
    o.timeout_ms = 1000;
    return std::make_shared<LlmClient>(o, std::move(m));
}

// ---- JSON -----------------------------------------------------------------

static void test_json_roundtrip() {
    Json j = Json::object();
    j.set("str", "hello \"world\"\n\ttab");
    j.set("num", 42);
    j.set("neg", -1.5);
    j.set("bool", true);
    j.set("nil", nullptr);
    Json arr = Json::array();
    arr.push_back(1);
    arr.push_back(std::string("two"));
    arr.push_back(false);
    j.set("arr", std::move(arr));
    Json nested = Json::object();
    nested.set("deep", "ünicode ✓");
    j.set("nested", std::move(nested));

    std::string text = j.dump();
    Json p = Json::parse(text);
    CHECK(p.is_object());
    CHECK_EQ(p.at("str").as_string(), std::string("hello \"world\"\n\ttab"));
    CHECK_EQ(p.at("num").as_int(), 42);
    CHECK_EQ(p.at("neg").as_number(), -1.5);
    CHECK(p.at("bool").as_bool());
    CHECK(p.at("nil").is_null());
    CHECK_EQ(p.at("arr").size(), 3u);
    CHECK_EQ(p.at("arr").at(1).as_string(), std::string("two"));
    CHECK_EQ(p.at("nested").at("deep").as_string(), std::string("ünicode ✓"));
}

static void test_json_parse_errors() {
    CHECK_THROWS(Json::parse("{\"a\":}"));
    CHECK_THROWS(Json::parse("[1,2"));
    CHECK_THROWS(Json::parse("{\"a\" 1}"));
    CHECK_THROWS(Json::parse("tru"));
    CHECK_THROWS(Json::parse("1 2"));
    CHECK_THROWS(Json::parse("\"unterminated"));
    CHECK_THROWS(Json::parse("{'a':1}"));
    std::string ok64(64, '[');
    ok64 += std::string(64, ']');
    Json::parse(ok64);
    std::string deep65(65, '[');
    deep65 += std::string(65, ']');
    CHECK_THROWS(Json::parse(deep65));
    std::string ok_obj;
    for (int i = 0; i < 64; ++i) ok_obj += "{\"a\":";
    ok_obj += "1";
    for (int i = 0; i < 64; ++i) ok_obj += "}";
    Json::parse(ok_obj);
    std::string deep_obj;
    for (int i = 0; i < 65; ++i) deep_obj += "{\"a\":";
    deep_obj += "1";
    for (int i = 0; i < 65; ++i) deep_obj += "}";
    CHECK_THROWS(Json::parse(deep_obj));
}

static void test_json_deep_nesting_throws() {
    std::string deep(1000000, '[');
    deep += std::string(1000000, ']');
    CHECK_THROWS(Json::parse(deep));
}

static void test_json_unicode_escapes() {
    Json p = Json::parse("{\"s\":\"\\u00e9\\ud83d\\ude00\"}");
    CHECK_EQ(p.at("s").as_string(), std::string("\xC3\xA9\xF0\x9F\x98\x80"));
}

static void test_json_dump_large_number() {
    CHECK_EQ(Json(1e300).dump(), std::string("1.0000000000000001e+300"));
    CHECK_EQ(Json(-1e300).dump(), std::string("-1.0000000000000001e+300"));
    CHECK_EQ(Json(1e19).dump(), std::string("1e+19"));
    CHECK_EQ(Json(1.5e18).dump(), std::string("1.5e+18"));
    CHECK_EQ(Json(9.0e15).dump(), std::string("9000000000000000"));
    CHECK_EQ(Json(8999999999999999.0).dump(), std::string("8999999999999999"));
    CHECK_EQ(Json::parse("1e300").dump(), std::string("1.0000000000000001e+300"));
    CHECK_EQ(Json::parse("-1e300").dump(), std::string("-1.0000000000000001e+300"));
}

static void test_json_dump_non_finite() {
    CHECK_EQ(Json(std::numeric_limits<double>::infinity()).dump(), std::string("null"));
    CHECK_EQ(Json(-std::numeric_limits<double>::infinity()).dump(), std::string("null"));
    CHECK_EQ(Json(std::numeric_limits<double>::quiet_NaN()).dump(), std::string("null"));
}

static void test_json_number_range() {
    bool overflow_runtime = false;
    try {
        Json::parse("1e999");
    } catch (const std::runtime_error&) {
        overflow_runtime = true;
    } catch (...) {
    }
    CHECK(overflow_runtime);
    CHECK_THROWS(Json::parse("-1e999"));
    CHECK_EQ(Json::parse("1e-999").as_number(), 0.0);
    CHECK_EQ(Json::parse("1.7976931348623157e308").as_number(), 1.7976931348623157e308);
}

static void test_json_unpaired_surrogates() {
    CHECK_THROWS(Json::parse("\"\\ud800\""));
    CHECK_THROWS(Json::parse("\"\\ud800x\""));
    CHECK_THROWS(Json::parse("\"\\ud800\\u0041\""));
    CHECK_THROWS(Json::parse("\"\\udc00\""));
    CHECK_THROWS(Json::parse("\"\\udbff\\ud800\""));
    Json ok = Json::parse("\"\\ud83d\\ude00\"");
    CHECK_EQ(ok.as_string(), std::string("\xF0\x9F\x98\x80"));
}

// ---- URL / HTTP parsing -----------------------------------------------------

static void test_url_decode() {
    CHECK_EQ(url_decode("a%20b+c%2Fd"), std::string("a b c/d"));  // '+' = space (form encoding)
    CHECK_EQ(url_decode("a%2Bb"), std::string("a+b"));            // literal '+' is %2B
    CHECK_EQ(url_decode("100%25"), std::string("100%"));
    CHECK_EQ(url_decode("plain"), std::string("plain"));
}

static void test_parse_http_url() {
    std::string host;
    int port = 0;
    std::string base;
    parse_http_url("http://127.0.0.1:18020/v1", host, port, base);
    CHECK_EQ(host, std::string("127.0.0.1"));
    CHECK_EQ(port, 18020);
    CHECK_EQ(base, std::string("/v1"));

    parse_http_url("http://host:80/x", host, port, base);
    CHECK_EQ(host, std::string("host"));
    CHECK_EQ(port, 80);
    CHECK_EQ(base, std::string("/x"));

    parse_http_url("http://host", host, port, base);
    CHECK_EQ(port, 80);
    CHECK_EQ(base, std::string("/"));

    CHECK_THROWS(parse_http_url("https://h:1/", host, port, base));
    CHECK_THROWS(parse_http_url("http://:1/", host, port, base));
    CHECK_THROWS(parse_http_url("http://h:x/", host, port, base));
}

static void test_parse_request_basic() {
    std::string raw =
        "GET /api/events?since=7&x=a%20b HTTP/1.1\r\n"
        "Host: localhost:8080\r\n"
        "X-Custom:  value \r\n"
        "\r\n";
    HttpRequest r = parse_request(raw);
    CHECK_EQ(r.method, std::string("GET"));
    CHECK_EQ(r.path, std::string("/api/events"));
    CHECK_EQ(r.query, std::string("since=7&x=a%20b"));
    CHECK_EQ(r.query_arg("since").value_or(""), std::string("7"));
    CHECK_EQ(r.query_arg("x").value_or(""), std::string("a b"));
    CHECK(!r.query_arg("nope").has_value());
    CHECK_EQ(r.header("x-custom").value_or(""), std::string("value"));
    CHECK_EQ(r.header("X-CUSTOM").value_or(""), std::string("value"));
    CHECK(!r.header("missing").has_value());
    CHECK(r.body.empty());
}

static void test_parse_request_body() {
    std::string body = "{\"prompt\":\"hi\"}";
    std::string raw =
        "POST /api/chat HTTP/1.1\r\n"
        "Host: h\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: " +
        std::to_string(body.size()) + "\r\n"
        "\r\n" +
        body;
    HttpRequest r = parse_request(raw);
    CHECK_EQ(r.method, std::string("POST"));
    CHECK_EQ(r.path, std::string("/api/chat"));
    CHECK_EQ(r.body, body);
    CHECK_EQ(r.header("content-type").value_or(""), std::string("application/json"));
}

static void test_parse_request_body_too_large() {
    std::string body(kMaxHttpBody + 1, 'x');
    std::string raw = "POST /api/v1/tasks HTTP/1.1\r\nContent-Length: " + std::to_string(body.size()) +
                      "\r\n\r\n" + body;
    bool threw = false;
    try {
        parse_request(raw);
    } catch (const HttpError& e) {
        threw = true;
        CHECK_EQ(e.status(), 413);
        CHECK_EQ(e.code(), std::string("payload_too_large"));
    }
    CHECK(threw);
}

static void test_parse_request_errors() {
    CHECK_THROWS(parse_request(""));
    CHECK_THROWS(parse_request("GET / HTTP/1.1\r\nHost: h\r\n"));  // no terminator
    CHECK_THROWS(parse_request("NOPE\r\n\r\n"));                    // bad request line
    CHECK_THROWS(parse_request("GET / HTTP/1.1\r\nNoColonHere\r\n\r\n"));
}

// ---- LlmClient --------------------------------------------------------------

static void test_llm_client_happy_path() {
    auto m = make_mock();
    auto llm = make_client(m);
    m->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"hello there\"}}]}"});
    std::string out = llm->chat({{"user", "hi"}});
    CHECK_EQ(out, std::string("hello there"));
    CHECK_EQ(m->calls, 1);
    CHECK_EQ(m->last_method, std::string("POST"));
    CHECK_EQ(m->last_path, std::string("/v1/chat/completions"));
    // The request body must be a proper OpenAI chat-completions payload.
    Json sent = Json::parse(m->last_body);
    CHECK_EQ(sent.at("model").as_string(), std::string("local"));
    CHECK_EQ(sent.at("messages").at(0).at("role").as_string(), std::string("user"));
    CHECK_EQ(sent.at("messages").at(0).at("content").as_string(), std::string("hi"));
}

// The regression test: a body with an "error" member (e.g. {"error":"boom"})
// must throw, never fall back to returning the raw response.
static void test_llm_client_bad_response_shape_throws() {
    auto m = make_mock();
    auto llm = make_client(m);
    m->queue.push_back({200, "{\"error\":\"boom\"}"});
    CHECK_THROWS(llm->chat({{"user", "hi"}}));
}

static void test_llm_client_missing_choices_throws() {
    auto m = make_mock();
    auto llm = make_client(m);
    m->queue.push_back({200, "{\"id\":\"x\"}"});
    CHECK_THROWS(llm->chat({{"user", "hi"}}));

    m->queue.push_back({200, "{\"choices\":[]}"});
    CHECK_THROWS(llm->chat({{"user", "hi"}}));

    m->queue.push_back({200, "{\"choices\":[{\"finish_reason\":\"stop\"}]}"});
    CHECK_THROWS(llm->chat({{"user", "hi"}}));

    m->queue.push_back({200, "{\"choices\":[{\"message\":{\"role\":\"assistant\"}}]}"});
    CHECK_THROWS(llm->chat({{"user", "hi"}}));
}

static void test_llm_client_non_200_throws() {
    auto m = make_mock();
    auto llm = make_client(m);
    m->queue.push_back({503, "{\"error\":\"busy\"}"});
    CHECK_THROWS(llm->chat({{"user", "hi"}}));
}

static void test_llm_client_unreachable_throws() {
    auto m = make_mock();
    m->unreachable = true;
    auto llm = make_client(m);
    CHECK_THROWS(llm->chat({{"user", "hi"}}));
}

static void test_llm_client_api_key_header() {
    auto m = make_mock();
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    o.api_key = "sekret";
    auto llm = std::make_shared<LlmClient>(o, m);
    llm->chat({{"user", "hi"}});
    bool have_auth = false;
    for (const auto& kv : m->last_headers)
        if (kv.first == "Authorization" && kv.second == "Bearer sekret") have_auth = true;
    CHECK(have_auth);
}

static void test_llm_client_non_json_throws() {
    auto m = make_mock();
    auto llm = make_client(m);
    m->queue.push_back({200, "<html>gateway</html>"});
    CHECK_THROWS(llm->chat({{"user", "hi"}}));
}

static void test_llm_client_bad_url_throws_llm_error() {
    auto m = make_mock();
    auto llm = make_client(m, "https://127.0.0.1:18020/v1");
    bool saw_llm_error = false;
    try {
        llm->chat({{"user", "hi"}});
    } catch (const LlmError& e) {
        saw_llm_error = true;
        CHECK_EQ(e.code(), std::string("invalid_url"));
        CHECK(m->calls == 0);
    }
    CHECK(saw_llm_error);

    auto m2 = make_mock();
    auto llm2 = make_client(m2, "http://");
    bool saw_llm_error2 = false;
    try {
        llm2->chat({{"user", "hi"}});
    } catch (const LlmError& e) {
        saw_llm_error2 = true;
        CHECK_EQ(e.code(), std::string("invalid_url"));
    }
    CHECK(saw_llm_error2);
}

static void test_llm_client_deep_json_throws_llm_error() {
    auto m = make_mock();
    auto llm = make_client(m);
    std::string deep(1000000, '[');
    deep += std::string(1000000, ']');
    m->queue.push_back({200, deep});
    bool saw_llm_error = false;
    try {
        llm->chat({{"user", "hi"}});
    } catch (const LlmError& e) {
        saw_llm_error = true;
        CHECK_EQ(e.code(), std::string("invalid_response"));
    }
    CHECK(saw_llm_error);
}

// ---- Agent ------------------------------------------------------------------

static void test_agent_turn_and_events() {
    auto m = make_mock();
    auto llm = make_client(m);
    Agent agent(llm);

    m->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"on it\"}}]}"});
    TurnResult t = agent.run_turn("check the inbox");
    CHECK_EQ(t.reply, std::string("on it"));
    CHECK(t.tokens_in > 0);
    CHECK(t.tokens_out > 0);

    Json ev = agent.events_json(0);
    CHECK(ev.is_array());
    bool saw_subagent = false, saw_tool = false;
    for (std::size_t i = 0; i < ev.size(); ++i) {
        std::string type = ev.at(i).at("type").as_string();
        if (type == "subagent") saw_subagent = true;
        if (type == "tool") saw_tool = true;
    }
    CHECK(saw_subagent);
    CHECK(saw_tool);

    Json st = agent.state_json();
    CHECK_EQ(st.at("agent").as_string(), std::string("Head of Staff"));
    CHECK(st.at("context").at("tokens_in_total").as_int() > 0);
    CHECK(st.at("subagents").is_array());
    CHECK(st.at("tasks").is_array());
}

static void test_agent_compaction() {
    auto m = make_mock();
    auto llm = make_client(m);
    Agent::Config cfg;
    cfg.compact_at = 80;
    Agent agent(llm, "Head of Staff", cfg);
    for (int i = 0; i < 30; ++i)
        agent.run_turn("turn number " + std::to_string(i));
    Json st = agent.state_json();
    CHECK(st.at("context").at("compactions").as_int() >= 1);
    CHECK(st.at("context").at("messages").as_int() <= 24);
}

static void test_agent_failure_rolls_back() {
    auto m = make_mock();
    m->unreachable = true;
    auto llm = make_client(m);
    Agent agent(llm);
    CHECK_THROWS(agent.run_turn("hello"));
    // The failed user message must not stay in history.
    Json st = agent.state_json();
    CHECK_EQ(st.at("context").at("messages").as_int(), 1);  // system only
    bool saw_fail = false;
    Json ev = agent.events_json(0);
    for (std::size_t i = 0; i < ev.size(); ++i)
        if (ev.at(i).at("type").as_string() == "system") saw_fail = true;
    CHECK(saw_fail);
}

static void test_agent_state_roundtrip() {
    auto m = make_mock();
    auto llm = make_client(m);
    Agent a1(llm);
    m->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"fine\"}}]}"});
    a1.run_turn("do the thing");

    Agent a2(llm);
    a2.import_state(a1.export_state());
    Json s1 = a1.state_json();
    Json s2 = a2.state_json();
    CHECK_EQ(s2.at("context").at("tokens_in_total").as_int(),
             s1.at("context").at("tokens_in_total").as_int());
    CHECK_EQ(s2.at("context").at("compactions").as_int(),
             s1.at("context").at("compactions").as_int());
    CHECK_EQ(s2.at("subagents").size(), s1.at("subagents").size());
}

static void test_agent_import_empty_subagents() {
    auto m = make_mock();
    auto llm = make_client(m);
    Agent agent(llm, "Head of Staff");

    Json j = Json::object();
    j.set("history", Json::array());
    j.set("context", Json::object());
    j.set("subagents", Json::array());
    j.set("tasks", Json::array());
    agent.import_state(j);

    m->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"still up\"}}]}"});
    TurnResult t = agent.run_turn("hello again");
    CHECK_EQ(t.reply, std::string("still up"));
    Json st = agent.state_json();
    CHECK_EQ(st.at("context").at("messages").as_int(), 3);
    CHECK_EQ(st.at("subagents").size(), 0u);
}

// ---- WebServer handlers (no socket involved) --------------------------------

static std::shared_ptr<WebServer> make_server(std::shared_ptr<MockTransport> m,
                                              WebOptions* opts = nullptr) {
    auto llm = make_client(m);
    auto agent = std::make_shared<Agent>(llm);
    WebOptions w;
    w.bind = "127.0.0.1";
    w.port = 0;  // never bound in tests
    if (opts) *opts = w;
    return std::make_shared<WebServer>(w, agent);
}

static void test_web_dashboard() {
    auto m = make_mock();
    auto server = make_server(m);
    HttpRequest req;
    req.method = "GET";
    req.path = "/";
    HttpResponse r = server->handle(req);
    CHECK_EQ(r.status, 200);
    CHECK(r.body.find("Head of Staff") != std::string::npos);
    CHECK(r.body.find("<!doctype html>") != std::string::npos);
    CHECK(r.body.find("charset=utf-8") != std::string::npos ||
          r.headers.at(0).second.find("text/html") != std::string::npos);
    std::string rendered = r.render();
    CHECK(rendered.find("HTTP/1.1 200 OK") == 0);
    CHECK(rendered.find("Content-Length: ") != std::string::npos);
}

static void test_web_state() {
    auto m = make_mock();
    auto server = make_server(m);
    HttpRequest req;
    req.method = "GET";
    req.path = "/api/state";
    HttpResponse r = server->handle(req);
    CHECK_EQ(r.status, 200);
    Json j = Json::parse(r.body);
    CHECK_EQ(j.at("agent").as_string(), std::string("Head of Staff"));
    CHECK(j.contains("context"));
    CHECK(j.contains("subagents"));
    CHECK(j.contains("tasks"));
}

static void test_web_events() {
    auto m = make_mock();
    auto llm = make_client(m);
    auto agent = std::make_shared<Agent>(llm);
    m->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"yes\"}}]}"});
    agent->run_turn("first");
    long long mid = agent->last_event_id();
    m->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"again\"}}]}"});
    agent->run_turn("second");

    WebOptions w;
    w.bind = "127.0.0.1";
    w.port = 0;
    WebServer server(w, agent);

    HttpRequest req;
    req.method = "GET";
    req.path = "/api/events";
    req.query = "since=" + std::to_string(mid);
    HttpResponse r = server.handle(req);
    CHECK_EQ(r.status, 200);
    Json arr = Json::parse(r.body);
    CHECK(arr.is_array());
    CHECK(arr.size() > 0);
    for (std::size_t i = 0; i < arr.size(); ++i)
        CHECK(arr.at(i).at("id").as_int() > mid);

    // No since param returns everything.
    req.query = "";
    r = server.handle(req);
    CHECK(Json::parse(r.body).size() > arr.size());

    req.query = "since=abc";
    r = server.handle(req);
    CHECK_EQ(r.status, 400);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("invalid_request"));
}

static void test_web_chat_ok() {
    auto m = make_mock();
    auto server = make_server(m);
    m->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"all done\"}}]}"});

    HttpRequest req;
    req.method = "POST";
    req.path = "/api/chat";
    req.body = "{\"prompt\":\"write the report\"}";
    HttpResponse r = server->handle(req);
    CHECK_EQ(r.status, 200);
    Json j = Json::parse(r.body);
    CHECK_EQ(j.at("reply").as_string(), std::string("all done"));
    CHECK(j.contains("tokens_in"));
    CHECK(j.contains("event_id"));
}

// Upstream vLLM busy/unreachable must surface as a clean 503 JSON error,
// never a hang.
static void test_web_chat_upstream_busy_returns_503() {
    auto m = make_mock();
    m->unreachable = true;
    auto server = make_server(m);

    HttpRequest req;
    req.method = "POST";
    req.path = "/api/chat";
    req.body = "{\"prompt\":\"hello\"}";
    HttpResponse r = server->handle(req);
    CHECK_EQ(r.status, 503);
    Json j = Json::parse(r.body);
    CHECK(j.contains("error"));
    CHECK(j.contains("hint"));
    CHECK(j.at("error").as_string().find("unreachable") != std::string::npos);
}

static void test_web_chat_bad_envelope_returns_503() {
    auto m = make_mock();
    m->queue.push_back({200, "{\"error\":\"boom\"}"});
    auto server = make_server(m);

    HttpRequest req;
    req.method = "POST";
    req.path = "/api/chat";
    req.body = "{\"prompt\":\"hello\"}";
    HttpResponse r = server->handle(req);
    CHECK_EQ(r.status, 503);
    CHECK(Json::parse(r.body).at("error").as_string().find("boom") != std::string::npos);
}

static void test_web_chat_missing_prompt() {
    auto m = make_mock();
    auto server = make_server(m);

    HttpRequest req;
    req.method = "POST";
    req.path = "/api/chat";
    req.body = "{}";
    CHECK_EQ(server->handle(req).status, 400);

    req.body = "not json";
    CHECK_EQ(server->handle(req).status, 400);
}

static void test_web_not_found() {
    auto m = make_mock();
    auto server = make_server(m);
    HttpRequest req;
    req.method = "GET";
    req.path = "/api/nope";
    HttpResponse r = server->handle(req);
    CHECK_EQ(r.status, 404);
    CHECK(Json::parse(r.body).contains("error"));
}

static void test_web_state_sink() {
    auto m = make_mock();
    auto llm = make_client(m);
    auto agent = std::make_shared<Agent>(llm);
    WebOptions w;
    w.bind = "127.0.0.1";
    w.port = 0;
    WebServer server(w, agent);

    bool called = false;
    server.set_state_sink([&called](const Json&) { called = true; });
    m->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"ok\"}}]}"});
    HttpRequest req;
    req.method = "POST";
    req.path = "/api/chat";
    req.body = "{\"prompt\":\"hi\"}";
    server.handle(req);
    CHECK(called);
}

// ---- Response rendering ------------------------------------------------------

static void test_response_render() {
    HttpResponse r = HttpResponse::json(503, "{\"error\":\"x\"}");
    std::string out = r.render();
    CHECK(out.find("HTTP/1.1 503 Service Unavailable\r\n") == 0);
    CHECK(out.find("Content-Type: application/json; charset=utf-8\r\n") != std::string::npos);
    CHECK(out.find("Content-Length: 13\r\n") != std::string::npos);
    CHECK(out.find("Connection: close\r\n\r\n") != std::string::npos);
    CHECK(out.rfind("{\"error\":\"x\"}") == out.size() - 13);
}


struct TzGuard {
    std::string old;
    bool had = false;
    TzGuard() {
        if (const char* z = std::getenv("TZ")) {
            had = true;
            old = z;
        }
        setenv("TZ", "Europe/Budapest", 1);
        tzset();
    }
    ~TzGuard() {
        if (had)
            setenv("TZ", old.c_str(), 1);
        else
            unsetenv("TZ");
        tzset();
    }
};

static long long local_ms(int y, int mon, int d, int h, int min, int isdst = -1) {
    std::tm t{};
    t.tm_year = y - 1900;
    t.tm_mon = mon - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = min;
    t.tm_sec = 0;
    t.tm_isdst = isdst;
    time_t sec = mktime(&t);
    CHECK(sec != static_cast<time_t>(-1));
    return static_cast<long long>(sec) * 1000;
}

static void test_cron_parse_and_next() {
    TzGuard tz;
    CronExpr e;
    std::string err;
    CHECK(parse_cron("*/15 9-17 * * 1-5", e, err));
    CHECK(e.ok);
    CHECK(!parse_cron("* * *", e, err));
    CHECK(!parse_cron("60 * * * *", e, err));
    CHECK(!parse_cron("* * * * * *", e, err));
    CHECK(!parse_cron("", e, err));
    CHECK(!parse_cron("1-0 * * * *", e, err));
    CHECK(!parse_cron("0 24 * * *", e, err));
    CHECK(parse_cron("0 12 * * *", e, err));
    CHECK(parse_cron("0 0 1 jan *", e, err));
    CHECK(parse_cron("30 2 * * 0,7", e, err));

    auto n = cron_next_ms("0 12 * * *", local_ms(2026, 1, 15, 10, 0));
    CHECK(n.has_value());
    CHECK_EQ(*n, local_ms(2026, 1, 15, 12, 0));
    n = cron_next_ms("0 12 * * *", local_ms(2026, 1, 15, 12, 0));
    CHECK(n.has_value());
    CHECK_EQ(*n, local_ms(2026, 1, 16, 12, 0));
    n = cron_next_ms("*/15 * * * *", local_ms(2026, 1, 15, 10, 7));
    CHECK(n.has_value());
    CHECK_EQ(*n, local_ms(2026, 1, 15, 10, 15));
    n = cron_next_ms("0 9 * * 1-5", local_ms(2026, 1, 16, 10, 0));
    CHECK(n.has_value());
    CHECK_EQ(*n, local_ms(2026, 1, 19, 9, 0));
}

// ---- git_diff_since ---------------------------------------------------------

static bool git_ok(const std::string& cwd, const std::vector<std::string>& args) {
    std::vector<std::string> argv = {"/usr/bin/git"};
    argv.insert(argv.end(), args.begin(), args.end());
    CmdResult r = run_cmd(argv, cwd, 5000);
    return r.status == 0;
}

static void write_file(const std::string& path, const std::string& body) {
    std::ofstream out(path);
    out << body;
}

static std::string fresh_git_dir(const std::string& name) {
    std::string dir = (std::filesystem::temp_directory_path() / name).string();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    return dir;
}

// A renamed file (git mv) must carry real add/delete counts, not zeros.
static void test_git_diff_since_rename() {
    std::string dir = fresh_git_dir("lac-gitsince-test");
    CHECK(git_ok(dir, {"init", "-q", "."}));
    std::string body;
    for (int i = 0; i < 20; ++i) body += "line " + std::to_string(i) + "\n";
    write_file(dir + "/src.txt", body);
    CHECK(git_ok(dir, {"add", "src.txt"}));
    CHECK(git_ok(dir, {"-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "c1"}));
    CHECK(git_ok(dir, {"mv", "src.txt", "dest.txt"}));
    std::string body2;
    for (int i = 0; i < 20; ++i) body2 += (i == 5 ? "changed line 5" : "line " + std::to_string(i)) + "\n";
    write_file(dir + "/dest.txt", body2);

    std::string err_code, err_msg;
    Json out = git_diff_since(dir, "", err_code, err_msg);
    CHECK(err_code.empty());
    CHECK(out.is_object());
    CHECK(!out.at("base").as_string().empty());
    Json files = out.at("files");
    CHECK(files.is_array());
    CHECK_EQ(files.size(), 1u);
    if (files.size() == 1) {
        Json f = files.at(0);
        CHECK_EQ(f.at("path").as_string(), std::string("dest.txt"));
        CHECK_EQ(f.at("status").as_string(), std::string("R"));
        CHECK_EQ(f.at("additions").as_int(), 1);
        CHECK_EQ(f.at("deletions").as_int(), 1);
    }
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

static void test_git_diff_since_rename_in_dir() {
    std::string dir = fresh_git_dir("lac-gitsince-dir-test");
    std::string sub = dir + "/pkg";
    std::error_code ec;
    std::filesystem::create_directories(sub, ec);
    CHECK(git_ok(dir, {"init", "-q", "."}));
    std::string body;
    for (int i = 0; i < 20; ++i) body += "line " + std::to_string(i) + "\n";
    write_file(sub + "/a.txt", body);
    CHECK(git_ok(dir, {"add", "pkg/a.txt"}));
    CHECK(git_ok(dir, {"-c", "user.name=t", "-c", "user.email=t@t", "commit", "-q", "-m", "c1"}));
    CHECK(git_ok(dir, {"mv", "pkg/a.txt", "pkg/b.txt"}));
    std::string body2;
    for (int i = 0; i < 20; ++i) body2 += (i == 5 ? "changed line 5" : "line " + std::to_string(i)) + "\n";
    write_file(sub + "/b.txt", body2);

    std::string err_code, err_msg;
    Json out = git_diff_since(dir, "", err_code, err_msg);
    CHECK(err_code.empty());
    CHECK(out.is_object());
    Json files = out.at("files");
    CHECK(files.is_array());
    CHECK_EQ(files.size(), 1u);
    if (files.size() == 1) {
        Json f = files.at(0);
        CHECK_EQ(f.at("path").as_string(), std::string("pkg/b.txt"));
        CHECK_EQ(f.at("status").as_string(), std::string("R"));
        CHECK_EQ(f.at("additions").as_int(), 1);
        CHECK_EQ(f.at("deletions").as_int(), 1);
    }
    std::filesystem::remove_all(dir, ec);
}

static void test_cron_dst() {
    TzGuard tz;
    auto n = cron_next_ms("0 2 * * *", local_ms(2026, 3, 29, 1, 50, 0));
    CHECK(n.has_value());
    CHECK_EQ(*n, local_ms(2026, 3, 30, 2, 0, 1));
    n = cron_next_ms("30 2 * * *", local_ms(2026, 3, 29, 1, 50, 0));
    CHECK(n.has_value());
    CHECK_EQ(*n, local_ms(2026, 3, 30, 2, 30, 1));
    n = cron_next_ms("30 3 * * *", local_ms(2026, 3, 29, 1, 50, 0));
    CHECK(n.has_value());
    CHECK_EQ(*n, local_ms(2026, 3, 29, 3, 30, 1));

    long long first_230 = local_ms(2026, 10, 25, 2, 30, 1);
    n = cron_next_ms("30 2 * * *", local_ms(2026, 10, 25, 1, 50, 1));
    CHECK(n.has_value());
    CHECK_EQ(*n, first_230);
    n = cron_next_ms("30 2 * * *", first_230);
    CHECK(n.has_value());
    CHECK_EQ(*n, local_ms(2026, 10, 26, 2, 30, 0));
}

static void test_default_task_max_calls() {
    unsetenv("LAC_TASK_MAX_CALLS");
    CHECK_EQ(kDefaultTaskMaxCalls, 256LL);
    CHECK_EQ(env_task_max_calls(), 256LL);
    CHECK_EQ(effective_max_calls(0), 256LL);
    CHECK_EQ(effective_max_calls(8), 8LL);
    setenv("LAC_TASK_MAX_CALLS", "8x", 1);
    CHECK_EQ(env_task_max_calls(), 256LL);
    setenv("LAC_TASK_MAX_CALLS", "8", 1);
    CHECK_EQ(env_task_max_calls(), 8LL);
    unsetenv("LAC_TASK_MAX_CALLS");
}

static void test_model_catalog_deep_json_rejected() {
    unsetenv("LAC_COMPANION_URL");
    unsetenv("ARTIXRICE_PI_MODELS");
    setenv("LAC_PI_MODELS", "/nonexistent/lac-test/models.json", 1);

    auto mock = make_mock();
    std::string deep(1000000, '[');
    deep += std::string(1000000, ']');
    mock->queue.push_back({200, deep});
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    ModelCatalog cat = load_model_catalog(mock.get(), o);
    CHECK(cat.models.empty());
    CHECK(cat.source.empty());

    mock = make_mock();
    mock->queue.push_back({200, "{\"data\":[{\"id\":\"m1\"}]}"});
    cat = load_model_catalog(mock.get(), o);
    CHECK_EQ(cat.models.size(), std::size_t(1));
    CHECK_EQ(cat.models[0].id, std::string("m1"));
    CHECK_EQ(cat.source, std::string("llm"));

    unsetenv("LAC_PI_MODELS");
}

// ---- run_cmd ---------------------------------------------------------------

static bool leaf_still_running(long pid) {
    std::ifstream in("/proc/" + std::to_string(pid) + "/stat");
    std::string line;
    if (!std::getline(in, line)) return false;
    std::size_t pos = line.rfind(')');
    return pos != std::string::npos && pos + 2 < line.size() && line[pos + 2] != 'Z';
}

static void test_run_cmd_timeout_kills_process_group() {
    std::string dir = (std::filesystem::temp_directory_path() / "lac-runcmd-pg-test").string();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    std::string pidfile = dir + "/leaf.pid";
    std::vector<std::string> argv = {"/bin/sh", "-c", "sleep 30 & echo $! > " + pidfile + "; wait"};
    CmdResult r = run_cmd(argv, "", 300);
    CHECK(r.started);
    CHECK(r.timed_out);
    long leaf = 0;
    for (int i = 0; i < 100 && leaf == 0; ++i) {
        std::ifstream in(pidfile);
        std::string s;
        if (std::getline(in, s)) {
            char* end = nullptr;
            long v = std::strtol(s.c_str(), &end, 10);
            if (end != s.c_str() && v > 0) leaf = v;
        }
        if (leaf == 0) std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(leaf > 0);
    if (leaf > 0) {
        bool gone = false;
        for (int i = 0; i < 250 && !gone; ++i) {
            if (!leaf_still_running(leaf))
                gone = true;
            else
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(gone);
    }
    std::filesystem::remove_all(dir, ec);
}

static void test_model_catalog_tagged_ids() {
    unsetenv("LAC_COMPANION_URL");
    unsetenv("ARTIXRICE_PI_MODELS");
    std::string dir = (std::filesystem::temp_directory_path() / "lac-models-test").string();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    std::string path = dir + "/models.json";
    write_file(path, "{\"models\":[\"llama3.1:8b\",\"gpt-4o-mini\","
                     "{\"id\":\"mistral:7b\"},{\"id\":\"qwen2.5:0.5b\",\"disabled\":true}]}\n");
    setenv("LAC_PI_MODELS", path.c_str(), 1);
    LlmClient::Options o;
    ModelCatalog cat = load_model_catalog(nullptr, o);
    CHECK_EQ(cat.source, std::string("pi_models"));
    CHECK_EQ(cat.models.size(), std::size_t(4));
    std::string err_code, err_msg;
    CHECK(validate_model_id("llama3.1:8b", nullptr, o, err_code, err_msg));
    CHECK(validate_model_id("gpt-4o-mini", nullptr, o, err_code, err_msg));
    CHECK(!validate_model_id("qwen2.5:0.5b", nullptr, o, err_code, err_msg));
    CHECK_EQ(err_code, std::string("model_disabled"));
    unsetenv("LAC_PI_MODELS");
    std::filesystem::remove_all(dir, ec);
}

static void test_model_catalog_pi_file_size_limit() {
    unsetenv("LAC_COMPANION_URL");
    unsetenv("ARTIXRICE_PI_MODELS");
    std::string dir = (std::filesystem::temp_directory_path() / "lac-models-size-test").string();
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    std::string path = dir + "/models.json";
    write_file(path, "{\"models\":[\"size-test:1\"],\"pad\":\"" + std::string(11 * 1024 * 1024, 'a') + "\"}\n");
    setenv("LAC_PI_MODELS", path.c_str(), 1);
    LlmClient::Options o;
    ModelCatalog cat = load_model_catalog(nullptr, o);
    CHECK(cat.models.empty());
    CHECK(cat.source.empty());
    std::string small = dir + "/small.json";
    write_file(small, "{\"models\":[\"small:1\"]}\n");
    setenv("LAC_PI_MODELS", small.c_str(), 1);
    cat = load_model_catalog(nullptr, o);
    CHECK_EQ(cat.source, std::string("pi_models"));
    CHECK_EQ(cat.models.size(), std::size_t(1));
    CHECK_EQ(cat.models[0].id, std::string("small:1"));
    unsetenv("LAC_PI_MODELS");
    std::filesystem::remove_all(dir, ec);
}

int main() {
    test_json_roundtrip();
    test_json_parse_errors();
    test_json_deep_nesting_throws();
    test_json_unicode_escapes();
    test_json_unpaired_surrogates();
    test_json_dump_large_number();
    test_json_dump_non_finite();
    test_json_number_range();
    test_url_decode();
    test_parse_http_url();
    test_parse_request_basic();
    test_parse_request_body();
    test_parse_request_errors();
    test_parse_request_body_too_large();
    test_llm_client_happy_path();
    test_llm_client_bad_response_shape_throws();
    test_llm_client_missing_choices_throws();
    test_llm_client_non_200_throws();
    test_llm_client_unreachable_throws();
    test_llm_client_api_key_header();
    test_llm_client_non_json_throws();
    test_llm_client_bad_url_throws_llm_error();
    test_llm_client_deep_json_throws_llm_error();
    test_agent_turn_and_events();
    test_agent_compaction();
    test_agent_failure_rolls_back();
    test_agent_state_roundtrip();
    test_agent_import_empty_subagents();
    test_web_dashboard();
    test_web_state();
    test_web_events();
    test_web_chat_ok();
    test_web_chat_upstream_busy_returns_503();
    test_web_chat_bad_envelope_returns_503();
    test_web_chat_missing_prompt();
    test_web_not_found();
    test_web_state_sink();
    test_response_render();
    test_cron_parse_and_next();
    test_cron_dst();
    test_model_catalog_deep_json_rejected();
    test_model_catalog_tagged_ids();
    test_model_catalog_pi_file_size_limit();
    test_git_diff_since_rename();
    test_default_task_max_calls();
    test_git_diff_since_rename_in_dir();
    test_run_cmd_timeout_kills_process_group();

    std::cout << (g_failures == 0 ? "PASS" : "FAIL") << "  "
              << g_checks << " checks, " << g_failures << " failures\n";
    return g_failures == 0 ? 0 : 1;
}
