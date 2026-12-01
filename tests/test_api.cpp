#include <chrono>
#include <functional>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <vector>

#include "api_auth.hpp"
#include "api_v1.hpp"
#include "cli.hpp"
#include "http.hpp"
#include "json.hpp"
#include "llm_client.hpp"
#include "harness.hpp"
#include "model_check.hpp"
#include "pi_invoker.hpp"
#include "task_runner.hpp"
#include "task_store.hpp"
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

struct MockTransport : HttpTransport {
    struct Reply {
        int status = 200;
        std::string body;
    };
    std::vector<Reply> queue;
    bool unreachable = false;
    bool chat_unreachable = false;
    int calls = 0;
    std::string last_method;
    std::string last_path;
    std::string last_body;
    std::vector<std::string> stream_parts;
    int stream_gap_ms = 0;

    std::optional<UpstreamResponse> request(
        const std::string& host, int port, const std::string& method,
        const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& headers,
        const std::string& body) override {
        (void)host;
        (void)port;
        (void)headers;
        last_body = body;
        ++calls;
        last_method = method;
        last_path = path;
        if (unreachable || (chat_unreachable && path.find("chat") != std::string::npos))
            return std::nullopt;
        if (queue.empty()) {
            if (path.find("/models") != std::string::npos)
                return UpstreamResponse{200, "{\"data\":[{\"id\":\"Qwen3.8-27B\"}]}"};
            return UpstreamResponse{200,
                "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"ok\"}}]}"};
        }
        Reply r = queue.front();
        queue.erase(queue.begin());
        return UpstreamResponse{r.status, r.body};
    }

    std::optional<UpstreamResponse> request_stream(
        const std::string& host, int port, const std::string& method,
        const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& headers,
        const std::string& body,
        const std::function<void(const char*, std::size_t)>& on_chunk) override {
        if (stream_parts.empty())
            return HttpTransport::request_stream(host, port, method, path, headers, body, on_chunk);
        last_body = body;
        ++calls;
        last_method = method;
        last_path = path;
        if (unreachable || (chat_unreachable && path.find("chat") != std::string::npos))
            return std::nullopt;
        UpstreamResponse r;
        r.status = 200;
        for (std::size_t i = 0; i < stream_parts.size(); ++i) {
            if (i && stream_gap_ms > 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(stream_gap_ms));
            if (on_chunk && !stream_parts[i].empty())
                on_chunk(stream_parts[i].data(), stream_parts[i].size());
            r.body += stream_parts[i];
        }
        return r;
    }
};

static std::string tmpdir() {
    auto p = std::filesystem::temp_directory_path() / ("lac-test-" + std::to_string(::getpid()) + "-" +
                                                       std::to_string(TaskStore::now_ms()));
    std::filesystem::create_directories(p);
    return p.string();
}

static void unset_model_env() {
    unsetenv("LAC_MODEL");
    unsetenv("LAC_MODEL_ALLOWLIST");
    unsetenv("LAC_CONTEXT_LEN");
    unsetenv("LAC_COMPACT_AT");
}

