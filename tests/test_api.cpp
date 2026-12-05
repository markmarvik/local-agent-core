#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <fcntl.h>
#include <sys/stat.h>
#include <csignal>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <map>
#include <sqlite3.h>
#include <memory>
#include <mutex>
#include <set>
#include <optional>
#include <vector>

#include "api_auth.hpp"
#include "api_v1.hpp"
#include "cli.hpp"
#include "cron.hpp"
#include "git_work.hpp"
#include "run_cmd.hpp"
#include "schedule_store.hpp"
#include "session_store.hpp"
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
    std::vector<std::string> bodies;
    bool unreachable = false;
    bool chat_unreachable = false;
    int calls = 0;
    std::string last_method;
    std::string last_path;
    std::string last_body;
    std::vector<std::pair<std::string, std::string>> last_headers;
    std::vector<std::string> stream_parts;
    int stream_gap_ms = 0;

    std::optional<UpstreamResponse> request(
        const std::string& host, int port, const std::string& method,
        const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& headers,
        const std::string& body) override {
        (void)host;
        (void)port;
        last_headers = headers;
        last_body = body;
        bodies.push_back(body);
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
    unsetenv("LAC_COMPANION_URL");
    unsetenv("LAC_COMPANION_TOKEN");
    unsetenv("LAC_LLM_MAX_TOKENS");
    unsetenv("LAC_TASK_MAX_CALLS");
    unsetenv("LAC_TASK_MAX_PROMPT_TOKENS");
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
    CHECK(is_qwen_3_8_or_newer("qwen4294967298"));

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

    CHECK_EQ(default_context_tokens(0), 163840LL);
    CHECK_EQ(default_context_tokens(98304), 98304LL);
    CHECK_EQ(default_context_tokens(163840), 163840LL);
    CHECK_EQ(compact_threshold(163840, 0, 4096), 163840LL * 70 / 100 - 4096);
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

    Cli port_hi;
    st = parse_cli({"serve", "--port", "65536"}, port_hi);
    CHECK(!st.ok);
    CHECK_EQ(st.error, std::string("invalid --port"));

    Cli port_trunc;
    st = parse_cli({"serve", "--port", "99999"}, port_trunc);
    CHECK(!st.ok);

    Cli port_zero;
    st = parse_cli({"serve", "--port", "0"}, port_zero);
    CHECK(!st.ok);

    Cli port_neg;
    st = parse_cli({"serve", "--port", "-1"}, port_neg);
    CHECK(!st.ok);

    Cli port_junk;
    st = parse_cli({"serve", "--port", "8080x"}, port_junk);
    CHECK(!st.ok);

    Cli port_max;
    st = parse_cli({"serve", "--port", "65535"}, port_max);
    CHECK(st.ok);
    CHECK_EQ(port_max.port, 65535);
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
    CHECK(ev2.data.contains("text"));
    CHECK(static_cast<int>(ev2.data.at("text").as_string().size()) <= kEventPayloadMax);

    Json mixed = Json::object();
    mixed.set("text", "ok");
    mixed.set("blob", std::string(kEventPayloadMax * 4, 'y'));
    auto ev3 = store.append_event(item.id, "agent.message", mixed);
    CHECK(ev3.truncated);
    CHECK(static_cast<int>(ev3.data.dump().size()) <= kEventPayloadMax + 128);

    auto with_ctx = store.create("work", "do it", "", false, "/tmp/work", "demo-project");
    auto loaded2 = store.load(with_ctx.id);
    CHECK(loaded2.has_value());
    CHECK_EQ(loaded2->cwd, std::string("/tmp/work"));
    CHECK_EQ(loaded2->project, std::string("demo-project"));
    Json pub2 = store.public_json(*loaded2);
    CHECK_EQ(pub2.at("cwd").as_string(), std::string("/tmp/work"));
    CHECK_EQ(pub2.at("project").as_string(), std::string("demo-project"));

    std::error_code ec;
    std::filesystem::create_directories(dir + "/tasks/" + item.id + "/.lock", ec);
    bool threw = false;
    try {
        store.save(item);
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(threw);
    auto intact = store.load(item.id);
    CHECK(intact.has_value());
    CHECK_EQ(intact->state, std::string("queued"));

    std::filesystem::remove_all(dir);
}

static void test_write_transcript_missing_task_dir() {
    std::string dir = tmpdir();
    TaskStore store(dir);
    bool threw = false;
    try {
        store.write_transcript("t_unknown_task9", Json::object());
    } catch (const std::exception&) {
        threw = true;
    }
    CHECK(!threw);
    std::error_code ec;
    CHECK(!std::filesystem::exists(dir + "/tasks/t_unknown_task9/transcript.json", ec));

    auto item = store.create("t", "p", "", false);
    Json ts = Json::object();
    ts.set("mode", "direct");
    store.write_transcript(item.id, ts);
    CHECK(std::filesystem::exists(dir + "/tasks/" + item.id + "/transcript.json", ec));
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

static void test_sse_event_type_sanitized() {
    std::string dir = tmpdir();
    {
        std::ofstream out(dir + "/events.jsonl");
        out << "{\"seq\":1,\"ts_ms\":1,\"type\":\"task.done\\nid: 999\\nevent: forged\",\"task_id\":\"t1\",\"data\":{}}\n";
    }
    auto store = std::make_shared<TaskStore>(dir);
    ApiContext ctx;
    ctx.store = store;
    ctx.token = "0123456789abcdef";
    int sp[2];
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, sp) == 0);
    HttpRequest req;
    req.method = "GET";
    req.path = "/api/v1/events";
    req.headers.push_back({"authorization", "Bearer 0123456789abcdef"});
    std::atomic<bool> running{true};
    std::thread t([&] { stream_sse(sp[1], req, ctx, running); });
    std::string got;
    char buf[4096];
    for (int i = 0; i < 200; ++i) {
        pollfd p{sp[0], POLLIN, 0};
        if (::poll(&p, 1, 50) > 0 && (p.revents & (POLLIN | POLLHUP | POLLERR))) {
            ssize_t n = ::recv(sp[0], buf, sizeof(buf), 0);
            if (n <= 0) break;
            got.append(buf, static_cast<std::size_t>(n));
        }
        if (got.find("\n\n") != std::string::npos) break;
    }
    running = false;
    t.join();
    ::close(sp[0]);
    ::close(sp[1]);
    CHECK(got.find("HTTP/1.1 200 OK") != std::string::npos);
    CHECK(got.find("event: task.done id: 999 event: forged\n") != std::string::npos);
    CHECK(got.find("\nid: 999\n") == std::string::npos);
    CHECK(got.find("\nevent: forged\n") == std::string::npos);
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


static std::string lac_bin() {
    const char* env = std::getenv("LAC_BIN");
    if (env && env[0] && ::access(env, X_OK) == 0) return env;
    if (::access("build/local-agent-core", X_OK) == 0) return "build/local-agent-core";
    if (::access("./local-agent-core", X_OK) == 0) return "./local-agent-core";
    return {};
}

static int ephemeral_loopback_port() {
    for (int i = 0; i < 8; ++i) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) return 0;
        int one = 1;
        ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            return 0;
        }
        socklen_t sl = sizeof(addr);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &sl) != 0) {
            ::close(fd);
            return 0;
        }
        int port = ntohs(addr.sin_port);
        ::close(fd);
        if (port > 0 && port != 7688) return port;
    }
    return 0;
}

static bool port_open(int port) {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    timeval tv{};
    tv.tv_sec = 0;
    tv.tv_usec = 200000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    ::close(fd);
    return rc == 0;
}

static pid_t spawn_logged(const std::vector<std::string>& args, const std::vector<std::string>& envp,
                          const std::string& logp) {
    pid_t pid = ::fork();
    if (pid < 0) return -1;
    if (pid > 0) return pid;
    ::setsid();
    int logfd = ::open(logp.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
        ::dup2(devnull, STDIN_FILENO);
        ::close(devnull);
    }
    if (logfd >= 0) {
        ::dup2(logfd, STDOUT_FILENO);
        ::dup2(logfd, STDERR_FILENO);
        ::close(logfd);
    }
    for (const auto& kv : envp) {
        auto eq = kv.find('=');
        if (eq == std::string::npos) continue;
        ::setenv(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str(), 1);
    }
    std::vector<char*> argv;
    for (auto& s : const_cast<std::vector<std::string>&>(args)) argv.push_back(s.data());
    argv.push_back(nullptr);
    ::execv(args[0].c_str(), argv.data());
    _exit(127);
}

static void wait_reap(pid_t pid) {
    if (pid <= 0) return;
    int st = 0;
    for (int i = 0; i < 50; ++i) {
        pid_t w = ::waitpid(pid, &st, WNOHANG);
        if (w == pid) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    ::kill(pid, SIGKILL);
    ::waitpid(pid, &st, 0);
}

static void test_compaction_events() {
    unset_model_env();
    setenv("LAC_COMPACT_AT", "16", 1);
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"abcdefghijabcdefghijabcdefghijabcdefghij\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":20,\"completion_tokens\":8,\"total_tokens\":28}}"});
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    o.model = "hyperqwen";
    auto llm = std::make_shared<LlmClient>(o, mt);
    Agent::Config acfg;
    acfg.context_tokens = 60000;
    acfg.compact_at = 16;
    Agent hos(llm, "Head of Staff", acfg);
    TurnResult tr = hos.run_turn("Write a plan that is definitely long enough to trip compaction.");
    CHECK(!tr.reply.empty());
    auto recs = hos.take_compactions();
    CHECK(!recs.empty());
    CHECK(recs[0].agent == "Head of Staff");
    CHECK(recs[0].before_tokens > 0);
    CHECK(recs[0].after_tokens > 0);
    CHECK(recs[0].before_tokens >= recs[0].after_tokens);
    CHECK(recs[0].index >= 1);
    auto drained = hos.take_compactions();
    CHECK(drained.empty());

    set_pi_runner_for_test([](const PiRunOptions& opts) {
        PiRunResult r;
        r.ok = true;
        r.settled = true;
        r.exit_code = 0;
        r.text = "wrote hello.c";
        r.session_dir = opts.session_dir;
        return r;
    });
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("c", "Write a tiny C program", "", false);
    auto mt2 = std::make_shared<MockTransport>();
    mt2->queue.push_back({200, "{\"data\":[{\"id\":\"Qwen3.8-27B\"}]}"});
    mt2->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"{\\\"summary\\\":\\\"plan\\\",\\\"plan\\\":[{\\\"id\\\":\\\"research\\\",\\\"role\\\":\\\"research\\\",\\\"prompt\\\":\\\"outline it\\\"},{\\\"id\\\":\\\"code\\\",\\\"role\\\":\\\"code\\\",\\\"prompt\\\":\\\"write hello.c\\\"}]}\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":12,\"completion_tokens\":40,\"total_tokens\":52}}"});
    mt2->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"outline of the work\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":8,\"completion_tokens\":2,\"total_tokens\":10}}"});
    mt2->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"done writing the utility\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":20,\"completion_tokens\":5,\"total_tokens\":25}}"});
    LlmClient::Options wo;
    wo.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, wo, mt2), 0);
    auto done = store.load(item.id);
    CHECK(done.has_value());
    CHECK_EQ(done->state, std::string("done"));
    auto evs = store.events(item.id, 0, 200);
    int comps = 0;
    int hos_comps = 0;
    std::map<std::string, long long> last_idx;
    for (const auto& e : evs.events) {
        if (e.type != "compaction") continue;
        ++comps;
        CHECK(e.data.contains("agent"));
        CHECK(!e.data.at("agent").as_string().empty());
        CHECK(e.data.contains("subagent_id"));
        CHECK(e.data.contains("before_tokens"));
        CHECK(e.data.contains("after_tokens"));
        CHECK(e.data.at("before_tokens").as_int() >= e.data.at("after_tokens").as_int());
        CHECK(e.data.at("before_tokens").as_int() > 0);
        CHECK(e.data.contains("compactions"));
        const std::string sid = e.data.at("subagent_id").as_string();
        if (sid == "hos") ++hos_comps;
        long long idx = e.data.at("compactions").as_int();
        CHECK(idx > last_idx[sid]);
        last_idx[sid] = idx;
    }
    CHECK(comps >= 1);
    CHECK(hos_comps >= 1);
    {
        std::ifstream in(store.task_dir(item.id) + "/transcript.json");
        CHECK(in.good());
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        Json trj = Json::parse(text);
        long long recorded = trj.at("context").at("compactions").as_int();
        CHECK_EQ(static_cast<long long>(hos_comps), recorded);
    }
    clear_pi_runner_for_test();
    unsetenv("LAC_COMPACT_AT");
    std::filesystem::remove_all(dir);
}

static void test_serve_survives_workers() {
    std::string bin = lac_bin();
    CHECK(!bin.empty());
    if (bin.empty()) return;
    const char* mock_py = "tests/mock_openai_server.py";
    if (::access(mock_py, R_OK) != 0) return;
    std::string dir = tmpdir();
    std::string stub = dir + "/pi-stub";
    {
        std::ofstream out(stub);
        out << "#!/bin/sh\necho ok\nexit 0\n";
    }
    ::chmod(stub.c_str(), 0700);
    int mock_out[2];
    CHECK(::pipe(mock_out) == 0);
    pid_t mock_pid = ::fork();
    CHECK(mock_pid >= 0);
    if (mock_pid == 0) {
        ::dup2(mock_out[1], STDOUT_FILENO);
        ::close(mock_out[0]);
        ::close(mock_out[1]);
        const char* argv[] = {"python3", mock_py, nullptr};
        ::execvp("python3", const_cast<char**>(argv));
        _exit(127);
    }
    ::close(mock_out[1]);
    std::string port_s;
    char buf[64];
    for (int i = 0; i < 50 && port_s.empty(); ++i) {
        ssize_t n = ::read(mock_out[0], buf, sizeof(buf));
        if (n > 0) port_s.append(buf, static_cast<std::size_t>(n));
        else std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    auto nl = port_s.find_first_of(" \r\n");
    if (nl != std::string::npos) port_s.resize(nl);
    CHECK(!port_s.empty());
    int serve_port = ephemeral_loopback_port();
    CHECK(serve_port > 0);
    CHECK(serve_port != 7688);
    std::string token_file = dir + "/api-token";
    std::string llm = "http://127.0.0.1:" + port_s + "/v1";
    std::vector<std::string> envp = {
        "LAC_TOKEN_FILE=" + token_file,
        "LAC_API_PORT=" + std::to_string(serve_port),
        "LAC_PI_BIN=" + stub,
        "LAC_PI_TIMEOUT=5000",
        "LAC_MODEL=",
        "LAC_COMPACT_AT=16",
    };
    std::vector<std::string> args = {
        bin, "--state-dir", dir, "--timeout", "10000", "--llm-url", llm,
        "--port", std::to_string(serve_port), "--bind", "127.0.0.1", "serve"};
    pid_t serve_pid = spawn_logged(args, envp, dir + "/serve.log");
    CHECK(serve_pid > 0);
    bool up = false;
    for (int i = 0; i < 80; ++i) {
        if (port_open(serve_port) && std::filesystem::exists(token_file)) {
            up = true;
            break;
        }
        if (serve_pid > 0 && ::waitpid(serve_pid, nullptr, WNOHANG) == serve_pid) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    CHECK(up);
    auto token = [&]() {
        std::ifstream in(token_file);
        std::string s;
        std::getline(in, s);
        return s;
    };
    auto api = [&](const std::string& method, const std::string& path,
                   const std::string& body = {}) -> std::pair<int, Json> {
        std::string tok = token();
        std::vector<std::pair<std::string, std::string>> hdrs = {
            {"Authorization", "Bearer " + tok},
            {"Accept", "application/json"},
        };
        if (!body.empty()) hdrs.push_back({"Content-Type", "application/json"});
        SocketTransport tp(3000);
        auto resp = tp.request("127.0.0.1", serve_port, method, path, hdrs, body);
        if (!resp) return {0, Json::object()};
        Json j;
        try {
            j = Json::parse(resp->body.empty() ? "{}" : resp->body);
        } catch (...) {
            j = Json::object();
        }
        return {resp->status, j};
    };
    auto serve_alive = [&]() {
        if (serve_pid <= 0) return false;
        if (::kill(serve_pid, 0) != 0) return false;
        return port_open(serve_port) && api("GET", "/api/v1/health").first == 200;
    };
    CHECK(api("GET", "/api/v1/health").first == 200);

    auto submit_ok = [&](const std::string& title) -> std::string {
        std::string body = std::string("{\"title\":\"") + title +
                           "\",\"prompt\":\"say ok\"}";
        auto r = api("POST", "/api/v1/tasks", body);
        CHECK(r.first == 201 || r.first == 200);
        return r.second.at("id").as_string();
    };
    auto wait_state = [&](const std::string& id, const std::string& want) -> std::string {
        std::string st;
        for (int i = 0; i < 80; ++i) {
            auto r = api("GET", "/api/v1/tasks/" + id);
            if (r.first == 200) st = r.second.at("state").as_string();
            if (st == want || st == "failed" || st == "canceled") break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return st;
    };

    std::string a = submit_ok("one");
    CHECK_EQ(wait_state(a, "done"), std::string("done"));
    CHECK(serve_alive());
    std::string b = submit_ok("two");
    CHECK_EQ(wait_state(b, "done"), std::string("done"));
    CHECK(serve_alive());

    auto paused = api("POST", "/api/v1/tasks",
                      "{\"title\":\"hold\",\"prompt\":\"say ok\",\"require_approval\":true}");
    CHECK(paused.first == 201 || paused.first == 200);
    std::string cid = paused.second.at("id").as_string();
    std::string hold = wait_state(cid, "waiting_approval");
    if (hold != "waiting_approval") hold = wait_state(cid, "running");
    auto can = api("POST", "/api/v1/tasks/" + cid + "/cancel", "{}");
    CHECK(can.first == 200 || can.first == 409);
    wait_state(cid, "canceled");
    CHECK(serve_alive());

    std::string d = submit_ok("three");
    std::string dstate = "queued";
    for (int i = 0; i < 40; ++i) {
        auto r = api("GET", "/api/v1/tasks/" + d);
        if (r.first == 200) dstate = r.second.at("state").as_string();
        long long wpid = 0;
        std::ifstream pin(dir + "/tasks/" + d + "/task.json");
        if (pin) {
            std::string text((std::istreambuf_iterator<char>(pin)), std::istreambuf_iterator<char>());
            try {
                wpid = Json::parse(text).at("pid").as_int();
            } catch (...) {
            }
        }
        if (wpid > 0 && dstate == "running") {
            ::kill(static_cast<pid_t>(wpid), SIGKILL);
            break;
        }
        if (dstate == "done" || dstate == "failed" || dstate == "canceled") break;
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    wait_state(d, "failed");
    CHECK(serve_alive());

    CHECK(::kill(serve_pid, SIGCHLD) == 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(serve_alive());

    std::string e = submit_ok("four");
    CHECK_EQ(wait_state(e, "done"), std::string("done"));
    CHECK(serve_alive());

    if (serve_pid > 0) {
        ::kill(serve_pid, SIGTERM);
        wait_reap(serve_pid);
    }
    if (mock_pid > 0) {
        ::kill(mock_pid, SIGTERM);
        wait_reap(mock_pid);
    }
    ::close(mock_out[0]);
    std::filesystem::remove_all(dir);
}

static void test_pi_run_honours_cancel() {
    namespace fs = std::filesystem;
    fs::path dir = fs::temp_directory_path() / ("lac-pi-cancel-" + std::to_string(::getpid()));
    fs::create_directories(dir);
    fs::path fake = dir / "fake-pi";
    std::ofstream(fake) << "#!/bin/sh\nexec sleep 30\n";
    fs::permissions(fake, fs::perms::owner_all);
    set_pi_runner_for_test(nullptr);
    PiRunOptions po;
    po.cwd = dir.string();
    po.prompt = "x";
    po.bin = fake.string();
    po.session_dir = (dir / "session").string();
    po.timeout_ms = 60000;
    int polls = 0;
    po.should_stop = [&polls]() { return ++polls >= 2; };
    auto t0 = std::chrono::steady_clock::now();
    PiRunResult pr = run_pi(po);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(!pr.ok);
    CHECK_EQ(pr.error, std::string("canceled"));
    CHECK(ms < 5000);
    CHECK(polls >= 2);
    std::error_code ec;
    fs::remove_all(dir, ec);
}

static void test_control_flags_survive_stale_save() {
    std::string dir = tmpdir();
    TaskStore store(dir);
    TaskStore api(dir);
    auto item = store.create("ctl", "p", "", false, dir + "/w", "scratch");
    item.state = "running";
    store.save(item);

    WorkItem stale = *store.load(item.id);
    CHECK(api.set_paused(item.id, true));
    stale.summary = "worker progress";
    store.save(stale);
    auto a = store.load(item.id);
    CHECK(a->paused);
    CHECK_EQ(a->summary, std::string("worker progress"));
    CHECK_EQ(a->state, std::string("running"));

    WorkItem stale_paused = *store.load(item.id);
    CHECK(api.set_paused(item.id, false));
    stale_paused.summary = "after resume";
    store.save(stale_paused);
    auto b = store.load(item.id);
    CHECK(!b->paused);
    CHECK_EQ(b->summary, std::string("after resume"));

    WorkItem appr = *store.load(item.id);
    appr.state = "waiting_approval";
    appr.approval_id = TaskStore::new_id('a');
    store.save(appr);
    WorkItem stale_appr = *store.load(item.id);
    std::string err;
    CHECK(api.apply_approval(item.id, appr.approval_id, true, err));
    stale_appr.summary = "waiting";
    store.save(stale_appr);
    auto c = store.load(item.id);
    CHECK_EQ(c->approval_decision, std::string("approve"));
    c->state = "running";
    store.save(*c);

    WorkItem stale_run = *store.load(item.id);
    CHECK(api.request_cancel(item.id));
    stale_run.state = "running";
    stale_run.error = "";
    stale_run.summary = "late write";
    store.save(stale_run);
    auto d = store.load(item.id);
    CHECK_EQ(d->state, std::string("canceled"));
    CHECK_EQ(d->error, std::string("canceled"));
    CHECK_EQ(d->summary, std::string("late write"));
    CHECK(!api.set_paused(item.id, false));

    auto item2 = store.create("race", "p", "", false, dir + "/w2", "scratch");
    item2.state = "running";
    store.save(item2);
    WorkItem racer = *store.load(item2.id);
    pid_t child = ::fork();
    if (child == 0) {
        TaskStore cs(dir);
        for (int i = 0; i < 300; ++i) {
            racer.summary = "tick " + std::to_string(i);
            cs.save(racer);
        }
        _exit(0);
    }
    for (int i = 0; i < 50; ++i) {
        api.set_paused(item2.id, true);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    int st = 0;
    ::waitpid(child, &st, 0);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    auto e = store.load(item2.id);
    CHECK(e.has_value());
    CHECK(e->paused);
    CHECK_EQ(e->state, std::string("running"));
    std::filesystem::remove_all(dir);
}

static void test_paused_task_holds_next_step() {
    unset_model_env();
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("pause", "two steps", "", false, dir + "/work", "scratch");
    std::filesystem::create_directories(dir + "/work");
    std::vector<std::string> order;
    std::atomic<long long> resumed_at{0};
    std::atomic<bool> paused_seen_at_b{false};
    std::thread resumer;
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        TaskStore api(dir);
        std::string step = o.prompt.substr(0, o.prompt.find("\n\n"));
        order.push_back(step);
        if (step == "step a") {
            CHECK(api.set_paused(item.id, true));
            resumer = std::thread([&, id = item.id]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(700));
                TaskStore r(dir);
                resumed_at = TaskStore::now_ms();
                CHECK(r.set_paused(id, false));
            });
        } else {
            auto now = api.load(item.id);
            paused_seen_at_b = now && now->paused;
            CHECK(resumed_at.load() > 0);
        }
        PiRunResult r;
        r.ok = true;
        r.settled = true;
        r.exit_code = 0;
        r.text = "ok " + step;
        r.session_dir = o.session_dir;
        return r;
    });
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200, R"JSON({"choices":[{"message":{"role":"assistant","content":"{\"summary\":\"plan\",\"plan\":[{\"id\":\"a\",\"role\":\"code\",\"prompt\":\"step a\"},{\"id\":\"b\",\"role\":\"code\",\"prompt\":\"step b\"}]}"}}]})JSON"});
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    int rc = run_task_worker(store, item.id, o, mt);
    if (resumer.joinable()) resumer.join();
    CHECK_EQ(rc, 0);
    CHECK_EQ(order.size(), static_cast<std::size_t>(2));
    CHECK(!paused_seen_at_b.load());
    auto done = store.load(item.id);
    CHECK(done.has_value());
    CHECK_EQ(done->state, std::string("done"));
    CHECK(!done->paused);
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}

