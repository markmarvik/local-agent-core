#include <chrono>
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
#include <vector>

#include "api_auth.hpp"
#include "api_v1.hpp"
#include "cli.hpp"
#include "http.hpp"
#include "json.hpp"
#include "llm_client.hpp"
#include "model_check.hpp"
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
    int calls = 0;
    std::string last_method;
    std::string last_path;

    std::optional<UpstreamResponse> request(
        const std::string& host, int port, const std::string& method,
        const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& headers,
        const std::string& body) override {
        (void)host;
        (void)port;
        (void)headers;
        (void)body;
        ++calls;
        last_method = method;
        last_path = path;
        if (unreachable) return std::nullopt;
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
    CHECK_EQ(picked.max_model_len, 98304LL);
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
    CHECK_EQ(default_context_tokens(98304), 98304LL);
    CHECK_EQ(compact_threshold(60000, 0, 4096), 60000LL * 70 / 100 - 4096);
    CHECK_EQ(compact_threshold(98304, 0, 4096), 98304LL * 70 / 100 - 4096);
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

static void test_worker_happy_and_approval() {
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
    test_worker_happy_and_approval();
    std::cout << (g_failures == 0 ? "PASS" : "FAIL") << "  " << g_checks << " checks, " << g_failures
              << " failures\n";
    return g_failures == 0 ? 0 : 1;
}