static void test_model_check() {
    unset_model_env();
    CHECK(is_qwen_3_8_or_newer("Qwen3.8-27B"));
    CHECK(is_qwen_3_8_or_newer("Qwen/Qwen3.8-27B-Instruct"));
    CHECK(is_qwen_3_8_or_newer("qwen-3.8"));
    CHECK(is_qwen_3_8_or_newer("Qwen4-32B"));
    CHECK(is_qwen_3_8_or_newer("/mnt/fast/HyperQwen/models/Swift-1.5-Qwen3.8-27B-Uncensored-W4A16-AutoRound"));
    CHECK(!is_qwen_3_8_or_newer("Qwen2.5-32B"));
    CHECK(!is_qwen_3_8_or_newer("Qwen3-8B"));
    CHECK(!is_qwen_3_8_or_newer("Qwen3.5-27B"));
    CHECK(!is_qwen_3_8_or_newer("llama-3"));
    CHECK(!is_qwen_3_8_or_newer("hyperqwen"));

    Json body = Json::parse("{\"data\":[{\"id\":\"Qwen2.5\"},{\"id\":\"Qwen3.8-27B\"}]}");
    auto ids = parse_models_list(body);
    CHECK_EQ(pick_model(ids, ""), std::string("Qwen3.8-27B"));
    CHECK_EQ(pick_model(ids, "Qwen3.8-27B"), std::string("Qwen3.8-27B"));
    bool threw = false;
    try {
        pick_model(ids, "Qwen2.5");
    } catch (const LlmError&) {
        threw = true;
    }
    CHECK(threw);
    threw = false;
    try {
        pick_model({"Qwen2.5-7B"}, "");
    } catch (const LlmError& e) {
        threw = true;
        CHECK(std::string(e.what()).find("Qwen 3.8") != std::string::npos);
    }
    CHECK(threw);

    const char* live = "{\"data\":["
        "{\"id\":\"swift-1.5-uncensored\",\"object\":\"model\",\"owned_by\":\"vllm\","
        "\"root\":\"/mnt/fast/HyperQwen/models/Swift-1.5-Qwen3.8-27B-Uncensored-W4A16-AutoRound\","
        "\"max_model_len\":98304},"
        "{\"id\":\"hyperqwen\",\"object\":\"model\",\"owned_by\":\"vllm\","
        "\"root\":\"/mnt/fast/HyperQwen/models/Swift-1.5-Qwen3.8-27B-Uncensored-W4A16-AutoRound\","
        "\"max_model_len\":98304}"
        "]}";
    auto recs = parse_model_records(Json::parse(live));
    CHECK_EQ(recs.size(), static_cast<std::size_t>(2));
    CHECK(model_is_qwen_3_8_or_newer(recs[0]));
    CHECK(model_is_qwen_3_8_or_newer(recs[1]));
    CHECK_EQ(recs[1].max_model_len, 98304LL);
    auto picked = pick_resolved_model(recs, "");
    CHECK_EQ(picked.id, std::string("hyperqwen"));
    CHECK_EQ(picked.max_model_len, 60000LL);
    setenv("LAC_CONTEXT_LEN", "98304", 1);
    CHECK_EQ(pick_resolved_model(recs, "").max_model_len, 98304LL);
    unsetenv("LAC_CONTEXT_LEN");
    CHECK_EQ(pick_resolved_model(recs, "hyperqwen").id, std::string("hyperqwen"));
    CHECK_EQ(pick_resolved_model(recs, "swift-1.5-uncensored").id, std::string("swift-1.5-uncensored"));

    Json alias_only = Json::parse("{\"data\":[{\"id\":\"hyperqwen\",\"owned_by\":\"vllm\"}]}");
    auto alias_recs = parse_model_records(alias_only);
    CHECK(!model_is_qwen_3_8_or_newer(alias_recs[0]));
    CHECK(is_model_allowlisted("hyperqwen"));
    CHECK_EQ(pick_resolved_model(alias_recs, "").id, std::string("hyperqwen"));
    CHECK_EQ(pick_resolved_model(alias_recs, "hyperqwen").id, std::string("hyperqwen"));

    Json meta_only = Json::parse(
        "{\"data\":[{\"id\":\"swift-1.5-uncensored\",\"root\":\"Swift-1.5-Qwen3.8-27B\",\"max_model_len\":60000}]}");
    auto meta_recs = parse_model_records(meta_only);
    CHECK(model_is_qwen_3_8_or_newer(meta_recs[0]));
    auto meta_picked = pick_resolved_model(meta_recs, "");
    CHECK_EQ(meta_picked.id, std::string("swift-1.5-uncensored"));
    CHECK_EQ(meta_picked.max_model_len, 60000LL);

    setenv("LAC_MODEL_ALLOWLIST", "custom-alias", 1);
    Json custom = Json::parse("{\"data\":[{\"id\":\"custom-alias\",\"owned_by\":\"local\"}]}");
    CHECK_EQ(pick_resolved_model(parse_model_records(custom), "").id, std::string("custom-alias"));
    CHECK_EQ(pick_resolved_model(parse_model_records(custom), "custom-alias").id, std::string("custom-alias"));
    unsetenv("LAC_MODEL_ALLOWLIST");

    setenv("LAC_MODEL", "custom-alias", 1);
    CHECK_EQ(pick_resolved_model(parse_model_records(custom), "").id, std::string("custom-alias"));
    unsetenv("LAC_MODEL");

    threw = false;
    try {
        pick_resolved_model(parse_model_records(Json::parse("{\"data\":[{\"id\":\"llama-3\"}]}")), "");
    } catch (const LlmError&) {
        threw = true;
    }
    CHECK(threw);

    CHECK_EQ(default_context_tokens(0), 60000LL);
    CHECK_EQ(default_context_tokens(98304), 60000LL);
    CHECK_EQ(compact_threshold(60000, 0, 4096), 60000LL * 70 / 100 - 4096);
    CHECK_EQ(compact_threshold(98304, 0, 4096), 98304LL * 70 / 100 - 4096);
    setenv("LAC_CONTEXT_LEN", "98304", 1);
    CHECK_EQ(default_context_tokens(0), 98304LL);
    unsetenv("LAC_CONTEXT_LEN");
    setenv("LAC_CONTEXT_LEN", "60000", 1);
    CHECK_EQ(default_context_tokens(98304), 60000LL);
    unsetenv("LAC_CONTEXT_LEN");
    setenv("LAC_COMPACT_AT", "128", 1);
    CHECK_EQ(compact_threshold(60000, 0, 4096), 128LL);
    unsetenv("LAC_COMPACT_AT");
}

static void test_model_unreachable() {
    auto m = std::make_shared<MockTransport>();
    m->unreachable = true;
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    bool threw = false;
    try {
        resolve_model(*m, o);
    } catch (const LlmError& e) {
        threw = true;
        CHECK(std::string(e.what()).find("unreachable") != std::string::npos);
    }
    CHECK(threw);
    CHECK_EQ(m->last_method, std::string("GET"));
    CHECK(m->last_path.find("/models") != std::string::npos);
}