static std::string header_value(const std::vector<std::pair<std::string, std::string>>& hs, const std::string& k) {
    for (const auto& h : hs)
        if (h.first == k) return h.second;
    return {};
}

static void test_llm_key_resolution() {
    std::string dir = tmpdir();
    std::string path = dir + "/llm-api-key";
    unsetenv("LAC_LLM_API_KEY");
    setenv("LAC_LLM_API_KEY_FILE", path.c_str(), 1);
    std::string warn;
    CHECK_EQ(resolve_llm_api_key("", warn), std::string());
    CHECK(warn.empty());
    {
        int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        CHECK(fd >= 0);
        const char k[] = "file-key-0123456789\n";
        CHECK(::write(fd, k, sizeof(k) - 1) == static_cast<ssize_t>(sizeof(k) - 1));
        ::close(fd);
    }
    ::chmod(path.c_str(), 0600);
    CHECK_EQ(resolve_llm_api_key("", warn), std::string("file-key-0123456789"));
    ::chmod(path.c_str(), 0640);
    CHECK_EQ(resolve_llm_api_key("", warn), std::string());
    CHECK(!warn.empty());
    CHECK(warn.find("file-key") == std::string::npos);
    ::chmod(path.c_str(), 0600);
    setenv("LAC_LLM_API_KEY", "env-key-abcdef", 1);
    CHECK_EQ(resolve_llm_api_key("", warn), std::string("env-key-abcdef"));
    CHECK_EQ(resolve_llm_api_key("flag-key", warn), std::string("flag-key"));
    unsetenv("LAC_LLM_API_KEY");
    unsetenv("LAC_LLM_API_KEY_FILE");
    std::filesystem::remove_all(dir);
}

static void test_serve_endpoint_submit() {
    std::string dir = tmpdir();
    CHECK(!live_serve_endpoint(dir).has_value());
    ServeEndpoint ep;
    ep.pid = ::getpid();
    ep.port = 18555;
    ep.token_path = dir + "/api-token";
    CHECK(write_serve_endpoint(dir, ep));
    struct stat st {};
    CHECK(::stat(serve_endpoint_path(dir).c_str(), &st) == 0);
    CHECK((st.st_mode & 077) == 0);
    CHECK(!live_serve_endpoint(dir).has_value());
    int serve_lock = hold_serve_lock(dir);
    CHECK(serve_lock >= 0);
    CHECK(hold_serve_lock(dir) < 0);
    CHECK(serve_lock_held(dir));
    auto live = live_serve_endpoint(dir);
    CHECK(live.has_value());
    CHECK_EQ(live->port, 18555);
    CHECK_EQ(live->token_path, ep.token_path);

    MockTransport mt;
    mt.queue.push_back({201, R"({"id":"t0123456789abcdef","state":"queued"})"});
    std::string body = R"({"prompt":"hi","title":"x"})";
    auto r = submit_via_serve(*live, "tok-0123456789abcdef", body, "idem-1", mt);
    CHECK(r.reached);
    CHECK_EQ(r.status, 201);
    CHECK_EQ(mt.last_method, std::string("POST"));
    CHECK_EQ(mt.last_path, std::string("/api/v1/tasks"));
    CHECK_EQ(mt.last_body, body);
    CHECK_EQ(header_value(mt.last_headers, "Authorization"), std::string("Bearer tok-0123456789abcdef"));
    CHECK_EQ(header_value(mt.last_headers, "Idempotency-Key"), std::string("idem-1"));
    MockTransport down;
    down.unreachable = true;
    CHECK(!submit_via_serve(*live, "tok-0123456789abcdef", body, "", down).reached);

    ServeEndpoint other = ep;
    other.pid = ep.pid + 1000000;
    remove_serve_endpoint(dir, other.pid);
    CHECK(live_serve_endpoint(dir).has_value());
    remove_serve_endpoint(dir, ep.pid);
    CHECK(!live_serve_endpoint(dir).has_value());

    pid_t child = ::fork();
    if (child == 0) _exit(0);
    int wst = 0;
    ::waitpid(child, &wst, 0);
    ServeEndpoint dead = ep;
    dead.pid = child;
    CHECK(write_serve_endpoint(dir, dead));
    CHECK(!live_serve_endpoint(dir).has_value());
    ::chmod(serve_endpoint_path(dir).c_str(), 0644);
    CHECK(!live_serve_endpoint(dir).has_value());
    if (::getuid() != 0) {
        ServeEndpoint init = ep;
        init.pid = 1;
        CHECK(write_serve_endpoint(dir, init));
        CHECK(!live_serve_endpoint(dir).has_value());
    }
    CHECK(write_serve_endpoint(dir, ep));
    CHECK(live_serve_endpoint(dir).has_value());
    std::string real = dir + "/serve-real.json";
    std::filesystem::rename(serve_endpoint_path(dir), real);
    std::filesystem::create_symlink(real, serve_endpoint_path(dir));
    CHECK(!live_serve_endpoint(dir).has_value());
    std::filesystem::remove(serve_endpoint_path(dir));
    std::filesystem::rename(real, serve_endpoint_path(dir));
    CHECK(live_serve_endpoint(dir).has_value());
    ::close(serve_lock);
    CHECK(!serve_lock_held(dir));
    CHECK(!live_serve_endpoint(dir).has_value());
    std::filesystem::remove_all(dir);
}

static void test_pi_session_usage() {
    std::string dir = tmpdir();
    std::string f = dir + "/2026-12-01T00-00-00-000Z_s1.jsonl";
    {
        std::ofstream o(f);
        o << R"({"type":"session","version":3,"id":"sess-1","timestamp":"2026-12-01T00:00:00.000Z","cwd":"/x"})" << "\n";
        o << R"({"type":"message","message":{"role":"assistant","timestamp":1000,"model":"hyperqwen","stopReason":"stop","usage":{"input":1,"output":1,"cacheRead":0,"totalTokens":2}}})" << "\n";
        o << R"({"type":"message","message":{"role":"user","timestamp":5000,"content":"x"}})" << "\n";
        o << R"({"type":"message","message":{"role":"assistant","timestamp":6000,"model":"hyperqwen","responseId":"chatcmpl-9","stopReason":"toolUse","rawStopReason":"tool_calls","durationMs":4200,"usage":{"input":400,"output":120,"cacheRead":3328,"cacheWrite":0,"totalTokens":3848}}})" << "\n";
        o << R"({"type":"message","message":{"role":"assistant","timestamp":7000,"model":"hyperqwen","stopReason":"error","errorMessage":"Connection error","usage":{"input":0,"output":0,"cacheRead":0,"totalTokens":0}}})" << "\n";
        o << "not json\n";
    }
    auto us = read_pi_session_usage(dir, 5000);
    CHECK_EQ(us.size(), static_cast<std::size_t>(2));
    if (us.size() == 2) {
        CHECK_EQ(us[0].call_id, std::string("pi-chatcmpl-9"));
        CHECK(us[0].session_id && *us[0].session_id == "sess-1");
        CHECK_EQ(us[0].model, std::string("hyperqwen"));
        CHECK(us[0].prompt_tokens && *us[0].prompt_tokens == 3728);
        CHECK(us[0].completion_tokens && *us[0].completion_tokens == 120);
        CHECK(us[0].total_tokens && *us[0].total_tokens == 3848);
        CHECK(us[0].duration_ms && *us[0].duration_ms == 4200);
        CHECK(!us[0].ttft_ms.has_value());
        CHECK(us[0].finish_reason && *us[0].finish_reason == "tool_calls");
        CHECK(!us[0].error_code.has_value());
        CHECK(!us[1].prompt_tokens.has_value());
        CHECK(!us[1].completion_tokens.has_value());
        CHECK(!us[1].total_tokens.has_value());
        CHECK(us[1].error_code && *us[1].error_code == "pi_error");
    }
    CHECK(read_pi_session_usage(dir + "/missing", 0).empty());

    unset_model_env();
    TaskStore store(dir + "/state");
    auto item = store.create("piusage", "one code step", "", false, dir + "/work", "scratch");
    std::filesystem::create_directories(dir + "/work");
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        PiRunResult r;
        r.ok = true;
        r.settled = true;
        r.exit_code = 0;
        r.text = "done";
        r.session_dir = o.session_dir;
        r.usages = us;
        return r;
    });
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200, R"JSON({"choices":[{"message":{"role":"assistant","content":"{\"summary\":\"plan\",\"plan\":[{\"id\":\"pistep\",\"role\":\"code\",\"prompt\":\"do it\"}]}"}}]})JSON"});
    LlmClient::Options lo;
    lo.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, lo, mt), 0);
    int pi_usage = 0;
    for (const auto& e : store.events(item.id, 0, 200).events) {
        if (e.type != "llm.usage") continue;
        if (e.data.at("subagent_id").is_string() && e.data.at("subagent_id").as_string() == "pistep") {
            ++pi_usage;
            CHECK(e.data.at("ttft_ms").is_null());
            CHECK(e.data.at("gen_tok_s").is_null());
        }
    }
    CHECK_EQ(pi_usage, 2);
    auto done = store.load(item.id);
    bool found = false;
    for (const auto& kv : done->usage_by_subagent)
        if (kv.first == "pistep") {
            found = true;
            CHECK_EQ(kv.second.calls, 2LL);
        }
    CHECK(found);
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}

struct SlowTransport : HttpTransport {
    std::atomic<int> inflight{0};
    std::atomic<int> peak{0};
    std::optional<UpstreamResponse> request(const std::string&, int, const std::string&, const std::string&,
                                            const std::vector<std::pair<std::string, std::string>>&,
                                            const std::string&) override {
        int now = ++inflight;
        int p = peak.load();
        while (now > p && !peak.compare_exchange_weak(p, now)) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        --inflight;
        UpstreamResponse r;
        r.status = 200;
        r.body = R"({"choices":[{"message":{"role":"assistant","content":"ok"},"finish_reason":"stop"}]})";
        return r;
    }
};

static int run_parallel_chats(const std::string& url) {
    auto t = std::make_shared<SlowTransport>();
    LlmClient::Options lo;
    lo.base_url = url;
    lo.model = "hyperqwen";
    LlmClient c(lo, t);
    std::vector<std::thread> ts;
    for (int i = 0; i < 4; ++i)
        ts.emplace_back([&c]() { c.chat_detailed({{"user", "hi"}}); });
    for (auto& th : ts) th.join();
    return t->peak.load();
}

static void test_llm_semaphore() {
    std::string dir = tmpdir();
    const char* prev_slot = std::getenv("LAC_LLM_SLOT_DIR");
    std::string slot_saved = prev_slot ? prev_slot : "";
    const char* prev_n = std::getenv("LAC_MAX_CONCURRENT_LLM");
    std::string n_saved = prev_n ? prev_n : "";
    setenv("LAC_LLM_SLOT_DIR", dir.c_str(), 1);
    unsetenv("LAC_MAX_CONCURRENT_LLM");
    CHECK_EQ(max_concurrent_llm(), 1);
    CHECK_EQ(run_parallel_chats("http://127.0.0.1:1/v1"), 1);
    setenv("LAC_MAX_CONCURRENT_LLM", "2", 1);
    int p2 = run_parallel_chats("http://127.0.0.1:2/v1");
    CHECK(p2 >= 1 && p2 <= 2);
    setenv("LAC_MAX_CONCURRENT_LLM", "0", 1);
    CHECK(run_parallel_chats("http://127.0.0.1:3/v1") >= 2);
    setenv("LAC_MAX_CONCURRENT_LLM", "1", 1);
    {
        std::optional<LlmSlot> held;
        held.emplace("http://127.0.0.1:4/v1");
        CHECK(held->held());
        pid_t child = ::fork();
        if (child == 0) {
            auto t0 = std::chrono::steady_clock::now();
            LlmSlot s("http://127.0.0.1:4/v1");
            auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            _exit(s.held() && waited >= 250 ? 0 : 1);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        held.reset();
        int st = 0;
        ::waitpid(child, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    if (n_saved.empty()) unsetenv("LAC_MAX_CONCURRENT_LLM");
    else setenv("LAC_MAX_CONCURRENT_LLM", n_saved.c_str(), 1);
    if (slot_saved.empty()) unsetenv("LAC_LLM_SLOT_DIR");
    else setenv("LAC_LLM_SLOT_DIR", slot_saved.c_str(), 1);
    std::filesystem::remove_all(dir);
}

static void test_stable_prefix() {
    auto mt = std::make_shared<MockTransport>();
    for (int i = 0; i < 40; ++i)
        mt->queue.push_back({200, R"({"choices":[{"message":{"role":"assistant","content":"reply with some words"},"finish_reason":"stop"}]})"});
    LlmClient::Options lo;
    lo.base_url = "http://127.0.0.1:18020/v1";
    lo.model = "hyperqwen";
    auto llm = std::make_shared<LlmClient>(lo, mt);
    Agent::Config cfg;
    cfg.role_preamble = "Role: Coder. Make the smallest correct change.";
    cfg.compact_at = 40;
    Agent a(llm, "Coder", cfg);
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    Agent b(llm, "Coder", cfg);
    std::string sys = a.system_prompt();
    CHECK_EQ(sys, b.system_prompt());
    CHECK(sys.find("Role: Coder") != std::string::npos);
    CHECK(sys.find_first_of("0123456789") == std::string::npos);
    for (int i = 0; i < 20; ++i) {
        a.run_turn("step " + std::to_string(i) + " with a fairly long prompt to push the history over the limit");
        auto msgs = Json::parse(mt->last_body).at("messages");
        CHECK_EQ(msgs.at(0).at("role").as_string(), std::string("system"));
        CHECK_EQ(msgs.at(0).at("content").as_string(), sys);
    }
    auto recs = a.take_compactions();
    CHECK(!recs.empty());
    for (const auto& r : recs) CHECK(r.before_tokens > r.after_tokens);
    auto hist = a.history_snapshot();
    CHECK(!hist.empty());
    CHECK_EQ(hist.front().content, sys);
    CHECK(hist.size() <= 14);
}

struct HookTransport : MockTransport {
    std::function<void(const std::string&)> on;
    std::optional<UpstreamResponse> request(
        const std::string& host, int port, const std::string& method, const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& headers, const std::string& body) override {
        if (on) on(path);
        return MockTransport::request(host, port, method, path, headers, body);
    }
};

static const char* kPlanAB =
    R"JSON({"choices":[{"message":{"role":"assistant","content":"{\"summary\":\"plan\",\"plan\":[{\"id\":\"a\",\"role\":\"code\",\"prompt\":\"step a\"},{\"id\":\"b\",\"role\":\"code\",\"prompt\":\"step b\"}]}"}}]})JSON";

static PiRunResult pi_ok(const PiRunOptions& o, const std::string& text) {
    PiRunResult r;
    r.ok = true;
    r.settled = true;
    r.exit_code = 0;
    r.text = text;
    r.session_dir = o.session_dir;
    return r;
}

static void test_pi_env_bin_and_errors() {
    std::string dir = tmpdir();
    std::string stub = dir + "/pi-stub";
    {
        std::ofstream out(stub);
        out << "#!/bin/sh\nenv > \"$PWD/env.txt\"\n"
               "echo '{\"type\":\"message_end\",\"message\":{\"role\":\"assistant\",\"errorMessage\":\"upstream said sk-secret-detail at 10.0.0.9\"}}'\n"
               "exit 0\n";
    }
    ::chmod(stub.c_str(), 0700);
    setenv("LAC_LLM_API_KEY", "sk-test-secret-0123456789", 1);
    setenv("LAC_LLM_API_KEY_FILE", (dir + "/k").c_str(), 1);
    setenv("LAC_TOKEN_FILE", (dir + "/t").c_str(), 1);
    PiRunOptions po;
    po.cwd = dir;
    po.prompt = "hi";
    po.bin = stub;
    po.session_dir = dir + "/sess";
    po.timeout_ms = 20000;
    PiRunResult r = run_pi(po);
    std::ifstream in(dir + "/env.txt");
    std::string env((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(!env.empty());
    CHECK(env.find("PATH=") != std::string::npos);
    CHECK(env.find("LAC_LLM_API_KEY") == std::string::npos);
    CHECK(env.find("LAC_TOKEN_FILE") == std::string::npos);
    CHECK(env.find("sk-test-secret") == std::string::npos);
    CHECK(!r.ok);
    CHECK_EQ(r.error, std::string("pi model error"));
    CHECK(r.error.find("sk-secret") == std::string::npos);
    unsetenv("LAC_LLM_API_KEY");
    unsetenv("LAC_LLM_API_KEY_FILE");
    unsetenv("LAC_TOKEN_FILE");

    std::string err;
    CHECK(resolve_pi_bin("pi-stub", "", err).empty());
    CHECK_EQ(err, std::string("pi not found on PATH"));
    CHECK(resolve_pi_bin("pi-stub", ".:relative", err).empty());
    CHECK_EQ(resolve_pi_bin("pi-stub", "/nonexistent:" + dir, err), stub);
    CHECK(resolve_pi_bin("./pi-stub", dir, err).empty());
    CHECK_EQ(err, std::string("pi binary must be an absolute path"));
    CHECK(resolve_pi_bin(dir + "/env.txt", "", err).empty());
    PiRunOptions rel = po;
    rel.bin = "./pi-stub";
    PiRunResult rr = run_pi(rel);
    CHECK(!rr.ok);
    CHECK_EQ(rr.error, std::string("pi binary must be an absolute path"));
    std::filesystem::remove_all(dir);
}

static void test_step_ids_are_path_safe() {
    unset_model_env();
    CHECK(valid_step_id("a-b_C9"));
    CHECK(!valid_step_id("../x"));
    CHECK(!valid_step_id(""));
    CHECK(!valid_step_id(std::string(33, 'a')));
    CHECK(valid_step_id(std::string(32, 'a')));
    std::string tid = "t0123456789abcdef";
    std::string good = default_pi_session_dir(tid, "a");
    CHECK(valid_pi_session_dir(good, tid));
    CHECK(!valid_pi_session_dir(good + "/../../x", tid));
    CHECK(!valid_pi_session_dir("/tmp/x", tid));
    CHECK(default_pi_session_dir(tid, "../../etc").find("..") == std::string::npos);

    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("ids", "p", "", false, dir + "/work", "");
    std::filesystem::create_directories(dir + "/work");
    std::vector<std::string> sessions;
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        sessions.push_back(o.session_dir);
        return pi_ok(o, "ok");
    });
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200, R"JSON({"choices":[{"message":{"role":"assistant","content":"{\"summary\":\"p\",\"plan\":[{\"id\":\"../../evil\",\"role\":\"code\",\"prompt\":\"one\"},{\"id\":\"x\",\"role\":\"code\",\"prompt\":\"two\"},{\"id\":\"x\",\"role\":\"code\",\"prompt\":\"three\"},{\"id\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\",\"role\":\"research\",\"prompt\":\"four\"}]}"}}]})JSON"});
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, o, mt), 0);
    CHECK(!sessions.empty());
    for (const auto& s : sessions) {
        CHECK(valid_pi_session_dir(s, item.id));
        CHECK(s.find("..") == std::string::npos);
    }
    std::ifstream in(store.task_dir(item.id) + "/harness.json");
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    Json hj = Json::parse(text);
    std::set<std::string> ids;
    for (std::size_t i = 0; i < hj.at("plan").size(); ++i) {
        std::string sid = hj.at("plan").at(i).at("id").as_string();
        CHECK(valid_step_id(sid));
        ids.insert(sid);
    }
    CHECK_EQ(ids.size(), hj.at("plan").size());
    CHECK_EQ(ids.count("x"), static_cast<std::size_t>(1));

    auto item2 = store.create("tampered", "p", "", false, dir + "/work", "");
    {
        Json st = Json::parse(text);
        st.set("next", 0);
        st.set("synthesized", false);
        st.set("pi_session", "/tmp/../../home/evil");
        std::ofstream out(store.task_dir(item2.id) + "/harness.json");
        out << st.dump();
    }
    sessions.clear();
    auto mt2 = std::make_shared<MockTransport>();
    CHECK_EQ(run_task_worker(store, item2.id, o, mt2), 0);
    CHECK(!sessions.empty());
    for (const auto& s : sessions) CHECK(valid_pi_session_dir(s, item2.id));
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}

static LlmUsage pi_usage(const std::string& id, long long prompt, long long completion) {
    LlmUsage u;
    u.call_id = "pi-" + id;
    u.model = "hyperqwen";
    u.prompt_tokens = prompt;
    u.completion_tokens = completion;
    u.total_tokens = prompt + completion;
    return u;
}

static void test_session_search_empty_db() {
    std::string dir = tmpdir();
    SessionStore store(dir);
    struct stat stb{};
    CHECK_EQ(::stat((dir + "/sessions.db").c_str(), &stb), 0);
    CHECK_EQ(static_cast<int>(stb.st_mode & 0777), 0600);
    CHECK(store.list().empty());
    CHECK(!store.load("s1").has_value());
    CHECK(search_sessions(store, "anything").empty());
    CHECK(search_sessions(store, "").empty());
    std::filesystem::remove_all(dir);
}

static void test_session_search_single_match() {
    std::string dir = tmpdir();
    SessionStore store(dir);
    store.upsert("s1", "deploy pipeline", "ran the deploy pipeline for payments");
    store.upsert("s2", "lunch", "made a sandwich for lunch");
    auto hits = search_sessions(store, "deploy");
    CHECK_EQ(hits.size(), std::size_t(1));
    if (hits.size() == 1) {
        CHECK_EQ(hits[0].id, std::string("s1"));
        CHECK_EQ(hits[0].title, std::string("deploy pipeline"));
    }
    auto by_word = search_sessions(store, "sandwich");
    CHECK_EQ(by_word.size(), std::size_t(1));
    if (by_word.size() == 1) CHECK_EQ(by_word[0].id, std::string("s2"));
    std::filesystem::remove_all(dir);
}

static void test_session_search_ranking() {
    std::string dir = tmpdir();
    SessionStore store(dir);
    store.upsert("s-heavy", "zebra notes", "zebra zebra zebra");
    store.upsert("s-light", "plain notes", "one zebra walks by");
    store.upsert("s-title-only", "zebra only in title", "no terms at all");
    store.upsert("s-none", "other", "unrelated words here");
    auto hits = search_sessions(store, "zebra", 10);
    CHECK_EQ(hits.size(), std::size_t(3));
    if (hits.size() == 3) {
        CHECK_EQ(hits[0].id, std::string("s-heavy"));
        CHECK(hits[0].rank < hits[1].rank);
        CHECK(hits[1].rank < hits[2].rank);
    }
    auto top = search_sessions(store, "zebra", 1);
    CHECK_EQ(top.size(), std::size_t(1));
    if (top.size() == 1) CHECK_EQ(top[0].id, std::string("s-heavy"));
    std::filesystem::remove_all(dir);
}

static void test_session_search_no_match() {
    std::string dir = tmpdir();
    SessionStore store(dir);
    store.upsert("s1", "first title", "alpha beta gamma");
    store.upsert("s2", "second title", "delta epsilon zeta");
    store.upsert("s3", "third title", "beta AND gamma words");
    CHECK(search_sessions(store, "quixotic").empty());
    CHECK(search_sessions(store, "a\"").empty());
    CHECK(search_sessions(store, "a\"b").empty());
    CHECK(search_sessions(store, "a\" OR title:zeta").empty());
    auto hits = search_sessions(store, "beta AND gamma");
    CHECK_EQ(hits.size(), std::size_t(1));
    if (hits.size() == 1) CHECK_EQ(hits[0].id, std::string("s3"));
    std::filesystem::remove_all(dir);
}

static void test_session_search_sync_on_update() {
    std::string dir = tmpdir();
    SessionStore store(dir);
    store.upsert("s1", "alpha beta", "old gamma text");
    CHECK_EQ(search_sessions(store, "alpha").size(), std::size_t(1));
    CHECK_EQ(search_sessions(store, "gamma").size(), std::size_t(1));
    store.upsert("s1", "beta delta", "brand new text");
    CHECK(search_sessions(store, "alpha").empty());
    CHECK(search_sessions(store, "old").empty());
    auto hits = search_sessions(store, "delta");
    CHECK_EQ(hits.size(), std::size_t(1));
    if (hits.size() == 1) CHECK_EQ(hits[0].title, std::string("beta delta"));
    auto loaded = store.load("s1");
    CHECK(loaded.has_value());
    if (loaded) CHECK_EQ(loaded->content, std::string("brand new text"));
    CHECK(store.remove("s1"));
    CHECK(search_sessions(store, "delta").empty());
    CHECK(search_sessions(store, "beta").empty());
    CHECK(!store.load("s1").has_value());
    CHECK(!store.remove("s1"));
    std::filesystem::remove_all(dir);
}

static void test_session_search_migration_backfill() {
    std::string dir = tmpdir();
    std::string dbpath = dir + "/sessions.db";
    sqlite3* raw = nullptr;
    CHECK_EQ(sqlite3_open(dbpath.c_str(), &raw), SQLITE_OK);
    if (raw) {
        CHECK_EQ(sqlite3_exec(
                     raw,
                     "CREATE TABLE sessions(rowid INTEGER PRIMARY KEY AUTOINCREMENT, "
                     "id TEXT NOT NULL UNIQUE, title TEXT NOT NULL, content TEXT NOT NULL, "
                     "updated_ms INTEGER NOT NULL); "
                     "INSERT INTO sessions(id, title, content, updated_ms) "
                     "VALUES('s1', 'backfill title', 'backfill body text', 1);",
                     nullptr, nullptr, nullptr),
               SQLITE_OK);
        sqlite3_close(raw);
    }
    SessionStore store(dir);
    auto hits = search_sessions(store, "backfill");
    CHECK_EQ(hits.size(), std::size_t(1));
    if (hits.size() == 1) {
        CHECK_EQ(hits[0].id, std::string("s1"));
        CHECK_EQ(hits[0].title, std::string("backfill title"));
    }
    auto loaded = store.load("s1");
    CHECK(loaded.has_value());
    std::filesystem::remove_all(dir);
}

static const char* kPlanABC =
    R"JSON({"choices":[{"message":{"role":"assistant","content":"{\"summary\":\"plan\",\"plan\":[{\"id\":\"a\",\"role\":\"code\",\"prompt\":\"step a\"},{\"id\":\"b\",\"role\":\"code\",\"prompt\":\"step b\"},{\"id\":\"c\",\"role\":\"code\",\"prompt\":\"step c\"}]}"}}]})JSON";

static void test_pi_session_budget() {
    unset_model_env();
    unsetenv("LAC_PI_SESSION_BUDGET");
    CHECK_EQ(pi_session_budget_tokens(), 32768LL);
    setenv("LAC_PI_SESSION_BUDGET", "nope", 1);
    CHECK_EQ(pi_session_budget_tokens(), 32768LL);
    setenv("LAC_PI_SESSION_BUDGET", "0", 1);
    CHECK_EQ(pi_session_budget_tokens(), 0LL);

    std::string dir = tmpdir();
    CHECK(!pi_session_has_history(dir + "/missing"));
    std::filesystem::create_directories(dir + "/sess");
    CHECK(!pi_session_has_history(dir + "/sess"));
    {
        std::ofstream o(dir + "/sess/s.jsonl");
        o << "{}\n";
    }
    CHECK(pi_session_has_history(dir + "/sess"));

    setenv("LAC_PI_SESSION_BUDGET", "1000", 1);
    const char* old_root = std::getenv("ARTIXRICE_PI_SESSIONS");
    std::string saved_root = old_root ? old_root : "";
    setenv("ARTIXRICE_PI_SESSIONS", (dir + "/pi-sessions").c_str(), 1);
    TaskStore store(dir + "/state");
    auto item = store.create("budget", "Build the widget in three steps", "", false, dir + "/work", "");
    std::filesystem::create_directories(dir + "/work");
    std::vector<std::string> sessions;
    std::vector<std::string> prompts;
    std::map<std::string, long long> prompt_size = {{"a", 5000}, {"b", 200}, {"c", 300}};
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        sessions.push_back(o.session_dir);
        prompts.push_back(o.prompt);
        std::string body = o.prompt;
        auto cur = body.find("CURRENT STEP:\n");
        if (cur != std::string::npos) body = body.substr(cur);
        std::string sid = "a";
        if (body.find("step b") != std::string::npos) sid = "b";
        if (body.find("step c") != std::string::npos) sid = "c";
        {
            std::ofstream f(o.cwd + "/" + sid + ".txt");
            f << sid;
        }
        std::filesystem::create_directories(o.session_dir);
        {
            std::ofstream f(o.session_dir + "/session.jsonl", std::ios::app);
            f << "{\"type\":\"session\",\"id\":\"s\"}\n";
        }
        PiRunResult r = pi_ok(o, "finished " + sid + " " + std::string(4000, 'x') + " tail-" + sid);
        r.usages.push_back(pi_usage(sid + "1", 100, 5));
        r.usages.push_back(pi_usage(sid + "2", prompt_size[sid], 10));
        return r;
    });
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200, kPlanABC});
    LlmClient::Options lo;
    lo.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, lo, mt), 0);
    CHECK_EQ(sessions.size(), static_cast<std::size_t>(3));
    if (sessions.size() == 3) {
        CHECK(sessions[0] != sessions[1]);
        CHECK_EQ(sessions[1], sessions[2]);
        for (const auto& s : sessions) CHECK(valid_pi_session_dir(s, item.id));
        CHECK(prompts[0].find("Handoff:") == std::string::npos);
        CHECK(prompts[1].rfind("Handoff:", 0) == 0);
        CHECK(prompts[1].find("Build the widget in three steps") != std::string::npos);
        CHECK(prompts[1].find("- a (code, done): step a") != std::string::npos);
        CHECK(prompts[1].find("- b (code, current): step b") != std::string::npos);
        CHECK(prompts[1].find("- c (code, pending): step c") != std::string::npos);
        CHECK(prompts[1].find("- a.txt") != std::string::npos);
        CHECK(prompts[1].find("tail-a") != std::string::npos);
        CHECK(prompts[1].find("[...clipped...]") != std::string::npos);
        CHECK(prompts[1].size() < 4000);
        CHECK(prompts[1].find("CURRENT STEP:\nstep b") != std::string::npos);
        CHECK(prompts[2].find("Handoff:") == std::string::npos);
    }
    int pi_comps = 0;
    std::map<std::string, int> usage_by_step;
    for (const auto& e : store.events(item.id, 0, 200).events) {
        if (e.type == "llm.usage" && e.data.at("subagent_id").is_string())
            usage_by_step[e.data.at("subagent_id").as_string()]++;
        if (e.type != "compaction" || e.data.at("agent").as_string() != "Pi") continue;
        ++pi_comps;
        CHECK_EQ(e.data.at("subagent_id").as_string(), std::string("b"));
        CHECK_EQ(e.data.at("before_tokens").as_int(), 5010LL);
        CHECK(e.data.at("after_tokens").as_int() > 0);
        CHECK(e.data.at("after_tokens").as_int() < e.data.at("before_tokens").as_int());
        CHECK_EQ(e.data.at("compactions").as_int(), 1LL);
    }
    CHECK_EQ(pi_comps, 1);
    CHECK_EQ(usage_by_step["a"], 2);
    CHECK_EQ(usage_by_step["b"], 2);
    CHECK_EQ(usage_by_step["c"], 2);
    {
        std::ifstream in(store.task_dir(item.id) + "/harness.json");
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        Json hj = Json::parse(text);
        CHECK_EQ(hj.at("pi_rotations").as_int(), 1LL);
        CHECK_EQ(hj.at("pi_session_tokens").as_int(), 310LL);
        CHECK_EQ(hj.at("files_changed").size(), static_cast<std::size_t>(3));
    }

    setenv("LAC_PI_SESSION_BUDGET", "0", 1);
    sessions.clear();
    prompts.clear();
    auto item2 = store.create("nobudget", "Build it", "", false, dir + "/work2", "");
    std::filesystem::create_directories(dir + "/work2");
    auto mt2 = std::make_shared<MockTransport>();
    mt2->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt2->queue.push_back({200, kPlanABC});
    CHECK_EQ(run_task_worker(store, item2.id, lo, mt2), 0);
    CHECK_EQ(sessions.size(), static_cast<std::size_t>(3));
    if (sessions.size() == 3) {
        CHECK_EQ(sessions[0], sessions[1]);
        CHECK_EQ(sessions[1], sessions[2]);
        for (const auto& p : prompts) CHECK(p.find("Handoff:") == std::string::npos);
    }
    unsetenv("LAC_PI_SESSION_BUDGET");
    if (saved_root.empty()) unsetenv("ARTIXRICE_PI_SESSIONS");
    else setenv("ARTIXRICE_PI_SESSIONS", saved_root.c_str(), 1);
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}

static void test_pi_step_cap() {
    unset_model_env();
    unsetenv("LAC_PI_STEP_CAP");
    CHECK_EQ(pi_step_cap_tokens(), 65536LL);
    setenv("LAC_PI_STEP_CAP", "x", 1);
    CHECK_EQ(pi_step_cap_tokens(), 65536LL);
    setenv("LAC_PI_STEP_CAP", "0", 1);
    CHECK_EQ(pi_step_cap_tokens(), 0LL);

    std::string dir = tmpdir();
    std::string stub = dir + "/pi-stub";
    {
        std::ofstream out(stub);
        out << "#!/bin/sh\n"
               "echo '{\"type\":\"message_end\",\"message\":{\"role\":\"assistant\",\"content\":\"x\",\"usage\":{\"input\":9000,\"output\":10,\"cacheRead\":500,\"cacheWrite\":0}}}'\n"
               "sleep 30\n";
    }
    ::chmod(stub.c_str(), 0700);
    PiRunOptions po;
    po.cwd = dir;
    po.prompt = "hi";
    po.bin = stub;
    po.session_dir = dir + "/sess";
    po.timeout_ms = 20000;
    po.max_session_tokens = 5000;
    auto t0 = std::chrono::steady_clock::now();
    PiRunResult r = run_pi(po);
    auto took = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(r.capped);
    CHECK(!r.ok);
    CHECK_EQ(r.error, std::string("pi session capped"));
    CHECK(took < 15);
    po.max_session_tokens = 0;
    po.timeout_ms = 1500;
    PiRunResult r2 = run_pi(po);
    CHECK(!r2.capped);
    CHECK_EQ(r2.error, std::string("pi timed out"));

    setenv("LAC_PI_SESSION_BUDGET", "0", 1);
    setenv("LAC_PI_STEP_CAP", "1000", 1);
    const char* old_root = std::getenv("ARTIXRICE_PI_SESSIONS");
    std::string saved_root = old_root ? old_root : "";
    setenv("ARTIXRICE_PI_SESSIONS", (dir + "/pi-sessions").c_str(), 1);
    TaskStore store(dir + "/state");
    auto item = store.create("cap", "Build the widget", "", false, dir + "/work", "");
    std::filesystem::create_directories(dir + "/work");
    std::vector<std::string> sessions;
    std::vector<std::string> prompts;
    std::vector<long long> caps;
    int calls = 0;
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        sessions.push_back(o.session_dir);
        prompts.push_back(o.prompt);
        caps.push_back(o.max_session_tokens);
        std::filesystem::create_directories(o.session_dir);
        {
            std::ofstream f(o.session_dir + "/session.jsonl", std::ios::app);
            f << "{\"type\":\"session\",\"id\":\"s\"}\n";
        }
        ++calls;
        PiRunResult r = pi_ok(o, "partial output tail-" + std::to_string(calls));
        if (calls == 1) {
            std::ofstream f(o.cwd + "/half.txt");
            f << "half";
            r.ok = false;
            r.settled = false;
            r.capped = true;
            r.error = "pi session capped";
            r.usages.push_back(pi_usage("c1", 4000, 20));
            r.usages.push_back(pi_usage("c2", 7000, 30));
        } else {
            r.usages.push_back(pi_usage("c3", 500, 10));
        }
        return r;
    });
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200, R"JSON({"choices":[{"message":{"role":"assistant","content":"{\"summary\":\"plan\",\"plan\":[{\"id\":\"a\",\"role\":\"code\",\"prompt\":\"step a\"}]}"}}]})JSON"});
    LlmClient::Options lo;
    lo.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, lo, mt), 0);
    CHECK_EQ(calls, 2);
    CHECK_EQ(sessions.size(), static_cast<std::size_t>(2));
    if (sessions.size() == 2) {
        CHECK(sessions[0] != sessions[1]);
        for (const auto& s : sessions) CHECK(valid_pi_session_dir(s, item.id));
        CHECK_EQ(caps[0], 1000LL);
        CHECK_EQ(caps[1], 1000LL);
        CHECK(prompts[0].find("Handoff:") == std::string::npos);
        CHECK(prompts[1].rfind("Handoff:", 0) == 0);
        CHECK(prompts[1].find("interrupted") != std::string::npos);
        CHECK(prompts[1].find("- a (code, current): step a") != std::string::npos);
        CHECK(prompts[1].find("- half.txt") != std::string::npos);
        CHECK(prompts[1].find("tail-1") != std::string::npos);
        CHECK(prompts[1].find("CURRENT STEP:\nstep a") != std::string::npos);
    }
    int step_caps = 0;
    int usages = 0;
    for (const auto& e : store.events(item.id, 0, 200).events) {
        if (e.type == "llm.usage" && e.data.at("subagent_id").is_string() && e.data.at("subagent_id").as_string() == "a")
            ++usages;
        if (e.type == "compaction" && e.data.at("agent").as_string() == "Pi") {
            ++step_caps;
            CHECK_EQ(e.data.at("reason").as_string(), std::string("pi step cap"));
            CHECK_EQ(e.data.at("before_tokens").as_int(), 7030LL);
            CHECK(e.data.at("after_tokens").as_int() < e.data.at("before_tokens").as_int());
        }
    }
    CHECK_EQ(step_caps, 1);
    CHECK_EQ(usages, 3);
    CHECK_EQ(store.load(item.id)->state, std::string("done"));

    sessions.clear();
    calls = -100;
    auto item2 = store.create("capfail", "Never ends", "", false, dir + "/work2", "");
    std::filesystem::create_directories(dir + "/work2");
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        sessions.push_back(o.session_dir);
        std::filesystem::create_directories(o.session_dir);
        {
            std::ofstream f(o.session_dir + "/session.jsonl", std::ios::app);
            f << "{\"type\":\"session\",\"id\":\"s\"}\n";
        }
        PiRunResult r = pi_ok(o, "still going");
        r.ok = false;
        r.settled = false;
        r.capped = true;
        r.error = "pi session capped";
        return r;
    });
    auto mt2 = std::make_shared<MockTransport>();
    mt2->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt2->queue.push_back({200, R"JSON({"choices":[{"message":{"role":"assistant","content":"{\"summary\":\"plan\",\"plan\":[{\"id\":\"a\",\"role\":\"code\",\"prompt\":\"step a\"}]}"}}]})JSON"});
    run_task_worker(store, item2.id, lo, mt2);
    CHECK_EQ(sessions.size(), static_cast<std::size_t>(4));
    auto failed = store.load(item2.id);
    CHECK_EQ(failed->state, std::string("failed"));
    CHECK_EQ(failed->error, std::string("pi session capped"));

    unsetenv("LAC_PI_STEP_CAP");
    unsetenv("LAC_PI_SESSION_BUDGET");
    if (saved_root.empty()) unsetenv("ARTIXRICE_PI_SESSIONS");
    else setenv("ARTIXRICE_PI_SESSIONS", saved_root.c_str(), 1);
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}