static void test_cli_parse() {
    Cli cli;
    auto st = parse_cli({"task", "submit", "--prompt-file", "p.txt", "--llm-url", "http://127.0.0.1:9/v1"}, cli);
    CHECK(st.ok);
    CHECK(cli.mode == Cli::Mode::Task);
    CHECK(cli.task == Cli::TaskCmd::Submit);
    CHECK_EQ(cli.prompt_file, std::string("p.txt"));
    CHECK_EQ(cli.llm_url, std::string("http://127.0.0.1:9/v1"));

    Cli serve;
    st = parse_cli({"serve"}, serve);
    CHECK(st.ok);
    CHECK(serve.mode == Cli::Mode::Serve);
    CHECK_EQ(serve.bind, std::string("127.0.0.1"));
    CHECK_EQ(serve.port, kApiDefaultPort);
    CHECK(!serve.bind_ignored);

    Cli ignored;
    st = parse_cli({"serve", "--bind", "0.0.0.0"}, ignored);
    CHECK(st.ok);
    CHECK_EQ(ignored.bind, std::string("127.0.0.1"));
    CHECK(ignored.bind_ignored);

    Cli loopbind;
    st = parse_cli({"serve", "--bind", "127.0.0.1"}, loopbind);
    CHECK(st.ok);
    CHECK_EQ(loopbind.bind, std::string("127.0.0.1"));
    CHECK(!loopbind.bind_ignored);

    Cli v6;
    st = parse_cli({"serve", "--bind", "::1"}, v6);
    CHECK(st.ok);
    CHECK_EQ(v6.bind, std::string("::1"));
    CHECK(!v6.bind_ignored);

    Cli bad;
    st = parse_cli({"task"}, bad);
    CHECK(!st.ok);

    Cli id;
    st = parse_cli({"task", "status", "tabc12345678"}, id);
    CHECK(st.ok);
    CHECK_EQ(id.task_id, std::string("tabc12345678"));
}

static void test_task_store() {
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("Hello", "do the thing", "", false);
    CHECK(TaskStore::valid_id(item.id));
    CHECK_EQ(item.state, std::string("queued"));
    CHECK_EQ(item.title, std::string("Hello"));
    auto loaded = store.load(item.id);
    CHECK(loaded.has_value());
    CHECK_EQ(loaded->prompt, std::string("do the thing"));

    Json ev = Json::object();
    ev.set("text", "hi");
    auto rec = store.append_event(item.id, "agent.message", ev);
    CHECK(rec.seq >= 1);
    auto page = store.events(item.id, 0, 10);
    CHECK(page.events.size() >= 2);
    CHECK_EQ(page.events[0].type, std::string("task.created"));

    auto listed = store.list(10, "");
    CHECK(listed.tasks.size() >= 1);

    Json pub = store.public_json(*loaded);
    CHECK(pub.at("id").as_string() == item.id);
    CHECK(pub.at("usage").is_object());

    std::string huge(kEventPayloadMax + 50, 'x');
    Json big = Json::object();
    big.set("text", huge);
    auto ev2 = store.append_event(item.id, "agent.message", big);
    CHECK(ev2.truncated);

    auto with_ctx = store.create("work", "do it", "", false, "/tmp/work", "demo-project");
    auto loaded2 = store.load(with_ctx.id);
    CHECK(loaded2.has_value());
    CHECK_EQ(loaded2->cwd, std::string("/tmp/work"));
    CHECK_EQ(loaded2->project, std::string("demo-project"));
    Json pub2 = store.public_json(*loaded2);
    CHECK_EQ(pub2.at("cwd").as_string(), std::string("/tmp/work"));
    CHECK_EQ(pub2.at("project").as_string(), std::string("demo-project"));

    std::filesystem::remove_all(dir);
}

static void test_idempotency() {
    std::string dir = tmpdir();
    TaskStore store(dir);
    std::string existing;
    auto a = store.check_idempotency("k1", "{\"prompt\":\"a\"}", existing);
    CHECK(a == TaskStore::Idempotency::Created);
    auto item = store.create("t", "a", "", false);
    store.remember_idempotency("k1", "{\"prompt\":\"a\"}", item.id);
    auto b = store.check_idempotency("k1", "{\"prompt\":\"a\"}", existing);
    CHECK(b == TaskStore::Idempotency::Replay);
    CHECK_EQ(existing, item.id);
    auto c = store.check_idempotency("k1", "{\"prompt\":\"b\"}", existing);
    CHECK(c == TaskStore::Idempotency::Conflict);
    std::filesystem::remove_all(dir);
}

static void test_approval() {
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("t", "p", "", true);
    item.state = "waiting_approval";
    item.approval_id = TaskStore::new_id('a');
    store.save(item);
    std::string code;
    CHECK(!store.apply_approval(item.id, "a_not_real_idxx", true, code));
    CHECK_EQ(code, std::string("stale_approval"));
    CHECK(store.apply_approval(item.id, item.approval_id, true, code));
    auto fresh = store.load(item.id);
    CHECK_EQ(fresh->approval_decision, std::string("approve"));
    std::filesystem::remove_all(dir);
}