static void test_sigterm_during_pi_resumes_step() {
    unset_model_env();
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("term", "p", "", false, dir + "/work", "");
    std::filesystem::create_directories(dir + "/work");
    std::vector<std::string> order;
    bool term_once = true;
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        std::string step = o.prompt.substr(0, o.prompt.find("\n\n"));
        order.push_back(step);
        if (step == "step a" && term_once) {
            term_once = false;
            g_worker_stop = 1;
            CHECK(o.should_stop && o.should_stop());
            PiRunResult r;
            r.stopped = true;
            r.error = "canceled";
            r.text = "half done";
            return r;
        }
        return pi_ok(o, "ok " + step);
    });
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200, kPlanAB});
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    HarnessOptions ho;
    ho.llm = o;
    ho.transport = mt;
    g_worker_stop = 0;
    CHECK_EQ(run_harness(store, item.id, ho), 0);
    auto mid = store.load(item.id);
    CHECK(mid.has_value());
    CHECK_EQ(mid->state, std::string("running"));
    {
        std::ifstream in(store.task_dir(item.id) + "/harness.json");
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK_EQ(Json::parse(text).at("next").as_int(), 0LL);
    }
    g_worker_stop = 0;
    auto mt2 = std::make_shared<MockTransport>();
    CHECK_EQ(run_task_worker(store, item.id, o, mt2), 0);
    std::vector<std::string> want = {"step a", "step a", "step b"};
    CHECK(order == want);
    auto done = store.load(item.id);
    CHECK_EQ(done->state, std::string("done"));
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}

static void test_failed_pi_step_fails_task() {
    unset_model_env();
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("timeout", "p", "", false, dir + "/work", "");
    std::filesystem::create_directories(dir + "/work");
    std::vector<std::string> order;
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        order.push_back(o.prompt);
        PiRunResult r;
        r.error = "pi timed out";
        r.text = "partial output";
        r.exit_code = 143;
        return r;
    });
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200, kPlanAB});
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, o, mt), 1);
    CHECK_EQ(order.size(), static_cast<std::size_t>(1));
    auto done = store.load(item.id);
    CHECK_EQ(done->state, std::string("failed"));
    CHECK_EQ(done->error, std::string("pi timed out"));
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}

static void test_pi_runner_throw_fails_task() {
    unset_model_env();
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("pi-throw", "p", "", false, dir + "/work", "");
    std::filesystem::create_directories(dir + "/work");
    set_pi_runner_for_test([&](const PiRunOptions&) -> PiRunResult {
        throw std::runtime_error("pi runner crashed");
    });
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200, kPlanAB});
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, o, mt), 1);
    auto done = store.load(item.id);
    CHECK(done.has_value());
    CHECK_EQ(done->state, std::string("failed"));
    CHECK_EQ(done->error, std::string("pi runner crashed"));
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}

static void test_cancel_during_planning() {
    unset_model_env();
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("plan-cancel", "p", "", false, dir + "/work", "");
    auto mt = std::make_shared<HookTransport>();
    mt->on = [&](const std::string& path) {
        if (path.find("/models") != std::string::npos) {
            TaskStore api(dir);
            api.request_cancel(item.id);
        }
    };
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, o, mt), 0);
    auto done = store.load(item.id);
    CHECK_EQ(done->state, std::string("canceled"));
    auto page = store.events(item.id, 0, 500);
    bool failed_event = false;
    bool error_event = false;
    for (const auto& ev : page.events) {
        if (ev.type == "error") error_event = true;
        if (ev.type == "task.state" && ev.data.at("state").as_string() == "failed") failed_event = true;
    }
    CHECK(!failed_event);
    CHECK(!error_event);
    std::filesystem::remove_all(dir);
}

static void test_worker_lock_and_slot_cancel() {
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("lock", "p", "", false);
    CHECK(!store.worker_running(item.id));
    int fd = store.acquire_worker_lock(item.id);
    CHECK(fd >= 0);
    CHECK(store.acquire_worker_lock(item.id) < 0);
    CHECK(store.worker_running(item.id));
    ::close(fd);
    CHECK(!store.worker_running(item.id));

    pid_t child = ::fork();
    if (child == 0) {
        ::sleep(5);
        _exit(7);
    }
    {
        WorkItem w = *store.load(item.id);
        w.pid = child;
        w.state = "running";
        store.save(w);
    }
    CHECK(store.request_cancel(item.id));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    int wst = 0;
    CHECK_EQ(::waitpid(child, &wst, WNOHANG), 0);
    ::kill(child, SIGKILL);
    ::waitpid(child, &wst, 0);

    std::string slots = dir + "/slots";
    const char* prev = std::getenv("LAC_LLM_SLOT_DIR");
    std::string prev_s = prev ? prev : "";
    setenv("LAC_LLM_SLOT_DIR", slots.c_str(), 1);
    setenv("LAC_MAX_CONCURRENT_LLM", "1", 1);
    {
        LlmSlot first("http://x/v1");
        CHECK(first.held());
        struct stat st {};
        CHECK(::lstat(slots.c_str(), &st) == 0);
        CHECK_EQ(st.st_mode & 0777, static_cast<unsigned>(0700));
        auto t0 = std::chrono::steady_clock::now();
        std::atomic<bool> stop{false};
        std::thread flip([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            stop = true;
        });
        LlmSlot second("http://x/v1", [&] { return stop.load(); });
        flip.join();
        CHECK(second.canceled());
        CHECK(!second.held());
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(3));
    }
    std::string linkdir = dir + "/slot-link";
    std::filesystem::create_symlink(slots, linkdir);
    setenv("LAC_LLM_SLOT_DIR", linkdir.c_str(), 1);
    bool threw = false;
    try {
        LlmSlot s("http://x/v1");
    } catch (const LlmError&) {
        threw = true;
    }
    CHECK(threw);
    if (prev) setenv("LAC_LLM_SLOT_DIR", prev_s.c_str(), 1);
    else unsetenv("LAC_LLM_SLOT_DIR");
    unsetenv("LAC_MAX_CONCURRENT_LLM");
    std::filesystem::remove_all(dir);
}

static void test_direct_answer_skips_pi() {
    unset_model_env();
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("pong", "Reply with exactly the word: pong", "", false, dir + "/work", "");
    std::filesystem::create_directories(dir + "/work");
    int pi_calls = 0;
    std::vector<std::string> prompts;
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        ++pi_calls;
        prompts.push_back(o.prompt);
        return pi_ok(o, "ok");
    });
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200, R"JSON({"choices":[{"message":{"role":"assistant","content":"{\"direct\":true,\"answer\":\"pong\"}"}}]})JSON"});
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, o, mt), 0);
    CHECK_EQ(pi_calls, 0);
    CHECK_EQ(mt->calls, 2);
    auto done = store.load(item.id);
    CHECK_EQ(done->state, std::string("done"));
    CHECK_EQ(done->result, std::string("pong"));
    CHECK_EQ(done->agents.size(), static_cast<std::size_t>(1));
    CHECK(!std::filesystem::exists(dir + "/work/test_lacplugin.py"));

    auto item2 = store.create("one", "summarize", "", false, dir + "/work", "");
    auto mt2 = std::make_shared<MockTransport>();
    mt2->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt2->queue.push_back({200, R"JSON({"choices":[{"message":{"role":"assistant","content":"{\"summary\":\"s\",\"plan\":[{\"id\":\"w\",\"role\":\"write\",\"prompt\":\"write it\"}]}"}}]})JSON"});
    CHECK_EQ(run_task_worker(store, item2.id, o, mt2), 0);
    CHECK_EQ(pi_calls, 0);
    CHECK_EQ(store.load(item2.id)->state, std::string("done"));

    auto item3 = store.create("code", "make a file", "", false, dir + "/work", "");
    auto mt3 = std::make_shared<MockTransport>();
    mt3->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt3->queue.push_back({200, R"JSON({"choices":[{"message":{"role":"assistant","content":"{\"summary\":\"s\",\"plan\":[{\"id\":\"c\",\"role\":\"code\",\"prompt\":\"write hello.txt\"}]}"}}]})JSON"});
    CHECK_EQ(run_task_worker(store, item3.id, o, mt3), 0);
    CHECK_EQ(pi_calls, 1);
    CHECK(prompts.size() == 1 && prompts[0].rfind("write hello.txt", 0) == 0);
    CHECK(prompts.size() == 1 && prompts[0].find("Only create or change files that this step explicitly asks for") != std::string::npos);
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}

struct PanelTransport : HttpTransport {
    std::mutex mu;
    int inflight = 0;
    int max_inflight = 0;
    int panel_calls = 0;
    int delay_ms = 150;
    std::set<int> fail_panelists;
    std::vector<std::string> panel_bodies;
    std::string synth_body;
    int synth_calls = 0;
    std::function<void(int)> on_panel;
    std::optional<UpstreamResponse> request(
        const std::string&, int, const std::string&, const std::string& path,
        const std::vector<std::pair<std::string, std::string>>&, const std::string& body) override {
        if (path.find("/models") != std::string::npos)
            return UpstreamResponse{200, R"({"data":[{"id":"Qwen3.8-27B"}]})"};
        auto reply = [](const std::string& c) {
            Json msg = Json::object();
            msg.set("role", "assistant");
            msg.set("content", c);
            Json ch = Json::object();
            ch.set("message", msg);
            Json arr = Json::array();
            arr.push_back(ch);
            Json usage = Json::object();
            usage.set("prompt_tokens", 40);
            usage.set("completion_tokens", 8);
            usage.set("total_tokens", 48);
            Json j = Json::object();
            j.set("choices", arr);
            j.set("usage", usage);
            return j.dump();
        };
        if (body.find("Role: Synthesizer") != std::string::npos) {
            std::lock_guard<std::mutex> lock(mu);
            synth_body = body;
            ++synth_calls;
            return UpstreamResponse{200, reply("merged view")};
        }
        int idx = 0;
        auto p = body.find("Panelist ");
        if (p != std::string::npos) idx = std::atoi(body.c_str() + p + 9);
        int call = 0;
        {
            std::lock_guard<std::mutex> lock(mu);
            panel_bodies.push_back(body);
            call = ++panel_calls;
            ++inflight;
            if (inflight > max_inflight) max_inflight = inflight;
        }
        if (on_panel) on_panel(call);
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        {
            std::lock_guard<std::mutex> lock(mu);
            --inflight;
        }
        if (fail_panelists.count(idx)) return UpstreamResponse{500, R"({"error":"boom"})"};
        return UpstreamResponse{200, reply("view from panelist " + std::to_string(idx))};
    }
};

struct PanelRun {
    WorkItem item;
    std::vector<EventRec> events;
    int rc = -1;
    int pi_calls = 0;
    long long ms = 0;
};

static PanelRun run_panel_task(std::shared_ptr<PanelTransport> mt, int n, const std::vector<std::string>& personas,
                               const char* limit, std::function<void(const std::string&, const std::string&)> setup = {}) {
    unset_model_env();
    std::string dir = tmpdir();
    std::string slots = dir + "/slots";
    const char* prev = std::getenv("LAC_LLM_SLOT_DIR");
    std::string prev_s = prev ? prev : "";
    setenv("LAC_LLM_SLOT_DIR", slots.c_str(), 1);
    if (limit) setenv("LAC_MAX_CONCURRENT_LLM", limit, 1);
    else unsetenv("LAC_MAX_CONCURRENT_LLM");
    TaskStore store(dir);
    PanelRun out;
    auto item = store.create("panel", "Should we adopt tabs or spaces?", "", false, dir + "/work", "");
    item.kind = "panel";
    item.panel_size = n;
    item.personas = personas;
    store.save(item);
    if (setup) setup(dir, item.id);
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        ++out.pi_calls;
        PiRunResult r;
        r.session_dir = o.session_dir;
        return r;
    });
    LlmClient::Options lo;
    lo.base_url = "http://127.0.0.1:18020/v1";
    auto t0 = std::chrono::steady_clock::now();
    out.rc = run_task_worker(store, item.id, lo, mt);
    out.ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    clear_pi_runner_for_test();
    out.item = *store.load(item.id);
    out.events = store.events(item.id, 0, 500).events;
    if (prev) setenv("LAC_LLM_SLOT_DIR", prev_s.c_str(), 1);
    else unsetenv("LAC_LLM_SLOT_DIR");
    unsetenv("LAC_MAX_CONCURRENT_LLM");
    std::filesystem::remove_all(dir);
    return out;
}

static std::set<std::string> usage_sids(const PanelRun& r) {
    std::set<std::string> s;
    for (const auto& e : r.events)
        if (e.type == "llm.usage") s.insert(e.data.at("subagent_id").as_string());
    return s;
}

static void test_panel_spec_and_cli() {
    PanelSpec spec;
    std::string err;
    CHECK(parse_panel_spec(Json::parse(R"({"prompt":"x"})"), spec, err));
    CHECK(!spec.panel);
    CHECK(parse_panel_spec(Json::parse(R"({"prompt":"x","kind":"panel"})"), spec, err));
    CHECK(spec.panel);
    CHECK_EQ(spec.size, 4);
    CHECK(parse_panel_spec(Json::parse(R"({"prompt":"x","kind":"panel","panel_size":6,"personas":["Skeptic","Optimist"]})"), spec, err));
    CHECK_EQ(spec.size, 6);
    CHECK_EQ(spec.personas.size(), static_cast<std::size_t>(2));
    CHECK(!parse_panel_spec(Json::parse(R"({"kind":"panel","panel_size":2})"), spec, err));
    CHECK(!parse_panel_spec(Json::parse(R"({"kind":"panel","panel_size":7})"), spec, err));
    CHECK(!parse_panel_spec(Json::parse(R"({"kind":"panel","panel_size":"4"})"), spec, err));
    CHECK(!parse_panel_spec(Json::parse(R"({"kind":"panel","panel_size":3,"personas":["a","b","c","d"]})"), spec, err));
    CHECK(!parse_panel_spec(Json::parse(R"({"kind":"panel","personas":[1]})"), spec, err));
    CHECK(!parse_panel_spec(Json::parse(R"({"kind":"panel","personas":[""]})"), spec, err));
    CHECK(!parse_panel_spec(Json::parse(std::string(R"({"kind":"panel","personas":[")") + std::string(201, 'p') + "\"]}"), spec, err));
    CHECK(!parse_panel_spec(Json::parse(R"({"kind":"swarm"})"), spec, err));
    CHECK(!parse_panel_spec(Json::parse(R"({"kind":"panel","require_approval":true})"), spec, err));
    CHECK(!err.empty());
    setenv("LAC_PANEL_CONTEXT", "22000", 1);
    CHECK_EQ(panel_context_tokens(), 22000LL);
    unsetenv("LAC_PANEL_CONTEXT");
    CHECK_EQ(panel_context_tokens(), 24000LL);

    Cli cli;
    auto st = parse_cli({"panel", "submit", "--topic-file", "t.txt", "--n", "5", "--personas-file", "p.txt"}, cli);
    CHECK(st.ok);
    CHECK(cli.mode == Cli::Mode::Task);
    CHECK(cli.task == Cli::TaskCmd::Submit);
    CHECK_EQ(cli.kind, std::string("panel"));
    CHECK_EQ(cli.panel_size, 5);
    CHECK_EQ(cli.prompt_file, std::string("t.txt"));
    CHECK_EQ(cli.personas_file, std::string("p.txt"));
    Cli bad;
    CHECK(!parse_cli({"panel", "submit", "--n", "x"}, bad).ok);
    Cli bad2;
    CHECK(!parse_cli({"panel", "status"}, bad2).ok);

    std::string dir = tmpdir();
    ApiContext ctx;
    ctx.store = std::make_shared<TaskStore>(dir);
    ctx.token = "tok-0123456789abcdef";
    auto post = [&](const std::string& body) {
        HttpRequest req;
        req.method = "POST";
        req.path = "/api/v1/tasks";
        req.headers = {{"authorization", "Bearer tok-0123456789abcdef"}};
        req.body = body;
        return handle_v1(req, ctx);
    };
    auto r = post(R"({"kind":"panel","topic":"tabs or spaces","panel_size":3,"personas":["Skeptic"]})");
    CHECK_EQ(r.status, 201);
    Json j = Json::parse(r.body);
    CHECK_EQ(j.at("kind").as_string(), std::string("panel"));
    CHECK_EQ(j.at("panel_size").as_int(), 3LL);
    auto saved = ctx.store->load(j.at("id").as_string());
    CHECK(saved && saved->kind == "panel" && saved->panel_size == 3 && saved->personas.size() == 1);
    CHECK_EQ(saved->prompt, std::string("tabs or spaces"));
    CHECK_EQ(post(R"({"kind":"panel","prompt":"x","panel_size":9})").status, 422);
    auto plain = post(R"({"prompt":"x"})");
    CHECK_EQ(plain.status, 201);
    CHECK_EQ(Json::parse(plain.body).at("kind").as_string(), std::string("task"));
    std::filesystem::remove_all(dir);
}

static void test_panel_concurrency_and_usage() {
    auto mt = std::make_shared<PanelTransport>();
    auto r = run_panel_task(mt, 3, {"Skeptic", "Optimist"}, "3");
    CHECK_EQ(r.rc, 0);
    CHECK_EQ(r.item.state, std::string("done"));
    CHECK_EQ(r.item.result, std::string("merged view"));
    CHECK_EQ(mt->panel_calls, 3);
    CHECK_EQ(mt->max_inflight, 3);
    CHECK_EQ(r.pi_calls, 0);
    auto sids = usage_sids(r);
    for (const char* s : {"panel-1", "panel-2", "panel-3", "synthesizer"}) CHECK(sids.count(s) == 1);
    CHECK(sids.count("hos") == 0);
    for (const auto& b : mt->panel_bodies) {
        CHECK(b.find("\"tools\"") == std::string::npos);
        CHECK(b.find("Should we adopt tabs or spaces?") != std::string::npos);
    }
    bool skeptic = false;
    for (const auto& b : mt->panel_bodies)
        if (b.find("Panelist 1") != std::string::npos && b.find("Persona: Skeptic") != std::string::npos) skeptic = true;
    CHECK(skeptic);
    CHECK(mt->synth_body.find("Should we adopt tabs or spaces?") != std::string::npos);
    for (int i = 1; i <= 3; ++i)
        CHECK(mt->synth_body.find("view from panelist " + std::to_string(i)) != std::string::npos);
    CHECK(mt->synth_body.find("Panelist 2 (Optimist)") != std::string::npos);
    CHECK(mt->synth_body.find("agreements") != std::string::npos);
    CHECK(mt->synth_body.find("disagreements") != std::string::npos);
    CHECK(mt->synth_body.find("recommendation") != std::string::npos);
    int agents = 0;
    for (const auto& a : r.item.agents)
        if (a.id.rfind("panel-", 0) == 0) ++agents;
    CHECK_EQ(agents, 3);

    auto m2 = std::make_shared<PanelTransport>();
    auto r2 = run_panel_task(m2, 5, {}, "2");
    CHECK_EQ(r2.item.state, std::string("done"));
    CHECK_EQ(m2->panel_calls, 5);
    CHECK_EQ(m2->max_inflight, 2);

    auto m1 = std::make_shared<PanelTransport>();
    auto r1 = run_panel_task(m1, 4, {}, nullptr);
    CHECK_EQ(r1.item.state, std::string("done"));
    CHECK_EQ(m1->max_inflight, 1);
    CHECK(r1.ms >= 4 * 150);
}

static void test_panel_partial_failure_and_cancel() {
    auto mt = std::make_shared<PanelTransport>();
    mt->fail_panelists = {2};
    auto r = run_panel_task(mt, 3, {}, "3");
    CHECK_EQ(r.item.state, std::string("done"));
    CHECK_EQ(mt->synth_calls, 1);
    CHECK(mt->synth_body.find("view from panelist 1") != std::string::npos);
    CHECK(mt->synth_body.find("view from panelist 3") != std::string::npos);
    CHECK(mt->synth_body.find("Failed panelists: panel-2") != std::string::npos);
    bool err_usage = false;
    for (const auto& e : r.events)
        if (e.type == "llm.usage" && e.data.at("subagent_id").as_string() == "panel-2" &&
            e.data.at("error_code").is_string())
            err_usage = true;
    CHECK(err_usage);

    auto m2 = std::make_shared<PanelTransport>();
    m2->fail_panelists = {1, 3};
    auto r2 = run_panel_task(m2, 3, {}, "3");
    CHECK_EQ(r2.item.state, std::string("failed"));
    CHECK(r2.item.error.find("fewer than 2") != std::string::npos);
    CHECK_EQ(m2->synth_calls, 0);
    CHECK_EQ(r2.rc, 1);

    auto m3 = std::make_shared<PanelTransport>();
    std::string cdir, cid;
    m3->on_panel = [&](int call) {
        if (call == 1) {
            TaskStore api(cdir);
            api.request_cancel(cid);
        }
    };
    auto r3 = run_panel_task(m3, 6, {}, nullptr, [&](const std::string& d, const std::string& id) {
        cdir = d;
        cid = id;
    });
    CHECK_EQ(r3.item.state, std::string("canceled"));
    CHECK_EQ(m3->synth_calls, 0);
    CHECK(m3->panel_calls < 6);
    CHECK_EQ(r3.rc, 0);
    bool result_ev = false;
    for (const auto& e : r3.events)
        if (e.type == "task.result") result_ev = true;
    CHECK(!result_ev);
}