static void test_auth_and_errors() {
    std::string dir = tmpdir();
    std::string tokpath = dir + "/api-token";
    std::string tok = load_or_create_api_token(tokpath);
    CHECK(tok.size() >= 16);
    std::string tok2 = load_or_create_api_token(tokpath);
    CHECK_EQ(tok, tok2);

    auto store = std::make_shared<TaskStore>(dir);
    auto mt = std::make_shared<MockTransport>();
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    auto llm = std::make_shared<LlmClient>(o, mt);
    auto agent = std::make_shared<Agent>(llm);
    WebOptions wopts;
    wopts.bind = "127.0.0.1";
    wopts.port = 0;
    WebServer server(wopts, agent);
    ApiContext ctx;
    ctx.store = store;
    ctx.agent = agent;
    ctx.token = tok;
    ctx.token_path = tokpath;
    ctx.llm_url = o.base_url;
    ctx.llm_opts = o;
    ctx.transport = mt;
    server.set_api_context(ctx);

    HttpRequest req;
    req.method = "GET";
    req.path = "/api/v1/health";
    auto r = server.handle(req, true);
    CHECK_EQ(r.status, 401);
    Json err = Json::parse(r.body);
    CHECK_EQ(err.at("code").as_string(), std::string("unauthorized"));
    CHECK(err.contains("error"));

    req.headers.push_back({"authorization", "Bearer " + tok});
    r = server.handle(req, true);
    CHECK_EQ(r.status, 200);
    Json health = Json::parse(r.body);
    CHECK_EQ(health.at("api").as_string(), std::string("v1"));
    CHECK_EQ(health.at("model").as_string(), std::string("Qwen3.8-27B"));
    CHECK(health.at("hyperqwen").at("ok").as_bool());

    r = server.handle(req, false);
    CHECK_EQ(r.status, 403);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("forbidden"));

    HttpRequest create;
    create.method = "POST";
    create.path = "/api/v1/tasks";
    create.headers.push_back({"authorization", "Bearer " + tok});
    create.body = "{\"prompt\":\"hello world\"}";
    r = server.handle(create, true);
    CHECK_EQ(r.status, 201);
    Json created = Json::parse(r.body);
    CHECK(TaskStore::valid_id(created.at("id").as_string()));
    CHECK_EQ(created.at("state").as_string(), std::string("queued"));

    HttpRequest over;
    over.method = "POST";
    over.path = "/api/v1/tasks";
    over.headers.push_back({"authorization", "Bearer " + tok});
    over.body = std::string("{\"title\":\"") + std::string(kTitleMax + 1, 'x') + "\",\"prompt\":\"p\"}";
    r = server.handle(over, true);
    CHECK_EQ(r.status, 413);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("payload_too_large"));

    HttpRequest empty;
    empty.method = "POST";
    empty.path = "/api/v1/tasks";
    empty.headers.push_back({"authorization", "Bearer " + tok});
    empty.body = "{}";
    r = server.handle(empty, true);
    CHECK_EQ(r.status, 422);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("invalid_request"));

    create.headers.push_back({"idempotency-key", "abc-1"});
    r = server.handle(create, true);
    CHECK(r.status == 201 || r.status == 200);
    Json first = Json::parse(r.body);
    auto r2 = server.handle(create, true);
    CHECK_EQ(r2.status, 200);
    CHECK_EQ(Json::parse(r2.body).at("id").as_string(), first.at("id").as_string());
    HttpRequest other = create;
    other.body = "{\"prompt\":\"different\"}";
    auto r3 = server.handle(other, true);
    CHECK_EQ(r3.status, 409);
    CHECK_EQ(Json::parse(r3.body).at("code").as_string(), std::string("idempotency_conflict"));

    std::string tid = created.at("id").as_string();
    HttpRequest ev;
    ev.method = "GET";
    ev.path = "/api/v1/tasks/" + tid + "/events";
    ev.query = "since=0&limit=10";
    ev.headers.push_back({"authorization", "Bearer " + tok});
    r = server.handle(ev, true);
    CHECK_EQ(r.status, 200);
    CHECK(Json::parse(r.body).at("events").is_array());

    HttpRequest st;
    st.method = "GET";
    st.path = "/api/v1/state";
    st.headers.push_back({"authorization", "Bearer " + tok});
    r = server.handle(st, true);
    CHECK_EQ(r.status, 200);
    CHECK_EQ(Json::parse(r.body).at("agent").as_string(), std::string("Head of Staff"));

    std::filesystem::remove_all(dir);
}