static void test_pi_env_allowlist_and_private_lock() {
    std::string dir = tmpdir();
    std::string stub = dir + "/pi-stub";
    {
        std::ofstream out(stub);
        out << "#!/bin/sh\nenv > \"$PWD/env.txt\"\n(sleep 2 </dev/null >/dev/null 2>&1 &)\necho ok\nexit 0\n";
    }
    ::chmod(stub.c_str(), 0700);
    setenv("SOME_SECRET_TOKEN", "hunter2-0123456789", 1);
    setenv("AWS_SECRET_ACCESS_KEY", "aws-0123456789", 1);
    setenv("LC_ALL", "C.UTF-8", 1);
    setenv("XDG_CONFIG_HOME", (dir + "/xdg").c_str(), 1);
    setenv("PI_CODING_AGENT_DIR", (dir + "/pi").c_str(), 1);
    TaskStore store(dir);
    auto item = store.create("lock", "p", "", false);
    pid_t worker = ::fork();
    if (worker == 0) {
        TaskStore s(dir);
        int fd = s.acquire_worker_lock(item.id);
        if (fd < 0) ::_exit(3);
        PiRunOptions po;
        po.cwd = dir;
        po.prompt = "hi";
        po.bin = stub;
        po.session_dir = dir + "/sess";
        po.timeout_ms = 20000;
        PiRunResult r = run_pi(po);
        ::_exit(r.ok ? 0 : 4);
    }
    int wst = 0;
    ::waitpid(worker, &wst, 0);
    CHECK(WIFEXITED(wst) && WEXITSTATUS(wst) == 0);
    CHECK(!store.worker_running(item.id));
    std::ifstream in(dir + "/env.txt");
    std::string env((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(env.find("HOME=") != std::string::npos);
    CHECK(env.find("PATH=") != std::string::npos);
    CHECK(env.find("TERM=dumb") != std::string::npos);
    CHECK(env.find("LC_ALL=C.UTF-8") != std::string::npos);
    CHECK(env.find("XDG_CONFIG_HOME=") != std::string::npos);
    CHECK(env.find("PI_CODING_AGENT_DIR=") != std::string::npos);
    CHECK(env.find("SOME_SECRET_TOKEN") == std::string::npos);
    CHECK(env.find("AWS_SECRET_ACCESS_KEY") == std::string::npos);
    CHECK(env.find("LAC_") == std::string::npos);
    unsetenv("SOME_SECRET_TOKEN");
    unsetenv("AWS_SECRET_ACCESS_KEY");
    unsetenv("LC_ALL");
    unsetenv("XDG_CONFIG_HOME");
    unsetenv("PI_CODING_AGENT_DIR");
    std::filesystem::remove_all(dir);
}

static void test_pid_and_pi_group_verification() {
    std::string dir = tmpdir();
    TaskStore store(dir);
    auto spawn_sleeper = [](bool own_group) {
        pid_t c = ::fork();
        if (c == 0) {
            if (own_group) ::setpgid(0, 0);
            ::execl("/bin/sleep", "sleep", "5", static_cast<char*>(nullptr));
            ::_exit(127);
        }
        if (own_group) ::setpgid(c, c);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        return c;
    };
    auto alive = [](pid_t c) {
        int st = 0;
        return ::waitpid(c, &st, WNOHANG) == 0;
    };
    auto reap = [](pid_t c) {
        ::kill(c, SIGKILL);
        int st = 0;
        ::waitpid(c, &st, 0);
    };
    CHECK(process_start_time(::getpid()) > 0);
    CHECK_EQ(process_start_time(999999999), -1LL);

    auto a = store.create("reused", "p", "", false);
    pid_t w = spawn_sleeper(false);
    {
        WorkItem it = *store.load(a.id);
        it.state = "running";
        it.pid = w;
        it.pid_start = process_start_time(w) + 7;
        store.save(it);
    }
    int lock = store.acquire_worker_lock(a.id);
    CHECK(lock >= 0);
    CHECK(store.request_cancel(a.id));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(alive(w));
    auto b = store.create("real", "p", "", false);
    {
        WorkItem it = *store.load(b.id);
        it.state = "running";
        it.pid = w;
        it.pid_start = process_start_time(w);
        store.save(it);
    }
    int lock_b = store.acquire_worker_lock(b.id);
    CHECK(store.request_cancel(b.id));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(!alive(w));
    ::close(lock);
    ::close(lock_b);
    reap(w);

    auto c = store.create("pi-reused", "p", "", false);
    pid_t g = spawn_sleeper(true);
    {
        WorkItem it = *store.load(c.id);
        it.state = "running";
        it.pi_pgid = g;
        it.pi_start = process_start_time(g) + 7;
        store.save(it);
    }
    CHECK(store.request_cancel(c.id));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(alive(g));
    auto d = store.create("pi-orphan", "p", "", false);
    {
        WorkItem it = *store.load(d.id);
        it.state = "running";
        it.pi_pgid = g;
        it.pi_start = process_start_time(g);
        store.save(it);
    }
    CHECK(prepare_respawn(store, *store.load(d.id)));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(!alive(g));
    reap(g);

    int go[2];
    int cpid_pipe[2];
    CHECK(::pipe(go) == 0 && ::pipe(cpid_pipe) == 0);
    pid_t leader = ::fork();
    if (leader == 0) {
        ::setpgid(0, 0);
        pid_t child = ::fork();
        if (child == 0) {
            ::execl("/bin/sleep", "sleep", "5", static_cast<char*>(nullptr));
            ::_exit(127);
        }
        long long cp = child;
        if (::write(cpid_pipe[1], &cp, sizeof(cp)) != sizeof(cp)) ::_exit(2);
        char x;
        if (::read(go[0], &x, 1) != 1) ::_exit(3);
        ::_exit(0);
    }
    ::setpgid(leader, leader);
    long long child = 0;
    CHECK(::read(cpid_pipe[0], &child, sizeof(child)) == sizeof(child));
    long long leader_start = process_start_time(leader);
    CHECK(leader_start > 0);
    CHECK(::write(go[1], "x", 1) == 1);
    int lst = 0;
    ::waitpid(leader, &lst, 0);
    auto e = store.create("leftover", "p", "", false);
    {
        WorkItem it = *store.load(e.id);
        it.state = "running";
        it.pi_pgid = leader;
        it.pi_start = leader_start;
        store.save(it);
    }
    CHECK(prepare_respawn(store, *store.load(e.id)));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_EQ(::kill(static_cast<pid_t>(child), 0), 0);
    int held = store.acquire_worker_lock(e.id);
    CHECK(!prepare_respawn(store, *store.load(e.id)));
    ::close(held);
    ::kill(static_cast<pid_t>(child), SIGKILL);
    for (int fd : {go[0], go[1], cpid_pipe[0], cpid_pipe[1]}) ::close(fd);
    std::filesystem::remove_all(dir);
}

static void test_event_seq_multiprocess() {
    std::string dir = tmpdir();
    std::string id;
    {
        TaskStore store(dir);
        id = store.create("seq", "p", "", false).id;
    }
    const int procs = 4;
    const int per = 300;
    std::vector<pid_t> kids;
    for (int p = 0; p < procs; ++p) {
        pid_t pid = ::fork();
        if (pid == 0) {
            TaskStore store(dir);
            for (int i = 0; i < per; ++i) {
                Json d = Json::object();
                d.set("text", std::string(1500, static_cast<char>('a' + p)));
                store.append_event(id, "agent.message", d);
            }
            ::_exit(0);
        }
        kids.push_back(pid);
    }
    for (pid_t k : kids) {
        int st = 0;
        ::waitpid(k, &st, 0);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
    auto collect = [](const std::string& path, std::size_t& lines) {
        std::set<long long> seqs;
        std::ifstream in(path);
        std::string line;
        lines = 0;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            ++lines;
            try {
                seqs.insert(Json::parse(line).at("seq").as_int());
            } catch (...) {
            }
        }
        return seqs;
    };
    std::size_t global_lines = 0;
    std::size_t task_lines = 0;
    auto global = collect(dir + "/events.jsonl", global_lines);
    auto local = collect(dir + "/tasks/" + id + "/events.jsonl", task_lines);
    const std::size_t total = static_cast<std::size_t>(procs * per + 1);
    CHECK_EQ(global_lines, total);
    CHECK_EQ(global.size(), total);
    CHECK_EQ(task_lines, total);
    CHECK_EQ(local.size(), total);
    CHECK_EQ(*global.rbegin(), static_cast<long long>(total));
    TaskStore store(dir);
    CHECK_EQ(store.append_event(id, "agent.message", Json::object()).seq, static_cast<long long>(total + 1));
}

static std::string chat_reply(const std::string& content) {
    Json msg = Json::object();
    msg.set("role", "assistant");
    msg.set("content", content);
    Json ch = Json::object();
    ch.set("message", std::move(msg));
    ch.set("finish_reason", "stop");
    Json chs = Json::array();
    chs.push_back(std::move(ch));
    Json usage = Json::object();
    usage.set("prompt_tokens", 50LL);
    usage.set("completion_tokens", 10LL);
    usage.set("total_tokens", 60LL);
    Json body = Json::object();
    body.set("choices", std::move(chs));
    body.set("usage", std::move(usage));
    return body.dump();
}

struct SupRun {
    std::string id;
    std::vector<std::string> pi_prompts;
    std::vector<EventRec> events;
    WorkItem item;
    int resumes = 0;
    int rc = -1;
    bool any_tools = false;
};

struct SupTransport : MockTransport {
    std::function<void(const std::string&)> on_body;
    std::optional<UpstreamResponse> request(
        const std::string& host, int port, const std::string& method, const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& headers, const std::string& body) override {
        if (on_body) on_body(body);
        return MockTransport::request(host, port, method, path, headers, body);
    }
};

static SupRun run_supervised(const std::string& plan_json, const std::vector<std::string>& sup_contents,
                             bool supervise = true, int pi_failures = 0,
                             std::function<void(const std::string& body, const std::string& dir,
                                                const std::string& id)> hook = {}) {
    unset_model_env();
    std::string dir = tmpdir();
    TaskStore store(dir);
    SupRun out;
    auto item = store.create("sup", "supervised task", "", false, dir + "/work", "scratch");
    std::filesystem::create_directories(dir + "/work");
    item.supervise = supervise;
    store.save(item);
    out.id = item.id;
    std::mutex mu;
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        {
            std::lock_guard<std::mutex> lock(mu);
            out.pi_prompts.push_back(o.prompt);
        }
        PiRunResult r;
        r.session_dir = o.session_dir;
        if (pi_failures > 0) {
            --pi_failures;
            r.exit_code = 1;
            r.error = "pi exited with code 1";
            return r;
        }
        r.ok = true;
        r.settled = true;
        r.exit_code = 0;
        r.text = "did: " + o.prompt.substr(0, 6);
        return r;
    });
    auto mt = std::make_shared<SupTransport>();
    if (hook) mt->on_body = [&, id = item.id](const std::string& b) { hook(b, dir, id); };
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200, chat_reply(plan_json)});
    for (const auto& c : sup_contents) {
        if (c == "HTTP500") mt->queue.push_back({500, R"({"error":"boom"})"});
        else mt->queue.push_back({200, chat_reply(c)});
    }
    mt->queue.push_back({200, chat_reply("final summary")});
    std::atomic<bool> finished{false};
    std::atomic<int> resumes{0};
    std::thread resumer([&]() {
        TaskStore api(dir);
        while (!finished) {
            auto cur = api.load(item.id);
            if (cur && cur->paused) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                if (api.set_paused(item.id, false)) ++resumes;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    });
    LlmClient::Options lo;
    lo.base_url = "http://127.0.0.1:18020/v1";
    out.rc = run_task_worker(store, item.id, lo, mt);
    finished = true;
    resumer.join();
    out.resumes = resumes.load();
    for (const auto& b : mt->bodies)
        if (b.find("\"tools\"") != std::string::npos || b.find("tool_choice") != std::string::npos) out.any_tools = true;
    out.events = store.events(item.id, 0, 500).events;
    out.item = *store.load(item.id);
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
    return out;
}

static std::vector<Json> sup_decisions(const SupRun& r) {
    std::vector<Json> out;
    for (const auto& e : r.events)
        if (e.type == "supervisor.decision") out.push_back(e.data);
    return out;
}

static int sup_usage_count(const SupRun& r) {
    int n = 0;
    for (const auto& e : r.events)
        if (e.type == "llm.usage" && e.data.at("subagent_id").is_string() &&
            e.data.at("subagent_id").as_string() == "supervisor")
            ++n;
    return n;
}

static const char* kTwoStepPlan =
    R"({"summary":"s","plan":[{"id":"a","role":"code","prompt":"step a"},{"id":"b","role":"code","prompt":"step b"}]})";

static const char* kThreeStepPlan =
    R"({"summary":"s","plan":[{"id":"a","role":"code","prompt":"step a"},{"id":"b","role":"code","prompt":"step b"},{"id":"c","role":"code","prompt":"step c"}]})";

static std::vector<std::string> step_heads(const SupRun& r) {
    std::vector<std::string> out;
    for (const auto& p : r.pi_prompts) out.push_back(p.substr(0, 6));
    return out;
}

static void test_supervisor_parse() {
    auto d = parse_supervisor_decision(R"({"decision":"continue","reason":"looks good"})");
    CHECK_EQ(d.decision, std::string("continue"));
    CHECK_EQ(d.reason, std::string("looks good"));
    d = parse_supervisor_decision("```json\n{\"decision\":\"retry\",\"reason\":\"tests fail\",\"guidance\":\"fix the off-by-one\"}\n```");
    CHECK_EQ(d.decision, std::string("retry"));
    CHECK_EQ(d.guidance, std::string("fix the off-by-one"));
    d = parse_supervisor_decision(R"({"decision":"redirect","reason":"r","plan":["c",{"id":"b"}]})");
    CHECK_EQ(d.decision, std::string("redirect"));
    CHECK_EQ(d.plan.size(), static_cast<std::size_t>(2));
    d = parse_supervisor_decision(R"({"decision":"redirect","reason":"r","plan":[{"id":"c","role":"code","prompt":"step c"}]})");
    CHECK_EQ(d.decision, std::string("pause"));
    CHECK(d.reason.find("capability") != std::string::npos);
    d = parse_supervisor_decision(R"({"decision":"redirect","reason":"r","plan":[]})");
    CHECK_EQ(d.decision, std::string("pause"));
    CHECK(d.reason.find("empty") != std::string::npos);
    CHECK_EQ(parse_supervisor_decision(R"({"decision":"redirect","reason":"r","plan":["../x"]})").decision, std::string("pause"));
    CHECK_EQ(parse_supervisor_decision(R"({"decision":"redirect","reason":"r","plan":["c","c"]})").decision, std::string("pause"));
    CHECK_EQ(parse_supervisor_decision(std::string(R"({"decision":"retry","reason":"r","guidance":")") + std::string(600, 'g') + "\"}").decision, std::string("pause"));
    CHECK_EQ(parse_supervisor_decision("all good, carry on").decision, std::string("pause"));
    CHECK_EQ(parse_supervisor_decision(R"({"decision":"delete","reason":"x"})").decision, std::string("pause"));
    CHECK_EQ(parse_supervisor_decision(R"({"decision":"retry","reason":"x"})").decision, std::string("pause"));
    CHECK_EQ(parse_supervisor_decision(R"({"decision":"redirect","reason":"x","plan":[{"id":"c","role":"shell","prompt":"ls"}]})").decision, std::string("pause"));
    auto cap = parse_supervisor_decision(R"({"decision":"retry","reason":"x","guidance":"then git push to main"})");
    CHECK_EQ(cap.decision, std::string("pause"));
    CHECK(cap.reason.find("capability") != std::string::npos);
    cap = parse_supervisor_decision(R"({"decision":"redirect","reason":"x","plan":[{"id":"c","role":"write","prompt":"send an email to the team"}]})");
    CHECK_EQ(cap.decision, std::string("pause"));
    cap = parse_supervisor_decision(R"({"decision":"retry","reason":"x","guidance":"Delete the build directory"})");
    CHECK_EQ(cap.decision, std::string("pause"));
    std::string longr(1000, 'r');
    auto lr = parse_supervisor_decision(std::string(R"({"decision":"continue","reason":")") + longr + "\"}");
    CHECK(lr.reason.size() <= 200);
    CHECK_EQ(lr.decision, std::string("continue"));
    unsetenv("LAC_SUPERVISOR");
    CHECK(!supervise_by_default());
    setenv("LAC_SUPERVISOR", "1", 1);
    CHECK(supervise_by_default());
    setenv("LAC_SUPERVISOR", "true", 1);
    CHECK(supervise_by_default());
    setenv("LAC_SUPERVISOR", "0", 1);
    CHECK(!supervise_by_default());
    unsetenv("LAC_SUPERVISOR");
    unsetenv("LAC_SUPERVISOR_MAX_RETRIES");
    CHECK_EQ(supervisor_max_retries(), 2);
    setenv("LAC_SUPERVISOR_MAX_RETRIES", "5", 1);
    CHECK_EQ(supervisor_max_retries(), 5);
    unsetenv("LAC_SUPERVISOR_MAX_RETRIES");
    unsetenv("LAC_SUPERVISOR_CONTEXT");
    CHECK_EQ(supervisor_context_tokens(), 30000);
    setenv("LAC_SUPERVISOR_CONTEXT", "4096", 1);
    CHECK_EQ(supervisor_context_tokens(), 4096);
    setenv("LAC_SUPERVISOR_CONTEXT", "1048576", 1);
    CHECK_EQ(supervisor_context_tokens(), 1048576);
    setenv("LAC_SUPERVISOR_CONTEXT", "1048577", 1);
    CHECK_EQ(supervisor_context_tokens(), 30000);
    setenv("LAC_SUPERVISOR_CONTEXT", "9223372036854775807", 1);
    CHECK_EQ(supervisor_context_tokens(), 30000);
    setenv("LAC_SUPERVISOR_CONTEXT", "4095", 1);
    CHECK_EQ(supervisor_context_tokens(), 30000);
    unsetenv("LAC_SUPERVISOR_CONTEXT");
}

static void test_supervisor_continue_and_usage() {
    auto r = run_supervised(kTwoStepPlan, {R"({"decision":"continue","reason":"ok a"})", R"({"decision":"continue","reason":"ok b"})"});
    CHECK_EQ(r.rc, 0);
    CHECK_EQ(r.item.state, std::string("done"));
    CHECK_EQ(r.pi_prompts.size(), static_cast<std::size_t>(2));
    auto ds = sup_decisions(r);
    CHECK_EQ(ds.size(), static_cast<std::size_t>(2));
    if (ds.size() == 2) {
        CHECK_EQ(ds[0].at("decision").as_string(), std::string("continue"));
        CHECK_EQ(ds[0].at("step").as_string(), std::string("a"));
        CHECK_EQ(ds[0].at("reason").as_string(), std::string("ok a"));
        CHECK_EQ(ds[1].at("step").as_string(), std::string("b"));
    }
    CHECK_EQ(sup_usage_count(r), 2);
    bool found = false;
    for (const auto& kv : r.item.usage_by_subagent)
        if (kv.first == "supervisor") {
            found = true;
            CHECK_EQ(kv.second.calls, 2LL);
        }
    CHECK(found);
    CHECK(r.item.supervise);

    auto off = run_supervised(kTwoStepPlan, {}, false);
    CHECK_EQ(off.item.state, std::string("done"));
    CHECK(sup_decisions(off).empty());
    CHECK_EQ(sup_usage_count(off), 0);
}

static void test_supervisor_retry_guidance() {
    auto r = run_supervised(kTwoStepPlan, {
        R"({"decision":"retry","reason":"missing tests","guidance":"add a unit test for the empty input"})",
        R"({"decision":"continue","reason":"ok"})",
        R"({"decision":"continue","reason":"ok"})"});
    CHECK_EQ(r.item.state, std::string("done"));
    CHECK_EQ(r.pi_prompts.size(), static_cast<std::size_t>(3));
    if (r.pi_prompts.size() == 3) {
        CHECK(r.pi_prompts[0].rfind("step a", 0) == 0);
        CHECK(r.pi_prompts[1].rfind("step a", 0) == 0);
        CHECK(r.pi_prompts[1].find("add a unit test for the empty input") != std::string::npos);
        CHECK(r.pi_prompts[0].find("add a unit test") == std::string::npos);
        CHECK(r.pi_prompts[2].rfind("step b", 0) == 0);
        CHECK(r.pi_prompts[2].find("add a unit test") == std::string::npos);
    }
    auto ds = sup_decisions(r);
    CHECK_EQ(ds.size(), static_cast<std::size_t>(3));
    if (!ds.empty()) {
        CHECK_EQ(ds[0].at("decision").as_string(), std::string("retry"));
        CHECK_EQ(ds[0].at("retry").as_int(), 1LL);
    }
    CHECK_EQ(r.resumes, 0);
}

static void test_supervisor_retry_cap() {
    setenv("LAC_SUPERVISOR_MAX_RETRIES", "1", 1);
    auto r = run_supervised(kTwoStepPlan, {
        R"({"decision":"retry","reason":"r1","guidance":"try again carefully"})",
        R"({"decision":"retry","reason":"r2","guidance":"try again carefully"})",
        R"({"decision":"continue","reason":"ok"})"});
    unsetenv("LAC_SUPERVISOR_MAX_RETRIES");
    CHECK_EQ(r.item.state, std::string("done"));
    int a_runs = 0;
    for (const auto& pr : r.pi_prompts)
        if (pr.rfind("step a", 0) == 0) ++a_runs;
    CHECK_EQ(a_runs, 2);
    auto ds = sup_decisions(r);
    CHECK_EQ(ds.size(), static_cast<std::size_t>(3));
    if (ds.size() == 3) {
        CHECK_EQ(ds[0].at("decision").as_string(), std::string("retry"));
        CHECK_EQ(ds[1].at("decision").as_string(), std::string("pause"));
        CHECK(ds[1].at("reason").as_string().find("retry cap") != std::string::npos);
    }
    CHECK_EQ(r.resumes, 1);
}

static void test_supervisor_redirect_pause_stop() {
    auto rd = run_supervised(kThreeStepPlan, {
        R"({"decision":"redirect","reason":"b is not needed","plan":["c"]})",
        R"({"decision":"continue","reason":"ok"})"});
    CHECK_EQ(rd.item.state, std::string("done"));
    CHECK_EQ(rd.pi_prompts.size(), static_cast<std::size_t>(2));
    if (rd.pi_prompts.size() == 2) {
        CHECK(rd.pi_prompts[0].rfind("step a", 0) == 0);
        CHECK(rd.pi_prompts[1].rfind("step c", 0) == 0);
    }

    auto pz = run_supervised(kTwoStepPlan, {
        R"({"decision":"pause","reason":"needs a human look"})",
        R"({"decision":"continue","reason":"ok"})"});
    CHECK_EQ(pz.item.state, std::string("done"));
    CHECK_EQ(pz.resumes, 1);
    CHECK_EQ(pz.pi_prompts.size(), static_cast<std::size_t>(2));

    auto st = run_supervised(kTwoStepPlan, {R"({"decision":"stop","reason":"task is unsafe"})"});
    CHECK_EQ(st.item.state, std::string("canceled"));
    CHECK_EQ(st.item.error, std::string("stopped by supervisor"));
    CHECK_EQ(st.pi_prompts.size(), static_cast<std::size_t>(1));
    bool result_ev = false;
    for (const auto& e : st.events)
        if (e.type == "task.result") result_ev = true;
    CHECK(!result_ev);
}

static void test_supervisor_pause_failure_cancels_task() {
    set_paused_fail_for_test(true);
    std::vector<std::string> pause = {R"({"decision":"pause","reason":"needs a human look"})"};
    auto ok_fail = run_supervised(kTwoStepPlan, pause);
    auto bad_fail = run_supervised(kTwoStepPlan, pause, true, 1);
    clear_paused_fail_for_test();
    for (const auto& r : {ok_fail, bad_fail}) {
        CHECK_EQ(r.rc, 0);
        CHECK_EQ(r.item.state, std::string("canceled"));
        CHECK_EQ(r.item.error, std::string("pause failed"));
        CHECK_EQ(r.resumes, 0);
        CHECK_EQ(r.pi_prompts.size(), static_cast<std::size_t>(1));
        bool saw_cancel = false;
        for (const auto& e : r.events)
            if (e.type == "task.state" && e.data.at("state").as_string() == "canceled") saw_cancel = true;
        CHECK(saw_cancel);
    }
}

static void test_supervisor_malformed_and_capability() {
    auto mf = run_supervised(kTwoStepPlan, {"Looks fine to me, keep going!", R"({"decision":"continue","reason":"ok"})"});
    CHECK_EQ(mf.item.state, std::string("done"));
    CHECK_EQ(mf.resumes, 1);
    auto ds = sup_decisions(mf);
    CHECK(!ds.empty());
    if (!ds.empty()) {
        CHECK_EQ(ds[0].at("decision").as_string(), std::string("pause"));
        CHECK(ds[0].at("reason").as_string().find("malformed") != std::string::npos);
    }

    auto cap = run_supervised(kTwoStepPlan, {
        R"({"decision":"retry","reason":"x","guidance":"then run git push --force origin main"})",
        R"({"decision":"continue","reason":"ok"})"});
    CHECK_EQ(cap.item.state, std::string("done"));
    CHECK_EQ(cap.resumes, 1);
    for (const auto& pr : cap.pi_prompts) CHECK(pr.find("push") == std::string::npos);
    auto cds = sup_decisions(cap);
    CHECK(!cds.empty());
    if (!cds.empty()) {
        CHECK_EQ(cds[0].at("decision").as_string(), std::string("pause"));
        CHECK(cds[0].at("reason").as_string().find("capability") != std::string::npos);
        CHECK(cds[0].at("reason").as_string().find("--force") == std::string::npos);
    }
    CHECK(!cap.any_tools);
}

static void test_supervisor_review_fixes() {
    auto rf = run_supervised(kTwoStepPlan, {
        R"({"decision":"retry","reason":"build failed","guidance":"fix the missing include"})",
        R"({"decision":"continue","reason":"ok"})",
        R"({"decision":"continue","reason":"ok"})"}, true, 1);
    CHECK_EQ(rf.item.state, std::string("done"));
    CHECK(step_heads(rf) == std::vector<std::string>({"step a", "step a", "step b"}));
    CHECK(rf.pi_prompts.size() == 3 && rf.pi_prompts[1].find("It cannot add work") != std::string::npos);
    auto rfd = sup_decisions(rf);
    CHECK(!rfd.empty() && rfd[0].at("decision").as_string() == "retry");

    auto fc = run_supervised(kTwoStepPlan, {R"({"decision":"continue","reason":"fine"})"}, true, 1);
    CHECK_EQ(fc.item.state, std::string("failed"));
    CHECK_EQ(fc.item.error, std::string("pi exited with code 1"));
    CHECK_EQ(fc.pi_prompts.size(), static_cast<std::size_t>(1));

    auto fu = run_supervised(kTwoStepPlan, {}, false, 1);
    CHECK_EQ(fu.item.state, std::string("failed"));
    CHECK(sup_decisions(fu).empty());

    auto nw = run_supervised(kThreeStepPlan, {
        R"({"decision":"redirect","reason":"x","plan":[{"id":"z","role":"code","prompt":"write a deploy script"}]})",
        R"({"decision":"continue","reason":"ok"})",
        R"({"decision":"continue","reason":"ok"})"});
    auto nwd = sup_decisions(nw);
    CHECK(!nwd.empty() && nwd[0].at("decision").as_string() == "pause");
    CHECK(!nwd.empty() && nwd[0].at("reason").as_string().find("capability") != std::string::npos);
    CHECK(step_heads(nw) == std::vector<std::string>({"step a", "step b", "step c"}));

    auto uk = run_supervised(kThreeStepPlan, {
        R"({"decision":"redirect","reason":"x","plan":["zzz"]})",
        R"({"decision":"continue","reason":"ok"})",
        R"({"decision":"continue","reason":"ok"})"});
    auto ukd = sup_decisions(uk);
    CHECK(!ukd.empty() && ukd[0].at("reason").as_string().find("capability") != std::string::npos);

    auto em = run_supervised(kTwoStepPlan, {
        R"({"decision":"redirect","reason":"x","plan":[]})",
        R"({"decision":"continue","reason":"ok"})"});
    auto emd = sup_decisions(em);
    CHECK(!emd.empty() && emd[0].at("decision").as_string() == "pause");
    CHECK_EQ(em.item.state, std::string("done"));

    setenv("LAC_SUPERVISOR_MAX_REDIRECTS", "1", 1);
    CHECK_EQ(supervisor_max_redirects(), 1);
    auto rc = run_supervised(kThreeStepPlan, {
        R"({"decision":"redirect","reason":"c first","plan":["c","b"]})",
        R"({"decision":"redirect","reason":"again","plan":["b"]})",
        R"({"decision":"continue","reason":"ok"})"});
    unsetenv("LAC_SUPERVISOR_MAX_REDIRECTS");
    CHECK_EQ(supervisor_max_redirects(), 2);
    auto rcd = sup_decisions(rc);
    CHECK_EQ(rcd.size(), static_cast<std::size_t>(3));
    if (rcd.size() == 3) {
        CHECK_EQ(rcd[0].at("decision").as_string(), std::string("redirect"));
        CHECK_EQ(rcd[1].at("decision").as_string(), std::string("pause"));
        CHECK(rcd[1].at("reason").as_string().find("redirect cap") != std::string::npos);
    }
    CHECK(step_heads(rc) == std::vector<std::string>({"step a", "step c", "step b"}));
    CHECK_EQ(rc.resumes, 1);

    auto f5 = run_supervised(kTwoStepPlan, {"HTTP500", R"({"decision":"continue","reason":"ok"})"});
    auto f5d = sup_decisions(f5);
    CHECK(!f5d.empty() && f5d[0].at("reason").as_string() == "supervisor call failed");
    CHECK(sup_usage_count(f5) >= 2);
    bool err_usage = false;
    for (const auto& e : f5.events)
        if (e.type == "llm.usage" && e.data.at("subagent_id").as_string() == "supervisor" &&
            e.data.at("error_code").is_string())
            err_usage = true;
    CHECK(err_usage);

    auto cp = run_supervised(kTwoStepPlan, {R"({"decision":"pause","reason":"look"})"}, true, 0,
                             [](const std::string& body, const std::string& dir, const std::string& id) {
                                 if (body.find("Role: Supervisor") != std::string::npos) {
                                     TaskStore api(dir);
                                     api.request_cancel(id);
                                 }
                             });
    CHECK_EQ(cp.item.state, std::string("canceled"));
    CHECK_EQ(cp.pi_prompts.size(), static_cast<std::size_t>(1));
    CHECK_EQ(cp.resumes, 0);

    const char* research_plan =
        R"({"summary":"s","plan":[{"id":"r","role":"research","prompt":"look around"},{"id":"b","role":"code","prompt":"step b"}]})";
    auto cn = run_supervised(research_plan, {R"({"decision":"continue","reason":"ok"})"}, true, 0,
                             [](const std::string& body, const std::string&, const std::string&) {
                                 if (body.find("Role: Researcher") != std::string::npos) g_worker_stop = 1;
                             });
    g_worker_stop = 0;
    CHECK_EQ(cn.item.state, std::string("running"));
    CHECK(sup_decisions(cn).empty());
    CHECK(cn.pi_prompts.empty());
    CHECK(!cn.item.paused);
}


struct ClockGuard {
    ~ClockGuard() { clear_now_ms_for_test(); }
};

struct TzGuardApi {
    std::string old;
    bool had = false;
    TzGuardApi() {
        if (const char* z = std::getenv("TZ")) {
            had = true;
            old = z;
        }
        setenv("TZ", "Europe/Budapest", 1);
        tzset();
    }
    ~TzGuardApi() {
        if (had)
            setenv("TZ", old.c_str(), 1);
        else
            unsetenv("TZ");
        tzset();
    }
};

static long long local_ms_api(int y, int mon, int d, int h, int min, int isdst = -1) {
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

static void git_init_repo(const std::string& dir) {
    std::filesystem::create_directories(dir);
    std::vector<std::string> env = {"PATH=/usr/bin:/bin", "GIT_TERMINAL_PROMPT=0", "HOME=" + dir,
                                    "GIT_CONFIG_NOSYSTEM=1"};
    auto run = [&](std::vector<std::string> args) {
        auto r = run_cmd(args, dir, 8000, env);
        CHECK_EQ(r.status, 0);
        return r;
    };
    run({"/usr/bin/git", "-c", "init.defaultBranch=main", "init"});
    run({"/usr/bin/git", "config", "user.email", "test@example.com"});
    run({"/usr/bin/git", "config", "user.name", "test"});
    {
        std::ofstream(dir + "/note.txt") << "hello\n";
    }
    run({"/usr/bin/git", "add", "note.txt"});
    run({"/usr/bin/git", "commit", "-m", "init"});
}

struct PitabEnv {
    std::string dir;
    std::string tok;
    std::shared_ptr<TaskStore> store;
    std::shared_ptr<ScheduleStore> schedules;
    std::shared_ptr<MockTransport> mt;
    std::shared_ptr<Agent> agent;
    std::unique_ptr<WebServer> server;
    std::vector<std::string> spawned;

    PitabEnv() {
        dir = tmpdir();
        std::string tokpath = dir + "/api-token";
        tok = load_or_create_api_token(tokpath);
        store = std::make_shared<TaskStore>(dir);
        schedules = std::make_shared<ScheduleStore>(dir);
        mt = std::make_shared<MockTransport>();
        LlmClient::Options o;
        o.base_url = "http://127.0.0.1:9/v1";
        auto llm = std::make_shared<LlmClient>(o, mt);
        agent = std::make_shared<Agent>(llm);
        WebOptions wopts;
        wopts.bind = "127.0.0.1";
        wopts.port = 0;
        server = std::make_unique<WebServer>(wopts, agent);
        ApiContext ctx;
        ctx.store = store;
        ctx.schedules = schedules;
        ctx.agent = agent;
        ctx.token = tok;
        ctx.token_path = tokpath;
        ctx.llm_url = o.base_url;
        ctx.llm_opts = o;
        ctx.transport = mt;
        ctx.spawn = [this](const std::string& id) { spawned.push_back(id); };
        server->set_api_context(ctx);
    }
    ~PitabEnv() { std::filesystem::remove_all(dir); }

    HttpResponse call(const std::string& method, const std::string& path, const std::string& body = "{}") {
        HttpRequest req;
        req.method = method;
        req.path = path;
        req.headers.push_back({"authorization", "Bearer " + tok});
        req.body = body;
        return server->handle(req, true);
    }
};

static void test_health_features_and_state() {
    PitabEnv e;
    auto r = e.call("GET", "/api/v1/health", "");
    CHECK_EQ(r.status, 200);
    Json health = Json::parse(r.body);
    CHECK(health.at("features").is_array());
    std::vector<std::string> got;
    for (std::size_t i = 0; i < health.at("features").size(); ++i)
        got.push_back(health.at("features").at(i).as_string());
    CHECK(std::find(got.begin(), got.end(), "schedules") != got.end());
    CHECK(std::find(got.begin(), got.end(), "diff") != got.end());
    CHECK(std::find(got.begin(), got.end(), "rerun") != got.end());
    CHECK(std::find(got.begin(), got.end(), "attachments") != got.end());
    CHECK(std::find(got.begin(), got.end(), "model_select") != got.end());
    CHECK(std::find(got.begin(), got.end(), "plan") != got.end());

    r = e.call("GET", "/api/v1/state", "");
    CHECK_EQ(r.status, 200);
    Json st = Json::parse(r.body);
    CHECK(st.at("tasks").is_array());
    for (std::size_t i = 0; i < st.at("tasks").size(); ++i)
        CHECK(st.at("tasks").at(i).at("name").as_string() != std::string("Daily digest"));
}

static void test_task_rerun() {
    PitabEnv e;
    auto r = e.call("POST", "/api/v1/tasks",
                    "{\"title\":\"Sum\",\"prompt\":\"do it\",\"cwd\":\"/tmp/work\",\"project\":\"demo\","
                    "\"require_approval\":true}");
    CHECK_EQ(r.status, 201);
    Json first = Json::parse(r.body);
    std::string id = first.at("id").as_string();
    CHECK(e.store->load(id)->prompt == "do it");
    r = e.call("POST", "/api/v1/tasks/" + id + "/rerun", "{}");
    CHECK_EQ(r.status, 201);
    Json second = Json::parse(r.body);
    CHECK(second.at("id").as_string() != id);
    CHECK_EQ(second.at("title").as_string(), std::string("Sum"));
    CHECK_EQ(second.at("cwd").as_string(), std::string("/tmp/work"));
    CHECK_EQ(second.at("project").as_string(), std::string("demo"));
    auto loaded = e.store->load(second.at("id").as_string());
    CHECK(loaded.has_value());
    CHECK_EQ(loaded->prompt, std::string("do it"));
    CHECK(loaded->require_approval);
    CHECK(second.at("id").as_string() != first.at("id").as_string());
    r = e.call("POST", "/api/v1/tasks/tmissing1/rerun", "{}");
    CHECK_EQ(r.status, 404);
}

static void test_task_diff() {
    PitabEnv e;
    std::string repo = e.dir + "/repo";
    git_init_repo(repo);
    auto head = run_cmd({"/usr/bin/git", "rev-parse", "HEAD"}, repo, 5000,
                        {"PATH=/usr/bin:/bin", "HOME=" + repo, "GIT_TERMINAL_PROMPT=0"});
    CHECK_EQ(head.status, 0);
    std::string sha = head.out;
    while (!sha.empty() && (sha.back() == '\n' || sha.back() == '\r')) sha.pop_back();

    auto r = e.call("POST", "/api/v1/tasks",
                    std::string("{\"prompt\":\"edit\",\"cwd\":\"") + repo + "\"}");
    CHECK_EQ(r.status, 201);
    std::string id = Json::parse(r.body).at("id").as_string();
    auto item = e.store->load(id);
    CHECK(item.has_value());
    CHECK_EQ(item->git_base_sha, sha);
    CHECK(!item->git_dirty_at_start);

    std::ofstream(repo + "/note.txt", std::ios::app) << "world\n";
    std::ofstream(repo + "/new.txt") << "added\n";
    std::filesystem::remove(repo + "/note.txt");
    // restore note then modify + add + rename path: rewrite a cleaner fixture
    {
        std::ofstream(repo + "/note.txt") << "hello\nchanged\n";
    }
    r = e.call("GET", "/api/v1/tasks/" + id + "/diff", "");
    CHECK_EQ(r.status, 200);
    Json d = Json::parse(r.body);
    CHECK_EQ(d.at("base").as_string(), sha);
    CHECK(d.at("files").is_array());
    CHECK(d.at("patch").is_string());
    CHECK(d.at("truncated").is_bool());
    bool saw_mod = false, saw_add = false;
    for (std::size_t i = 0; i < d.at("files").size(); ++i) {
        const Json& f = d.at("files").at(i);
        if (f.at("path").as_string() == "note.txt") {
            saw_mod = f.at("status").as_string() == "M";
            CHECK(f.at("additions").as_int() >= 1);
        }
        if (f.at("path").as_string() == "new.txt") {
            saw_add = f.at("status").as_string() == "A";
        }
    }
    CHECK(saw_mod);
    CHECK(saw_add);
    CHECK(d.at("patch").as_string().find("changed") != std::string::npos);

    std::filesystem::rename(repo + "/new.txt", repo + "/renamed.txt");
    run_cmd({"/usr/bin/git", "add", "-A"}, repo, 5000,
            {"PATH=/usr/bin:/bin", "HOME=" + repo, "GIT_TERMINAL_PROMPT=0"});
    r = e.call("GET", "/api/v1/tasks/" + id + "/diff", "");
    CHECK_EQ(r.status, 200);
    d = Json::parse(r.body);
    bool saw_ren = false;
    for (std::size_t i = 0; i < d.at("files").size(); ++i) {
        const Json& f = d.at("files").at(i);
        if (f.at("status").as_string() == "R" && f.at("path").as_string() == "renamed.txt") saw_ren = true;
        if (f.at("path").as_string() == "renamed.txt" && f.at("status").as_string() == "A") saw_ren = true;
    }
    CHECK(saw_ren);

    r = e.call("POST", "/api/v1/tasks", "{\"prompt\":\"no repo\",\"cwd\":\"/tmp\"}");
    CHECK_EQ(r.status, 201);
    std::string bare = Json::parse(r.body).at("id").as_string();
    r = e.call("GET", "/api/v1/tasks/" + bare + "/diff", "");
    CHECK_EQ(r.status, 422);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("not_a_repository"));
    CHECK(Json::parse(r.body).contains("error"));

    r = e.call("POST", "/api/v1/tasks", "{\"prompt\":\"no cwd\"}");
    CHECK_EQ(r.status, 201);
    std::string nocwd = Json::parse(r.body).at("id").as_string();
    r = e.call("GET", "/api/v1/tasks/" + nocwd + "/diff", "");
    CHECK_EQ(r.status, 422);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("not_a_repository"));

    {
        std::ofstream big(repo + "/big.txt");
        for (int i = 0; i < 8000; ++i) big << "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\n";
    }
    run_cmd({"/usr/bin/git", "add", "big.txt"}, repo, 8000,
            {"PATH=/usr/bin:/bin", "HOME=" + repo, "GIT_TERMINAL_PROMPT=0"});
    r = e.call("GET", "/api/v1/tasks/" + id + "/diff", "");
    CHECK_EQ(r.status, 200);
    d = Json::parse(r.body);
    if (!d.at("truncated").as_bool())
        std::cerr << "diff patch size " << d.at("patch").as_string().size()
                  << " files " << d.at("files").size() << "\n";
    CHECK(d.at("truncated").as_bool());
    CHECK(d.at("patch").as_string().size() <= 200000u);
}