static void test_review_fail_open() {
    CHECK(ipv4_bind_is_loopback("127.0.0.1"));
    CHECK(ipv4_bind_is_loopback("127.1.2.3"));
    CHECK(!ipv4_bind_is_loopback("0.0.0.0"));
    CHECK(!ipv4_bind_is_loopback("10.0.0.1"));
    CHECK(!ipv4_bind_is_loopback("not-an-ip"));
    CHECK(!ipv4_bind_is_loopback("localhost"));

    sockaddr_in loop{};
    loop.sin_family = AF_INET;
    ::inet_pton(AF_INET, "127.0.0.1", &loop.sin_addr);
    CHECK(peer_name_is_loopback(0, loop));
    CHECK(!peer_name_is_loopback(-1, loop));
    sockaddr_in remote{};
    remote.sin_family = AF_INET;
    ::inet_pton(AF_INET, "10.0.0.1", &remote.sin_addr);
    CHECK(!peer_name_is_loopback(0, remote));

    auto agent = std::make_shared<Agent>(std::make_shared<LlmClient>(LlmClient::Options{}, std::make_shared<MockTransport>()));
    WebOptions bad;
    bad.bind = "not-an-ip";
    bad.port = 18191;
    WebServer refused(bad, agent);
    CHECK(!refused.start());
    CHECK(!refused.running());

    std::string dir = tmpdir();
    std::string tokpath = dir + "/api-token";
    std::string tok = load_or_create_api_token(tokpath);
    struct stat st {};
    CHECK(::stat(tokpath.c_str(), &st) == 0);
    CHECK_EQ(st.st_mode & 0777, static_cast<mode_t>(0600));

    ::chmod(tokpath.c_str(), 0644);
    bool loose = false;
    try {
        load_or_create_api_token(tokpath);
    } catch (const std::exception&) {
        loose = true;
    }
    CHECK(loose);
    ::chmod(tokpath.c_str(), 0600);

    auto store = std::make_shared<TaskStore>(dir);
    auto mt = std::make_shared<MockTransport>();
    LlmClient::Options o;
    auto llm = std::make_shared<LlmClient>(o, mt);
    auto ag = std::make_shared<Agent>(llm);
    WebOptions lan;
    lan.bind = "0.0.0.0";
    lan.port = 0;
    WebServer lan_server(lan, ag);
    ApiContext ctx;
    ctx.store = store;
    ctx.agent = ag;
    ctx.token = tok;
    ctx.token_path = tokpath;
    ctx.llm_opts = o;
    ctx.transport = mt;
    lan_server.set_api_context(ctx);
    HttpRequest req;
    req.method = "GET";
    req.path = "/api/v1/health";
    req.headers.push_back({"authorization", "Bearer " + tok});
    auto r = lan_server.handle(req, true);
    CHECK_EQ(r.status, 403);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("forbidden"));

    WebOptions loc;
    loc.bind = "127.0.0.1";
    loc.port = 0;
    WebServer loc_server(loc, ag);
    loc_server.set_api_context(ctx);
    r = loc_server.handle(req, true);
    CHECK_EQ(r.status, 200);

    std::string rotated(64, 'a');
    {
        int fd = ::open(tokpath.c_str(), O_WRONLY | O_TRUNC);
        CHECK(fd >= 0);
        ::fchmod(fd, 0600);
        ::write(fd, rotated.data(), rotated.size());
        ::close(fd);
    }
    r = loc_server.handle(req, true);
    CHECK_EQ(r.status, 401);
    HttpRequest req2 = req;
    req2.headers.clear();
    req2.headers.push_back({"authorization", "Bearer " + rotated});
    r = loc_server.handle(req2, true);
    CHECK_EQ(r.status, 200);

    ::chmod(tokpath.c_str(), 0644);
    r = loc_server.handle(req2, true);
    CHECK_EQ(r.status, 500);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("token_unreadable"));
    ::chmod(tokpath.c_str(), 0600);

    HttpResponse err;
    long long since = 0;
    HttpRequest sse;
    sse.method = "GET";
    sse.path = "/api/v1/events";
    sse.headers.push_back({"last-event-id", "abc"});
    CHECK(!parse_event_cursor(sse, since, err));
    CHECK_EQ(err.status, 400);
    sse.headers.clear();
    sse.headers.push_back({"last-event-id", "-1"});
    CHECK(!parse_event_cursor(sse, since, err));
    CHECK_EQ(err.status, 400);
    sse.headers.clear();
    sse.headers.push_back({"last-event-id", "7"});
    CHECK(parse_event_cursor(sse, since, err));
    CHECK_EQ(since, 7LL);

    std::string logp = dir + "/worker.log";
    int lfd = open_worker_log(logp);
    CHECK(lfd >= 0);
    ::close(lfd);
    CHECK(::stat(logp.c_str(), &st) == 0);
    CHECK_EQ(st.st_mode & 0777, static_cast<mode_t>(0600));

    std::filesystem::remove_all(dir);
}

static void test_worker_unreachable() {
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("t", "hello", "", false);
    auto mt = std::make_shared<MockTransport>();
    mt->unreachable = true;
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    int rc = run_task_worker(store, item.id, o, mt);
    CHECK(rc != 0);
    auto done = store.load(item.id);
    CHECK(done.has_value());
    CHECK_EQ(done->state, std::string("failed"));
    CHECK(done->error.find("unreachable") != std::string::npos);
    std::filesystem::remove_all(dir);
}