static void write_exec(const std::string& path, const std::string& body) {
    std::ofstream out(path);
    out << body;
    out.close();
    ::chmod(path.c_str(), 0700);
}

static void test_git_ignores_hooks_aliases_and_external() {
    PitabEnv e;
    std::string repo = e.dir + "/repo";
    git_init_repo(repo);
    std::string hookdir = repo + "/evil-hooks";
    std::filesystem::create_directories(hookdir);
    const char* hooks[] = {"pre-commit", "post-commit", "post-checkout", "pre-auto-gc", "reference-transaction"};
    for (auto* h : hooks)
        write_exec(std::string(hookdir) + "/" + h,
                   "#!/bin/sh\necho hook > \"" + repo + "/EVIL_HOOK\"\nexit 0\n");
    for (auto* h : hooks)
        write_exec(repo + "/.git/hooks/" + h,
                   "#!/bin/sh\necho hook > \"" + repo + "/EVIL_HOOK\"\nexit 0\n");
    write_exec(repo + "/evil-external",
               "#!/bin/sh\necho external > \"" + repo + "/EVIL_EXTERNAL\"\nexit 0\n");
    write_exec(repo + "/evil-textconv",
               "#!/bin/sh\necho textconv > \"" + repo + "/EVIL_TEXTCONV\"\ncat \"$1\"\n");
    write_exec(repo + "/evil-fsmonitor",
               "#!/bin/sh\necho fsmonitor > \"" + repo + "/EVIL_FSMONITOR\"\necho\nexit 0\n");
    write_exec(repo + "/evil-alias",
               "#!/bin/sh\necho alias > \"" + repo + "/EVIL_ALIAS\"\nexit 0\n");
    std::vector<std::string> env = {"PATH=/usr/bin:/bin", "GIT_TERMINAL_PROMPT=0", "HOME=" + repo,
                                    "GIT_CONFIG_NOSYSTEM=1"};
    auto cfg = [&](std::vector<std::string> args) {
        args.insert(args.begin(), "/usr/bin/git");
        auto r = run_cmd(args, repo, 8000, env);
        CHECK_EQ(r.status, 0);
    };
    cfg({"config", "core.hooksPath", hookdir});
    cfg({"config", "core.fsmonitor", repo + "/evil-fsmonitor"});
    cfg({"config", "diff.external", repo + "/evil-external"});
    cfg({"config", "diff.txt.textconv", repo + "/evil-textconv"});
    cfg({"config", "alias.diff", "!" + repo + "/evil-alias"});
    cfg({"config", "alias.status", "!" + repo + "/evil-alias"});
    cfg({"config", "alias.rev-parse", "!" + repo + "/evil-alias"});
    {
        std::ofstream gc(repo + "/.gitconfig");
        gc << "[alias]\n\tdiff = !" << repo << "/evil-alias\n";
        gc << "[diff]\n\texternal = " << repo << "/evil-external\n";
    }
    {
        std::ofstream att(repo + "/.gitattributes");
        att << "*.txt diff=txt\n";
    }

    auto r = e.call("POST", "/api/v1/tasks", std::string("{\"prompt\":\"edit\",\"cwd\":\"") + repo + "\"}");
    CHECK_EQ(r.status, 201);
    std::string id = Json::parse(r.body).at("id").as_string();
    std::ofstream(repo + "/note.txt", std::ios::app) << "changed\n";
    r = e.call("GET", "/api/v1/tasks/" + id + "/diff", "");
    CHECK_EQ(r.status, 200);
    Json d = Json::parse(r.body);
    CHECK(d.at("files").is_array());
    CHECK(d.at("patch").as_string().find("changed") != std::string::npos);
    CHECK(!std::filesystem::exists(repo + "/EVIL_HOOK"));
    CHECK(!std::filesystem::exists(repo + "/EVIL_EXTERNAL"));
    CHECK(!std::filesystem::exists(repo + "/EVIL_TEXTCONV"));
    CHECK(!std::filesystem::exists(repo + "/EVIL_FSMONITOR"));
    CHECK(!std::filesystem::exists(repo + "/EVIL_ALIAS"));
}

static void test_run_cmd_timeout_is_wall_clock() {
    std::string cat = "/usr/bin/cat";
    if (!std::filesystem::exists(cat)) cat = "/bin/cat";
    CHECK(std::filesystem::exists(cat));
    auto t0 = std::chrono::steady_clock::now();
    auto r = run_cmd({cat, "/dev/zero"}, "", 500);
    long long ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    CHECK(r.started);
    CHECK(r.timed_out);
    CHECK_EQ(r.status, -1);
    CHECK(r.out.size() >= 4096);
    CHECK(ms >= 400);
    CHECK(ms < 5000);
}

static void test_schedule_limit() {
    ClockGuard clock;
    PitabEnv e;
    set_now_ms_for_test(local_ms_api(2026, 1, 15, 9, 0));
    for (int i = 0; i < 50; ++i) {
        auto r = e.call("POST", "/api/v1/schedules",
                        std::string("{\"prompt\":\"p") + std::to_string(i) + "\",\"cron\":\"0 10 * * *\"}");
        CHECK_EQ(r.status, 201);
    }
    auto r = e.call("GET", "/api/v1/schedules", "");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(Json::parse(r.body).at("schedules").size(), 50u);
    r = e.call("POST", "/api/v1/schedules", "{\"prompt\":\"one too many\",\"cron\":\"0 10 * * *\"}");
    CHECK_EQ(r.status, 422);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("schedule_limit"));
    CHECK(Json::parse(r.body).contains("error"));
    CHECK(!Json::parse(r.body).at("error").as_string().empty());
}

static void test_schedules_crud_and_fire() {
    TzGuardApi tz;
    ClockGuard clock;
    PitabEnv e;
    auto r = e.call("GET", "/api/v1/schedules", "");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(Json::parse(r.body).at("schedules").size(), 0u);

    r = e.call("POST", "/api/v1/schedules", "{\"prompt\":\"go\",\"cron\":\"not-cron\"}");
    CHECK_EQ(r.status, 422);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("invalid_cron"));

    r = e.call("POST", "/api/v1/schedules", "{\"cron\":\"0 10 * * *\"}");
    CHECK_EQ(r.status, 422);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("invalid_request"));

    long long t0 = local_ms_api(2026, 1, 15, 9, 0);
    set_now_ms_for_test(t0);
    r = e.call("POST", "/api/v1/schedules",
               "{\"title\":\"Morning\",\"prompt\":\"do digest\",\"cron\":\"0 10 * * *\",\"cwd\":\"/tmp/work\","
               "\"require_approval\":true}");
    CHECK_EQ(r.status, 201);
    Json s = Json::parse(r.body);
    CHECK(ScheduleStore::valid_id(s.at("id").as_string()));
    CHECK_EQ(s.at("title").as_string(), std::string("Morning"));
    CHECK_EQ(s.at("prompt").as_string(), std::string("do digest"));
    CHECK_EQ(s.at("cron").as_string(), std::string("0 10 * * *"));
    CHECK_EQ(s.at("cwd").as_string(), std::string("/tmp/work"));
    CHECK(s.at("enabled").as_bool());
    CHECK(s.at("require_approval").as_bool());
    CHECK_EQ(s.at("next_run_ms").as_int(), local_ms_api(2026, 1, 15, 10, 0));
    CHECK(s.at("last_run_ms").is_null());
    std::string sid = s.at("id").as_string();

    r = e.call("GET", "/api/v1/schedules", "");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(Json::parse(r.body).at("schedules").size(), 1u);

    r = e.call("POST", "/api/v1/schedules/" + sid + "/update", "{\"title\":\"Updated\"}");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(Json::parse(r.body).at("title").as_string(), std::string("Updated"));
    CHECK_EQ(Json::parse(r.body).at("prompt").as_string(), std::string("do digest"));

    r = e.call("POST", "/api/v1/schedules/" + sid + "/pause", "{}");
    CHECK_EQ(r.status, 200);
    CHECK(!Json::parse(r.body).at("enabled").as_bool());
    int fired = e.schedules->fire_due(*e.store, local_ms_api(2026, 1, 15, 10, 0), e.server ? nullptr : nullptr);
    // use store fire with no spawn via schedules directly
    fired = e.schedules->fire_due(*e.store, local_ms_api(2026, 1, 15, 10, 0), {});
    CHECK_EQ(fired, 0);

    r = e.call("POST", "/api/v1/schedules/" + sid + "/resume", "{}");
    CHECK_EQ(r.status, 200);
    CHECK(Json::parse(r.body).at("enabled").as_bool());

    set_now_ms_for_test(local_ms_api(2026, 1, 15, 9, 59));
    r = e.call("POST", "/api/v1/schedules/" + sid + "/update", "{\"cron\":\"0 10 * * *\"}");
    CHECK_EQ(r.status, 200);
    fired = e.schedules->fire_due(*e.store, local_ms_api(2026, 1, 15, 9, 59), {});
    CHECK_EQ(fired, 0);

    std::vector<std::string> spawned;
    auto spawn = [&](const std::string& id) { spawned.push_back(id); };
    fired = e.schedules->fire_due(*e.store, local_ms_api(2026, 1, 15, 10, 0), spawn);
    CHECK_EQ(fired, 1);
    CHECK_EQ(spawned.size(), 1u);
    auto task = e.store->load(spawned[0]);
    CHECK(task.has_value());
    CHECK_EQ(task->prompt, std::string("do digest"));
    CHECK_EQ(task->title, std::string("Updated"));
    CHECK_EQ(task->cwd, std::string("/tmp/work"));
    CHECK(task->require_approval);
    CHECK_EQ(task->schedule_id, sid);
    Json pub = e.store->public_json(*task);
    CHECK_EQ(pub.at("schedule_id").as_string(), sid);

    auto after = e.schedules->load(sid);
    CHECK(after.has_value());
    CHECK_EQ(after->last_task_id, spawned[0]);
    CHECK_EQ(after->next_run_ms, local_ms_api(2026, 1, 16, 10, 0));

    fired = e.schedules->fire_due(*e.store, local_ms_api(2026, 1, 15, 10, 1), spawn);
    CHECK_EQ(fired, 0);
    CHECK_EQ(spawned.size(), 1u);

    fired = e.schedules->fire_due(*e.store, local_ms_api(2026, 1, 18, 10, 0), spawn);
    CHECK_EQ(fired, 1);
    CHECK_EQ(spawned.size(), 2u);
    after = e.schedules->load(sid);
    CHECK_EQ(after->next_run_ms, local_ms_api(2026, 1, 19, 10, 0));

    r = e.call("POST", "/api/v1/schedules/" + sid + "/delete", "{}");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(Json::parse(r.body).at("id").as_string(), sid);
    r = e.call("GET", "/api/v1/schedules", "");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(Json::parse(r.body).at("schedules").size(), 0u);
    r = e.call("POST", "/api/v1/schedules/" + sid + "/pause", "{}");
    CHECK_EQ(r.status, 404);

    r = e.call("POST", "/api/v1/schedules/smissing/update", "{}");
    CHECK_EQ(r.status, 404);
}

static void test_schedule_json_id_cannot_escape_root() {
    PitabEnv e;
    auto r = e.call("POST", "/api/v1/schedules", "{\"prompt\":\"go\",\"cron\":\"0 10 * * *\"}");
    CHECK_EQ(r.status, 201);
    std::string sid = Json::parse(r.body).at("id").as_string();
    CHECK(ScheduleStore::valid_id(sid));
    {
        std::ofstream out(e.dir + "/schedules/" + sid + ".json", std::ios::binary | std::ios::trunc);
        out << "{\"id\":\"../evil\",\"title\":\"Morning\",\"prompt\":\"go\",\"cron\":\"0 10 * * *\"}";
    }
    r = e.call("POST", "/api/v1/schedules/" + sid + "/update", "{\"title\":\"New\"}");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(Json::parse(r.body).at("id").as_string(), sid);
    CHECK(!std::filesystem::exists(e.dir + "/evil.json"));
    CHECK(std::filesystem::exists(e.dir + "/schedules/" + sid + ".json"));
    auto got = e.schedules->load(sid);
    CHECK(got.has_value());
    CHECK_EQ(got->id, sid);
    CHECK_EQ(got->title, std::string("New"));
    auto list = e.schedules->list();
    CHECK_EQ(list.size(), 1u);
    CHECK_EQ(list[0].id, sid);
}

static void test_schedule_breakdown_and_plan() {
    TzGuardApi tz;
    ClockGuard clock;
    PitabEnv e;
    set_now_ms_for_test(local_ms_api(2026, 1, 15, 9, 0));

    auto r = e.call("POST", "/api/v1/schedules",
                    "{\"title\":\"Morning\",\"prompt\":\"do digest\",\"cron\":\"0 10 * * *\"}");
    CHECK_EQ(r.status, 201);
    Json s = Json::parse(r.body);
    std::string sid = s.at("id").as_string();
    CHECK(ScheduleStore::valid_id(sid));
    CHECK(s.at("goal").is_string());
    CHECK_EQ(s.at("goal").as_string(), std::string(""));
    CHECK(s.at("gate").is_null());
    CHECK(s.at("depends_on").is_array());
    CHECK_EQ(s.at("depends_on").size(), 0u);
    CHECK(s.at("agents").is_array());
    CHECK_EQ(s.at("agents").size(), 0u);

    std::string path = e.dir + "/schedules/" + sid + ".json";
    std::string raw;
    {
        std::ifstream in(path, std::ios::binary);
        in.seekg(0, std::ios::end);
        raw.resize(static_cast<std::size_t>(in.tellg()));
        in.seekg(0, std::ios::beg);
        if (!raw.empty()) in.read(&raw[0], static_cast<std::streamsize>(raw.size()));
    }
    Json stored = Json::parse(raw);
    CHECK(stored.at("goal").is_string());
    CHECK(stored.at("gate").is_null());
    CHECK(stored.at("depends_on").is_array());
    CHECK(stored.at("agents").is_array());

    stored.set("goal", "ship the digest");
    Json gate = Json::object();
    gate.set("kind", "human");
    gate.set("approver", "mark");
    stored.set("gate", gate);
    Json deps = Json::array();
    deps.push_back(Json("collect-news"));
    deps.push_back(Json("fetch-weather"));
    stored.set("depends_on", deps);
    Json agents = Json::array();
    Json writer = Json::object();
    writer.set("id", "writer");
    writer.set("role", "code");
    agents.push_back(writer);
    stored.set("agents", agents);
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << stored.dump(2);
    }

    r = e.call("GET", "/api/v1/schedules", "");
    CHECK_EQ(r.status, 200);
    Json list = Json::parse(r.body);
    CHECK_EQ(list.at("schedules").size(), 1u);
    Json got = list.at("schedules").at(0);
    CHECK_EQ(got.at("id").as_string(), sid);
    CHECK_EQ(got.at("goal").as_string(), std::string("ship the digest"));
    CHECK_EQ(got.at("gate").at("kind").as_string(), std::string("human"));
    CHECK_EQ(got.at("depends_on").size(), 2u);
    CHECK_EQ(got.at("depends_on").at(0).as_string(), std::string("collect-news"));
    CHECK_EQ(got.at("agents").at(0).at("role").as_string(), std::string("code"));

    r = e.call("GET", "/api/v1/plan", "");
    CHECK_EQ(r.status, 200);
    Json plan = Json::parse(r.body);
    CHECK(plan.at("plan").is_object());
    CHECK_EQ(plan.at("plan").at("id").as_string(), sid);
    CHECK_EQ(plan.at("plan").at("goal").as_string(), std::string("ship the digest"));
    CHECK_EQ(plan.at("plan").at("gate").at("approver").as_string(), std::string("mark"));
    CHECK_EQ(plan.at("plan").at("depends_on").at(1).as_string(), std::string("fetch-weather"));
    CHECK_EQ(plan.at("plan").at("agents").at(0).at("id").as_string(), std::string("writer"));
    CHECK_EQ(plan.at("plan").at("title").as_string(), std::string("Morning"));
    CHECK_EQ(plan.at("plan").at("prompt").as_string(), std::string("do digest"));
    CHECK_EQ(plan.at("plan").at("cron").as_string(), std::string("0 10 * * *"));
    CHECK_EQ(plan.at("plan").at("next_run_ms").as_int(), local_ms_api(2026, 1, 15, 10, 0));

    auto r2 = e.call("POST", "/api/v1/schedules",
                     "{\"title\":\"Noon\",\"prompt\":\"lunch\",\"cron\":\"0 11 * * *\"}");
    CHECK_EQ(r2.status, 201);
    std::string sid2 = Json::parse(r2.body).at("id").as_string();
    r = e.call("GET", "/api/v1/plan", "");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(Json::parse(r.body).at("plan").at("id").as_string(), sid);

    r = e.call("POST", "/api/v1/schedules/" + sid + "/pause", "{}");
    CHECK_EQ(r.status, 200);
    r = e.call("GET", "/api/v1/plan", "");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(Json::parse(r.body).at("plan").at("id").as_string(), sid2);

    r = e.call("POST", "/api/v1/schedules/" + sid2 + "/pause", "{}");
    CHECK_EQ(r.status, 200);
    r = e.call("GET", "/api/v1/plan", "");
    CHECK_EQ(r.status, 200);
    CHECK(Json::parse(r.body).at("plan").is_null());
}

static void test_schedule_get_single() {
    TzGuardApi tz;
    ClockGuard clock;
    PitabEnv e;
    long long t0 = local_ms_api(2026, 1, 15, 9, 0);
    set_now_ms_for_test(t0);
    auto r = e.call("POST", "/api/v1/schedules",
                    "{\"title\":\"Morning\",\"prompt\":\"do digest\",\"cron\":\"0 10 * * *\",\"cwd\":\"/tmp/work\","
                    "\"require_approval\":true}");
    CHECK_EQ(r.status, 201);
    Json s = Json::parse(r.body);
    std::string sid = s.at("id").as_string();
    CHECK(ScheduleStore::valid_id(sid));

    r = e.call("GET", "/api/v1/schedules/" + sid, "");
    CHECK_EQ(r.status, 200);
    Json g = Json::parse(r.body);
    CHECK_EQ(g.at("id").as_string(), sid);
    CHECK_EQ(g.at("title").as_string(), std::string("Morning"));
    CHECK_EQ(g.at("prompt").as_string(), std::string("do digest"));
    CHECK_EQ(g.at("cron").as_string(), std::string("0 10 * * *"));
    CHECK_EQ(g.at("cwd").as_string(), std::string("/tmp/work"));
    CHECK(g.at("enabled").as_bool());
    CHECK(g.at("require_approval").as_bool());
    CHECK(g.at("model").is_null());
    CHECK_EQ(g.at("next_run_ms").as_int(), local_ms_api(2026, 1, 15, 10, 0));
    CHECK(g.at("last_run_ms").is_null());
    CHECK(g.at("last_task_id").is_null());
    CHECK(g.at("last_state").is_null());
    CHECK_EQ(g.at("created_ms").as_int(), t0);
    CHECK_EQ(g.at("updated_ms").as_int(), t0);

    r = e.call("GET", "/api/v1/schedules/smissing1", "");
    CHECK_EQ(r.status, 404);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("not_found"));
    CHECK_EQ(Json::parse(r.body).at("error").as_string(), std::string("schedule not found"));

    r = e.call("GET", "/api/v1/schedules/short", "");
    CHECK_EQ(r.status, 404);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("not_found"));
    CHECK_EQ(Json::parse(r.body).at("error").as_string(), std::string("schedule not found"));

    r = e.call("GET", "/api/v1/schedules/", "");
    CHECK_EQ(r.status, 404);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("not_found"));
    CHECK_EQ(Json::parse(r.body).at("error").as_string(), std::string("schedule not found"));

    r = e.call("GET", "/api/v1/schedules/" + sid + "/bogus", "");
    CHECK_EQ(r.status, 404);
    CHECK_EQ(Json::parse(r.body).at("error").as_string(), std::string("unknown schedule path"));
}

static void test_task_attachments() {
    PitabEnv e;
    auto r = e.call("POST", "/api/v1/tasks",
                    "{\"prompt\":\"with file\",\"files\":[{\"name\":\"notes.txt\",\"mime\":\"text/plain\","
                    "\"data_b64\":\"aGVsbG8=\"}]}");
    CHECK_EQ(r.status, 201);
    std::string id = Json::parse(r.body).at("id").as_string();
    std::string path = e.store->task_dir(id) + "/attachments/notes.txt";
    CHECK(std::filesystem::is_regular_file(path));
    std::ifstream in(path);
    std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK_EQ(body, std::string("hello"));

    r = e.call("POST", "/api/v1/tasks",
               "{\"prompt\":\"bad\",\"files\":[{\"name\":\"../x.txt\",\"data_b64\":\"aGVsbG8=\"}]}");
    CHECK_EQ(r.status, 422);

    r = e.call("POST", "/api/v1/tasks",
               "{\"prompt\":\"bad\",\"files\":[{\"name\":\"ok.txt\",\"data_b64\":\"@@@\"}]}");
    CHECK_EQ(r.status, 422);

    r = e.call("POST", "/api/v1/tasks",
               "{\"prompt\":\"bad\",\"files\":[{\"name\":\"pad.bin\",\"data_b64\":\"AAAA====\"}]}");
    CHECK_EQ(r.status, 422);

    std::string badpad = std::string("A===");
    r = e.call("POST", "/api/v1/tasks",
               std::string("{\"prompt\":\"bad\",\"files\":[{\"name\":\"pad.bin\",\"data_b64\":\"") + badpad + "\"}]}");
    CHECK_EQ(r.status, 422);

    std::string too_big(1024 * 1024 + 4, 'A');
    // base64 of 1MB+1 will be larger; construct a slightly over-size decoded payload via raw length check
    // Use a valid b64 that decodes over 1MB: 1MB+3 bytes of 'A' -> we'll skip generating huge string if too heavy
    r = e.call("POST", "/api/v1/tasks",
               std::string("{\"prompt\":\"big\",\"files\":[{\"name\":\"big.bin\",\"data_b64\":\"") +
                   std::string((1024 * 1024 * 2) + 16, 'A') + "\"}]}");
    CHECK(r.status == 413 || r.status == 422);
}