static void test_harness_plan_pi_and_resume() {
    unset_model_env();
    setenv("LAC_COMPACT_AT", "16", 1);
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("cutil", "Write a tiny C program", "", false, dir + "/work", "scratch");
    std::filesystem::create_directories(dir + "/work");
    int pi_calls = 0;
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        ++pi_calls;
        std::filesystem::create_directories(o.cwd);
        std::ofstream(o.cwd + "/hello.c") << "int main(void){return 0;}\n";
        PiRunResult r;
        r.ok = true;
        r.settled = true;
        r.exit_code = 0;
        r.text = "wrote hello.c and it compiles";
        r.session_dir = o.session_dir.empty() ? (dir + "/sess") : o.session_dir;
        return r;
    });
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200, R"JSON({"choices":[{"message":{"role":"assistant","content":"{\"summary\":\"plan\",\"plan\":[{\"id\":\"research\",\"role\":\"research\",\"prompt\":\"outline it\"},{\"id\":\"code\",\"role\":\"code\",\"prompt\":\"write hello.c\"}]}"}}]})JSON"});
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    int rc = run_task_worker(store, item.id, o, mt);
    CHECK_EQ(rc, 0);
    auto done = store.load(item.id);
    CHECK(done.has_value());
    CHECK_EQ(done->state, std::string("done"));
    CHECK(pi_calls >= 1);
    CHECK(done->checkpoint.has_value());
    CHECK(done->checkpoint->seq >= 1);
    auto evs = store.events(item.id, 0, 100);
    int spawned = 0, cps = 0, comps = 0, pi_done = 0;
    for (const auto& e : evs.events) {
        if (e.type == "agent.spawned") ++spawned;
        if (e.type == "checkpoint") ++cps;
        if (e.type == "compaction") ++comps;
        if (e.type == "pi.done") ++pi_done;
    }
    CHECK(spawned >= 2);
    CHECK(cps >= 1);
    CHECK(pi_done >= 1);
    CHECK(comps >= 1);

    auto item2 = store.create("resume", "continue the utility", "", false, dir + "/work2", "scratch");
    std::filesystem::create_directories(dir + "/work2");
    Json hs = Json::object();
    Json arr = Json::array();
    Json a = Json::object();
    a.set("id", "research");
    a.set("role", "research");
    a.set("prompt", "outline");
    arr.push_back(std::move(a));
    Json b = Json::object();
    b.set("id", "code");
    b.set("role", "code");
    b.set("prompt", "write it");
    arr.push_back(std::move(b));
    hs.set("plan", std::move(arr));
    hs.set("next", 1);
    hs.set("pi_session", dir + "/sess2");
    hs.set("notes", "research done");
    hs.set("planned", true);
    hs.set("synthesized", false);
    std::filesystem::create_directories(store.task_dir(item2.id));
    std::ofstream(store.task_dir(item2.id) + "/harness.json") << hs.dump(2);
    item2.state = "running";
    item2.pid = 1;
    store.save(item2);
    auto mt2 = std::make_shared<MockTransport>();
    int pi_calls2 = 0;
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        ++pi_calls2;
        PiRunResult r;
        r.ok = true;
        r.settled = true;
        r.exit_code = 0;
        r.text = "resumed pi work";
        r.session_dir = o.session_dir;
        return r;
    });
    int rc2 = run_task_worker(store, item2.id, o, mt2);
    CHECK_EQ(rc2, 0);
    auto done2 = store.load(item2.id);
    CHECK(done2.has_value());
    CHECK_EQ(done2->state, std::string("done"));
    CHECK(pi_calls2 >= 1);
    auto evs2 = store.events(item2.id, 0, 100);
    bool resumed = false;
    for (const auto& e : evs2.events)
        if (e.type == "task.resumed" || (e.type == "pi.done")) resumed = true;
    CHECK(resumed);
    clear_pi_runner_for_test();
    unsetenv("LAC_COMPACT_AT");
    std::filesystem::remove_all(dir);
}

static void test_worker_happy_and_approval() {
    unset_model_env();
    set_pi_runner_for_test([](const PiRunOptions& o) {
        PiRunResult r;
        r.ok = true;
        r.settled = true;
        r.exit_code = 0;
        r.text = "ok";
        r.session_dir = o.session_dir;
        return r;
    });
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("t", "hello", "", true);
    auto mt = std::make_shared<MockTransport>();
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    std::thread th([&] { run_task_worker(store, item.id, o, mt); });
    std::string aid;
    for (int i = 0; i < 100 && aid.empty(); ++i) {
        auto cur = store.load(item.id);
        if (cur && cur->state == "waiting_approval") aid = cur->approval_id;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(!aid.empty());
    std::string code;
    CHECK(store.apply_approval(item.id, aid, true, code));
    th.join();
    auto done = store.load(item.id);
    CHECK(done.has_value());
    CHECK_EQ(done->state, std::string("done"));
    CHECK_EQ(done->result, std::string("ok"));
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}


static void test_llm_usage() {
    LlmUsage u;
    u.prompt_tokens = 100;
    u.completion_tokens = 30;
    u.ttft_ms = 2000;
    u.duration_ms = 5000;
    apply_usage_rates(u);
    CHECK(u.prompt_tok_s.has_value());
    CHECK(u.gen_tok_s.has_value());
    CHECK(*u.prompt_tok_s > 49.9 && *u.prompt_tok_s < 50.1);
    CHECK(*u.gen_tok_s > 9.9 && *u.gen_tok_s < 10.1);
    u.ttft_ms = 0;
    apply_usage_rates(u);
    CHECK(!u.prompt_tok_s);
    u.ttft_ms = 2000;
    u.duration_ms = 2000;
    apply_usage_rates(u);
    CHECK(!u.gen_tok_s);
    u.ttft_ms.reset();
    u.duration_ms = 10;
    apply_usage_rates(u);
    CHECK(!u.prompt_tok_s);
    CHECK(!u.gen_tok_s);

    auto mt = std::make_shared<MockTransport>();
    mt->stream_gap_ms = 25;
    mt->stream_parts = {
        "data: {\"choices\":[{\"delta\":{\"content\":\"Hi\"}}]}\n\n",
        "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
        "data: {\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":30,\"total_tokens\":130},\"choices\":[]}\n\n"
        "data: [DONE]\n\n",
    };
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    o.model = "hyperqwen";
    LlmClient llm(o, mt);
    LlmChatResult got = llm.chat_detailed({{"user", "hello"}});
    CHECK_EQ(got.content, std::string("Hi"));
    CHECK(mt->last_body.find("\"stream\":true") != std::string::npos ||
          mt->last_body.find("\"stream\": true") != std::string::npos);
    Json sent = Json::parse(mt->last_body);
    CHECK(sent.at("stream").as_bool());
    CHECK(sent.at("stream_options").at("include_usage").as_bool());
    CHECK(got.usage.prompt_tokens.has_value() && *got.usage.prompt_tokens == 100);
    CHECK(got.usage.completion_tokens.has_value() && *got.usage.completion_tokens == 30);
    CHECK(got.usage.total_tokens.has_value() && *got.usage.total_tokens == 130);
    CHECK(got.usage.ttft_ms.has_value());
    CHECK(got.usage.duration_ms.has_value());
    CHECK(*got.usage.duration_ms >= *got.usage.ttft_ms);
    CHECK(got.usage.finish_reason.has_value() && *got.usage.finish_reason == "stop");
    CHECK(!got.usage.error_code);
    if (got.usage.ttft_ms && *got.usage.ttft_ms > 0)
        CHECK(got.usage.prompt_tok_s.has_value());
    if (got.usage.ttft_ms && got.usage.duration_ms && *got.usage.duration_ms > *got.usage.ttft_ms)
        CHECK(got.usage.gen_tok_s.has_value());

    auto mt2 = std::make_shared<MockTransport>();
    mt2->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"ok\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":5}}"});
    LlmClient llm2(o, mt2);
    LlmChatResult plain = llm2.chat_detailed({{"user", "hello"}});
    CHECK_EQ(plain.content, std::string("ok"));
    CHECK(!plain.usage.ttft_ms);
    CHECK(!plain.usage.prompt_tok_s);
    CHECK(!plain.usage.gen_tok_s);
    CHECK(plain.usage.prompt_tokens.has_value() && *plain.usage.prompt_tokens == 10);
    CHECK(plain.usage.completion_tokens.has_value() && *plain.usage.completion_tokens == 5);
    CHECK(!plain.usage.total_tokens);
    CHECK(!plain.usage.error_code);
    CHECK(plain.usage.total_tokens != std::optional<long long>(15));

    unset_model_env();
    set_pi_runner_for_test([](const PiRunOptions& o) {
        PiRunResult r;
        r.ok = true;
        r.settled = true;
        r.exit_code = 0;
        r.text = "wrote hello.c";
        r.session_dir = o.session_dir;
        return r;
    });
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("t", "hello", "", false);
    auto mt3 = std::make_shared<MockTransport>();
    mt3->queue.push_back({200, "{\"data\":[{\"id\":\"Qwen3.8-27B\"}]}"});
    mt3->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"{\\\"summary\\\":\\\"plan\\\",\\\"plan\\\":[{\\\"id\\\":\\\"research\\\",\\\"role\\\":\\\"research\\\",\\\"prompt\\\":\\\"outline it\\\"},{\\\"id\\\":\\\"code\\\",\\\"role\\\":\\\"code\\\",\\\"prompt\\\":\\\"write hello.c\\\"}]}\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":12,\"completion_tokens\":4,\"total_tokens\":16}}"});
    mt3->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"outline\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":8,\"completion_tokens\":2,\"total_tokens\":10}}"});
    mt3->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"done\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":20,\"completion_tokens\":5,\"total_tokens\":25}}"});
    LlmClient::Options wo;
    wo.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, wo, mt3), 0);
    auto done = store.load(item.id);
    CHECK(done.has_value());
    CHECK_EQ(done->state, std::string("done"));
    CHECK(done->usage_totals.calls >= 3);
    CHECK(done->usage_last.has_value());
    CHECK(done->usage_last->error_code == std::nullopt);
    Json pub = store.public_json(*done);
    CHECK(pub.at("usage").at("totals").at("calls").as_int() == 3);
    CHECK(pub.at("usage").at("totals").at("prompt_tokens").as_int() == 40);
    CHECK(pub.at("usage").at("totals").at("completion_tokens").as_int() == 11);
    CHECK(pub.at("usage").at("totals").at("total_tokens").as_int() == 51);
    CHECK(pub.at("usage").at("last").is_object());
    CHECK(pub.at("usage").at("by_subagent").at("hos").is_object());
    CHECK(pub.at("usage").at("by_subagent").at("hos").at("calls").as_int() == 2);
    CHECK(pub.at("usage").at("by_subagent").at("hos").at("total_tokens").as_int() == 41);
    CHECK(pub.at("usage").at("by_subagent").at("research").at("calls").as_int() == 1);
    CHECK(pub.at("usage").at("by_subagent").at("research").at("total_tokens").as_int() == 10);
    auto evs = store.events(item.id, 0, 100);
    int usage_n = 0;
    int hos_n = 0;
    int research_n = 0;
    for (const auto& e : evs.events) {
        if (e.type != "llm.usage") continue;
        ++usage_n;
        CHECK(e.data.contains("seq"));
        CHECK(e.data.contains("ts"));
        CHECK_EQ(e.data.at("task_id").as_string(), item.id);
        const std::string sid = e.data.at("subagent_id").as_string();
        CHECK(sid == "hos" || sid == "research");
        if (sid == "hos") ++hos_n;
        if (sid == "research") ++research_n;
        CHECK(e.data.at("error_code").is_null());
        CHECK(!e.data.contains("prompt"));
        CHECK(!e.data.contains("content"));
        CHECK(!e.data.contains("text"));
        CHECK(!e.data.contains("messages"));
        CHECK(!e.data.contains("api_key"));
        Json env = store.event_json(e);
        CHECK_EQ(env.at("type").as_string(), std::string("llm.usage"));
        CHECK_EQ(env.at("data").at("seq").as_int(), e.seq);
    }
    CHECK(usage_n == 3);
    CHECK(hos_n == 2);
    CHECK(research_n == 1);
    clear_pi_runner_for_test();

    auto itemf = store.create("f", "fail please", "", false);
    auto mt4 = std::make_shared<MockTransport>();
    mt4->chat_unreachable = true;
    int rc = run_task_worker(store, itemf.id, wo, mt4);
    CHECK(rc != 0);
    auto failed = store.load(itemf.id);
    CHECK(failed.has_value());
    CHECK_EQ(failed->state, std::string("failed"));
    auto evf = store.events(itemf.id, 0, 100);
    bool saw_fail_usage = false;
    for (const auto& e : evf.events) {
        if (e.type != "llm.usage") continue;
        saw_fail_usage = true;
        CHECK(e.data.at("error_code").is_string());
        CHECK_EQ(e.data.at("error_code").as_string(), std::string("unreachable"));
        CHECK(!e.data.contains("prompt"));
        CHECK(!e.data.contains("content"));
    }
    CHECK(saw_fail_usage);
    std::filesystem::remove_all(dir);
}