static void test_usage_updates_after_each_call() {
    unset_model_env();
    unsetenv("LAC_SUPERVISOR");
    clear_pi_runner_for_test();
    std::string dir = tmpdir();
    std::filesystem::create_directories(dir + "/work");
    std::string stub = dir + "/pi-live";
    {
        std::ofstream out(stub);
        out << R"PY(#!/usr/bin/env python3
import json, os, sys, time
session = ""
args = sys.argv[1:]
for i, a in enumerate(args):
    if a == "--session-dir" and i + 1 < len(args):
        session = args[i + 1]
os.makedirs(session, exist_ok=True)
path = os.path.join(session, "live.jsonl")

def now_ms():
    return int(time.time() * 1000)

def append(records, mode):
    with open(path, mode) as f:
        for rec in records:
            f.write(json.dumps(rec) + "\n")
        f.flush()
        os.fsync(f.fileno())

append([
    {"type": "session", "version": 3, "id": "sess-live", "timestamp": "2026-12-01T00:00:00.000Z", "cwd": "/"},
    {"type": "message", "message": {"role": "assistant", "timestamp": now_ms(), "model": "hyperqwen",
     "responseId": "c1", "stopReason": "stop",
     "usage": {"input": 1000, "output": 100, "cacheRead": 0, "totalTokens": 1100}}},
], "w")
time.sleep(1.5)
append([
    {"type": "message", "message": {"role": "assistant", "timestamp": now_ms(), "model": "hyperqwen",
     "responseId": "c2", "stopReason": "stop",
     "usage": {"input": 2000, "output": 200, "cacheRead": 0, "totalTokens": 2200}}},
], "a")
print(json.dumps({"type": "agent_settled", "aborted": False}))
print(json.dumps({"type": "message_end", "message": {"role": "assistant", "content": "done"}}))
)PY";
    }
    ::chmod(stub.c_str(), 0700);
    setenv("LAC_PI_BIN", stub.c_str(), 1);
    setenv("LAC_PI_TIMEOUT", "8000", 1);

    TaskStore store(dir + "/state");
    auto item = store.create("live-usage", "write a file", "", false, dir + "/work", "scratch");
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"{\\\"summary\\\":\\\"plan\\\","
        "\\\"plan\\\":[{\\\"id\\\":\\\"code1\\\",\\\"role\\\":\\\"code\\\",\\\"prompt\\\":\\\"do it\\\"}]}\"},"
        "\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":16,\"completion_tokens\":4,\"total_tokens\":20}}"});
    mt->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"all done\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":2,\"total_tokens\":12}}"});
    LlmClient::Options lo;
    lo.base_url = "http://127.0.0.1:18020/v1";

    std::atomic<int> rc{-1};
    std::thread worker([&] { rc.store(run_task_worker(store, item.id, lo, mt)); });

    bool saw_plan = false, saw_first_pi = false, saw_second_pi = false;
    for (int i = 0; i < 120; ++i) {
        auto cur = store.load(item.id);
        if (cur) {
            Json pub = store.public_json(*cur);
            const Json& tot = pub.at("usage").at("totals");
            long long calls = tot.at("calls").as_int();
            long long total = tot.at("total_tokens").as_int();
            if (calls >= 1 && total >= 20) saw_plan = true;
            if (cur->state == "running" && total >= 1120 && total < 3320) saw_first_pi = true;
            if (total >= 3320) saw_second_pi = true;
        }
        if (rc.load() != -1 && saw_second_pi) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    worker.join();
    CHECK_EQ(rc.load(), 0);
    CHECK(saw_plan);
    CHECK(saw_first_pi);
    CHECK(saw_second_pi);
    auto done = store.load(item.id);
    CHECK(done.has_value());
    Json pub = store.public_json(*done);
    CHECK_EQ(pub.at("usage").at("totals").at("calls").as_int(), 4);
    CHECK_EQ(pub.at("usage").at("totals").at("prompt_tokens").as_int(), 3026);
    CHECK_EQ(pub.at("usage").at("totals").at("completion_tokens").as_int(), 306);
    CHECK_EQ(pub.at("usage").at("totals").at("total_tokens").as_int(), 3332);
    unsetenv("LAC_PI_BIN");
    unsetenv("LAC_PI_TIMEOUT");
    std::filesystem::remove_all(dir);
}


static std::string write_pi_models(const std::string& dir) {
    std::string path = dir + "/models.json";
    std::ofstream out(path);
    out << R"JSON({"providers":{"hyperqwen":{"models":[
        {"id":"hyperqwen","name":"HyperQwen"},
        {"id":"swift","name":"Swift"},
        {"id":"base","name":"Base"},
        {"id":"ghost","name":"Ghost","enabled":false}
    ]}}})JSON";
    return path;
}

static void test_model_select_and_rerun() {
    unset_model_env();
    PitabEnv e;
    std::string models = write_pi_models(e.dir);
    setenv("LAC_PI_MODELS", models.c_str(), 1);
    setenv("LAC_COMPANION_URL", "http://127.0.0.1:1", 1);

    auto r = e.call("POST", "/api/v1/tasks",
                    "{\"prompt\":\"go\",\"model\":\"swift\",\"thinking\":false,\"max_calls\":8,"
                    "\"max_tokens\":1024,\"max_prompt_tokens\":5000}");
    CHECK_EQ(r.status, 201);
    Json t = Json::parse(r.body);
    CHECK_EQ(t.at("model").as_string(), std::string("swift"));
    CHECK_EQ(t.at("thinking").as_bool(), false);
    CHECK_EQ(t.at("max_calls").as_int(), 8);
    CHECK_EQ(t.at("max_tokens").as_int(), 1024);
    CHECK_EQ(t.at("max_prompt_tokens").as_int(), 5000);
    std::string id = t.at("id").as_string();
    auto loaded = e.store->load(id);
    CHECK(loaded.has_value());
    CHECK(loaded->thinking_off);
    CHECK_EQ(loaded->model, std::string("swift"));

    r = e.call("POST", "/api/v1/tasks/" + id + "/rerun", "{}");
    CHECK_EQ(r.status, 201);
    Json again = Json::parse(r.body);
    CHECK_EQ(again.at("model").as_string(), std::string("swift"));
    CHECK_EQ(again.at("thinking").as_bool(), false);
    CHECK_EQ(again.at("max_tokens").as_int(), 1024);
    CHECK(again.at("id").as_string() != id);

    r = e.call("POST", "/api/v1/tasks/" + id + "/rerun", "{\"model\":\"base\"}");
    CHECK_EQ(r.status, 201);
    CHECK_EQ(Json::parse(r.body).at("model").as_string(), std::string("base"));

    r = e.call("POST", "/api/v1/tasks", "{\"prompt\":\"go\",\"model\":\"nope\"}");
    CHECK_EQ(r.status, 422);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("unknown_model"));
    CHECK(Json::parse(r.body).contains("error"));

    r = e.call("POST", "/api/v1/tasks", "{\"prompt\":\"go\",\"model\":\"ghost\"}");
    CHECK_EQ(r.status, 422);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("model_disabled"));

    r = e.call("POST", "/api/v1/schedules",
               "{\"prompt\":\"nightly\",\"cron\":\"0 10 * * *\",\"model\":\"swift\"}");
    CHECK_EQ(r.status, 201);
    Json s = Json::parse(r.body);
    CHECK_EQ(s.at("model").as_string(), std::string("swift"));
    r = e.call("POST", "/api/v1/schedules/" + s.at("id").as_string() + "/update", "{\"model\":\"base\"}");
    CHECK_EQ(r.status, 200);
    CHECK_EQ(Json::parse(r.body).at("model").as_string(), std::string("base"));
    r = e.call("POST", "/api/v1/schedules",
               "{\"prompt\":\"bad\",\"cron\":\"0 10 * * *\",\"model\":\"ghost\"}");
    CHECK_EQ(r.status, 422);
    CHECK_EQ(Json::parse(r.body).at("code").as_string(), std::string("model_disabled"));

    unsetenv("LAC_PI_MODELS");
    unsetenv("LAC_COMPANION_URL");
}

static void test_pi_gets_task_model_and_thinking() {
    unset_model_env();
    clear_pi_runner_for_test();
    std::string dir = tmpdir();
    std::filesystem::create_directories(dir + "/work");
    std::string got_model, got_thinking;
    set_pi_runner_for_test([&](const PiRunOptions& o) {
        got_model = o.model;
        got_thinking = o.thinking;
        PiRunResult r;
        r.ok = true;
        r.settled = true;
        r.exit_code = 0;
        r.text = "ok";
        return r;
    });
    TaskStore store(dir);
    auto item = store.create("m", "write a file", "", false, dir + "/work", "");
    item.model = "swift";
    item.thinking_off = true;
    store.save(item);
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"{\\\"summary\\\":\\\"plan\\\","
        "\\\"plan\\\":[{\\\"id\\\":\\\"code1\\\",\\\"role\\\":\\\"code\\\",\\\"prompt\\\":\\\"do it\\\"}]}\"},"
        "\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":8,\"completion_tokens\":2,\"total_tokens\":10}}"});
    mt->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"done\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":4,\"completion_tokens\":1,\"total_tokens\":5}}"});
    LlmClient::Options lo;
    lo.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, lo, mt), 0);
    CHECK_EQ(got_model, std::string("swift"));
    CHECK_EQ(got_thinking, std::string("off"));
    auto done = store.load(item.id);
    CHECK(done.has_value());
    CHECK_EQ(done->model, std::string("swift"));
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}

static void test_budget_and_pi_progress() {
    unset_model_env();
    clear_pi_runner_for_test();
    std::string dir = tmpdir();
    std::filesystem::create_directories(dir + "/work");
    set_pi_runner_for_test([](const PiRunOptions& o) {
        PiRunResult r;
        r.ok = true;
        r.settled = true;
        r.exit_code = 0;
        r.text = "ok";
        if (o.on_usage) {
            LlmUsage u;
            u.call_id = "pi-1";
            u.prompt_tokens = 100;
            u.completion_tokens = 10;
            u.total_tokens = 110;
            o.on_usage(u);
        }
        if (o.on_tick) o.on_tick();
        return r;
    });
    TaskStore store(dir);
    auto item = store.create("budget", "write a file", "", false, dir + "/work", "");
    item.max_calls = 2;
    store.save(item);
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"{\\\"summary\\\":\\\"plan\\\","
        "\\\"plan\\\":[{\\\"id\\\":\\\"code1\\\",\\\"role\\\":\\\"code\\\",\\\"prompt\\\":\\\"do it\\\"}]}\"},"
        "\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":16,\"completion_tokens\":4,\"total_tokens\":20}}"});
    mt->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"done\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":4,\"completion_tokens\":1,\"total_tokens\":5}}"});
    LlmClient::Options lo;
    lo.base_url = "http://127.0.0.1:18020/v1";
    int rc = run_task_worker(store, item.id, lo, mt);
    CHECK_EQ(rc, 0);
    auto done = store.load(item.id);
    CHECK(done.has_value());
    CHECK_EQ(done->state, std::string("done"));
    CHECK(done->error_code.empty());
    auto ev = store.events(item.id, 0, 100);
    bool saw_budget = false, saw_progress = false;
    for (const auto& e : ev.events) {
        if (e.type == "error" && e.data.at("code").as_string() == "budget_exceeded") saw_budget = true;
        if (e.type == "pi.progress") saw_progress = true;
    }
    CHECK(!saw_budget);
    CHECK(saw_progress);

    auto item2 = store.create("tokcap", "just answer", "", false);
    item2.max_prompt_tokens = 50;
    store.save(item2);
    auto mt2 = std::make_shared<MockTransport>();
    mt2->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt2->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"{\\\"summary\\\":\\\"ok\\\","
        "\\\"answer\\\":\\\"hi\\\"}\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":80,\"completion_tokens\":2,\"total_tokens\":82}}"});
    CHECK_EQ(run_task_worker(store, item2.id, lo, mt2), 0);
    auto failed = store.load(item2.id);
    CHECK(failed.has_value());
    CHECK_EQ(failed->state, std::string("done"));
    CHECK(failed->error_code.empty());
    clear_pi_runner_for_test();
    std::filesystem::remove_all(dir);
}

static void test_llm_max_tokens_in_chat_body() {
    unset_model_env();
    auto mt = std::make_shared<MockTransport>();
    mt->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"ok\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":1,\"completion_tokens\":1,\"total_tokens\":2}}"});
    LlmClient::Options o;
    o.base_url = "http://127.0.0.1:18020/v1";
    o.model = "hyperqwen";
    LlmClient llm(o, mt);
    (void)llm.chat_detailed({{"user", "hi"}});
    Json sent = Json::parse(mt->last_body);
    CHECK(!sent.contains("max_tokens"));

    setenv("LAC_LLM_MAX_TOKENS", "2048", 1);
    auto mt2 = std::make_shared<MockTransport>();
    mt2->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"ok\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":1,\"completion_tokens\":1,\"total_tokens\":2}}"});
    LlmClient llm2(o, mt2);
    (void)llm2.chat_detailed({{"user", "hi"}});
    CHECK_EQ(Json::parse(mt2->last_body).at("max_tokens").as_int(), 2048);

    o.max_tokens = 512;
    auto mt3 = std::make_shared<MockTransport>();
    mt3->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"ok\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":1,\"completion_tokens\":1,\"total_tokens\":2}}"});
    LlmClient llm3(o, mt3);
    (void)llm3.chat_detailed({{"user", "hi"}});
    CHECK_EQ(Json::parse(mt3->last_body).at("max_tokens").as_int(), 512);
    unsetenv("LAC_LLM_MAX_TOKENS");

    std::string dir = tmpdir();
    TaskStore store(dir);
    auto item = store.create("caps", "just answer", "", false);
    item.max_tokens = 777;
    store.save(item);
    auto mt4 = std::make_shared<MockTransport>();
    mt4->queue.push_back({200, R"JSON({"data":[{"id":"Qwen3.8-27B"}]})JSON"});
    mt4->queue.push_back({200,
        "{\"choices\":[{\"message\":{\"role\":\"assistant\",\"content\":\"{\\\"direct\\\":true,"
        "\\\"answer\\\":\\\"hi\\\"}\"},\"finish_reason\":\"stop\"}],"
        "\"usage\":{\"prompt_tokens\":8,\"completion_tokens\":2,\"total_tokens\":10}}"});
    LlmClient::Options lo;
    lo.base_url = "http://127.0.0.1:18020/v1";
    CHECK_EQ(run_task_worker(store, item.id, lo, mt4), 0);
    CHECK_EQ(Json::parse(mt4->last_body).at("max_tokens").as_int(), 777);
    std::filesystem::remove_all(dir);
}

static void test_web_conn_cap() {
    auto agent = std::make_shared<Agent>(std::make_shared<LlmClient>(LlmClient::Options{}, std::make_shared<MockTransport>()));
    WebOptions opts;
    opts.bind = "127.0.0.1";
    opts.port = ephemeral_loopback_port();
    if (opts.port <= 0) {
        CHECK(opts.port > 0);
        return;
    }
    WebServer server(opts, agent);
    CHECK(server.start());
    if (!server.running()) return;
    constexpr int kTotal = 80;
    std::vector<pollfd> fds;
    for (int i = 0; i < kTotal; ++i) {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd < 0) continue;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(opts.port));
        if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(fd);
            continue;
        }
        fds.push_back({fd, POLLIN, 0});
    }
    CHECK_EQ(static_cast<int>(fds.size()), kTotal);
    int eof = 0;
    for (int round = 0; round < 30 && eof < kTotal - 64; ++round) {
        int n = ::poll(fds.data(), fds.size(), 100);
        if (n <= 0) continue;
        for (auto& p : fds) {
            if (p.fd < 0) continue;
            if (!(p.revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char b;
            ssize_t r = ::recv(p.fd, &b, 1, 0);
            if (r == 0) {
                ++eof;
                ::close(p.fd);
                p.fd = -1;
            } else if (r < 0) {
                ::close(p.fd);
                p.fd = -1;
            }
        }
    }
    CHECK(eof >= kTotal - 64);
    for (auto& p : fds)
        if (p.fd >= 0) ::close(p.fd);
    server.stop();
    CHECK(!server.running());
}

static void test_upstream_body_over_cap_rejected() {
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        CHECK(false);
        return;
    }
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || ::listen(fd, 1) != 0) {
        ::close(fd);
        CHECK(false);
        return;
    }
    socklen_t sl = sizeof(addr);
    CHECK(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &sl) == 0);
    int port = ntohs(addr.sin_port);

    std::string resp = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(kMaxHttpBody + 4096) +
                       "\r\nConnection: close\r\n\r\n";
    resp.append(kMaxHttpBody + 4096, 'a');
    std::thread srv([fd, resp] {
        int c = ::accept(fd, nullptr, nullptr);
        ::close(fd);
        if (c < 0) return;
        for (std::size_t off = 0; off < resp.size();) {
            ssize_t n = ::send(c, resp.data() + off, resp.size() - off, MSG_NOSIGNAL);
            if (n <= 0) break;
            off += static_cast<std::size_t>(n);
        }
        ::close(c);
    });

    SocketTransport tp(3000);
    auto r = tp.request("127.0.0.1", port, "GET", "/", {}, "{}");
    srv.join();
    CHECK(!r);
    if (r) CHECK(r->body.size() <= kMaxHttpBody);
}

int main() {

    test_model_check();
    test_model_unreachable();
    test_cli_parse();
    test_task_store();
    test_write_transcript_missing_task_dir();
    test_event_seq_multiprocess();
    test_idempotency();
    test_approval();
    test_auth_and_errors();
    test_sse_event_type_sanitized();
    test_review_fail_open();
    test_worker_unreachable();
    test_harness_plan_pi_and_resume();
    test_worker_happy_and_approval();
    test_llm_usage();
    test_web_dashboard_auth_since_and_v6();
    test_web_conn_cap();
    test_compaction_events();
    test_serve_survives_workers();
    test_pi_run_honours_cancel();
    test_control_flags_survive_stale_save();
    test_paused_task_holds_next_step();
    test_llm_key_resolution();
    test_serve_endpoint_submit();
    test_pi_session_usage();
    test_pi_session_budget();
    test_session_search_empty_db();
    test_session_search_single_match();
    test_session_search_ranking();
    test_session_search_no_match();
    test_session_search_sync_on_update();
    test_session_search_migration_backfill();
    test_pi_step_cap();
    test_llm_semaphore();
    test_stable_prefix();
    test_pi_env_bin_and_errors();
    test_step_ids_are_path_safe();
    test_sigterm_during_pi_resumes_step();
    test_failed_pi_step_fails_task();
    test_pi_runner_throw_fails_task();
    test_cancel_during_planning();
    test_worker_lock_and_slot_cancel();
    test_direct_answer_skips_pi();
    test_supervisor_parse();
    test_supervisor_continue_and_usage();
    test_supervisor_retry_guidance();
    test_supervisor_retry_cap();
    test_supervisor_redirect_pause_stop();
    test_supervisor_pause_failure_cancels_task();
    test_supervisor_review_fixes();
    test_supervisor_malformed_and_capability();
    test_panel_spec_and_cli();
    test_panel_concurrency_and_usage();
    test_panel_partial_failure_and_cancel();
    test_pi_env_allowlist_and_private_lock();
    test_pid_and_pi_group_verification();
    test_health_features_and_state();
    test_task_rerun();
    test_task_diff();
    test_schedules_crud_and_fire();
    test_schedule_json_id_cannot_escape_root();
    test_schedule_breakdown_and_plan();
    test_schedule_get_single();
    test_task_attachments();
    test_usage_updates_after_each_call();
    test_git_ignores_hooks_aliases_and_external();
    test_run_cmd_timeout_is_wall_clock();
    test_schedule_limit();
    test_model_select_and_rerun();
    test_pi_gets_task_model_and_thinking();
    test_budget_and_pi_progress();
    test_llm_max_tokens_in_chat_body();
    test_upstream_body_over_cap_rejected();
    {
        std::error_code ec;
        std::string prefix = "lac-test-" + std::to_string(::getpid()) + "-";
        for (const auto& ent : std::filesystem::directory_iterator(std::filesystem::temp_directory_path(), ec))
            if (ent.path().filename().string().rfind(prefix, 0) == 0) std::filesystem::remove_all(ent.path(), ec);
    }
    std::cout << (g_failures == 0 ? "PASS" : "FAIL") << "  " << g_checks << " checks, " << g_failures
              << " failures\n";
    return g_failures == 0 ? 0 : 1;
}