static void test_web_dashboard_auth_since_and_v6() {
    CHECK(bind_is_loopback("127.0.0.1"));
    CHECK(bind_is_loopback("::1"));
    CHECK(!bind_is_loopback("0.0.0.0"));
    CHECK(!bind_is_loopback("::"));

    sockaddr_storage v6{};
    v6.ss_family = AF_INET6;
    auto* p6 = reinterpret_cast<sockaddr_in6*>(&v6);
    p6->sin6_family = AF_INET6;
    ::inet_pton(AF_INET6, "::1", &p6->sin6_addr);
    CHECK(peer_name_is_loopback(0, v6, sizeof(v6)));
    CHECK(!peer_name_is_loopback(-1, v6, sizeof(v6)));

    auto agent = std::make_shared<Agent>(std::make_shared<LlmClient>(LlmClient::Options{}, std::make_shared<MockTransport>()));
    WebOptions lan;
    lan.bind = "0.0.0.0";
    lan.port = 0;
    WebServer lan_server(lan, agent);
    std::string dir = tmpdir();
    std::string tokpath = dir + "/api-token";
    std::string tok = load_or_create_api_token(tokpath);
    auto store = std::make_shared<TaskStore>(dir);
    ApiContext ctx;
    ctx.store = store;
    ctx.agent = agent;
    ctx.token = tok;
    ctx.token_path = tokpath;
    lan_server.set_api_context(ctx);

    HttpRequest st;
    st.method = "GET";
    st.path = "/api/state";
    auto r = lan_server.handle(st, true);
    CHECK_EQ(r.status, 401);
    st.headers.push_back({"authorization", "Bearer " + tok});
    r = lan_server.handle(st, true);
    CHECK_EQ(r.status, 200);

    HttpRequest ev;
    ev.method = "GET";
    ev.path = "/api/events";
    ev.query = "since=abc";
    ev.headers.push_back({"authorization", "Bearer " + tok});
    r = lan_server.handle(ev, true);
    CHECK_EQ(r.status, 400);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("invalid_request"));

    HttpRequest chat;
    chat.method = "POST";
    chat.path = "/api/chat";
    chat.body = "{\"prompt\":\"hi\"}";
    r = lan_server.handle(chat, true);
    CHECK_EQ(r.status, 401);

    WebOptions loc;
    loc.bind = "127.0.0.1";
    loc.port = 0;
    WebServer local(loc, agent);
    local.set_api_context(ctx);
    HttpRequest open;
    open.method = "GET";
    open.path = "/api/state";
    r = local.handle(open, true);
    CHECK_EQ(r.status, 200);

    auto evtask = store->create("ev", "p", "", false);
    HttpRequest bad;
    bad.method = "GET";
    bad.path = "/api/v1/tasks/" + evtask.id + "/events";
    bad.query = "since=nope";
    bad.headers.push_back({"authorization", "Bearer " + tok});
    r = local.handle(bad, true);
    CHECK_EQ(r.status, 400);

    WebOptions v6opt;
    v6opt.bind = "::1";
    v6opt.port = 18291;
    WebServer v6srv(v6opt, agent);
    bool started = v6srv.start();
    if (started) v6srv.stop();
    CHECK(bind_is_loopback("::1"));

    std::filesystem::remove_all(dir);
}

int main() {
    test_model_check();
    test_model_unreachable();
    test_cli_parse();
    test_task_store();
    test_idempotency();
    test_approval();
    test_auth_and_errors();
    test_review_fail_open();
    test_worker_unreachable();
    test_harness_plan_pi_and_resume();
    test_worker_happy_and_approval();
    test_llm_usage();
    test_web_dashboard_auth_since_and_v6();
    std::cout << (g_failures == 0 ? "PASS" : "FAIL") << "  " << g_checks << " checks, " << g_failures
              << " failures\n";
    return g_failures == 0 ? 0 : 1;
}
