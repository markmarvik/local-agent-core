#include "task_runner.hpp"

#include "agent.hpp"
#include "model_check.hpp"

#include <chrono>
#include <csignal>
#include <cstdlib>
#include <thread>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>

namespace la {

namespace {

volatile std::sig_atomic_t g_worker_stop = 0;

void on_term(int) { g_worker_stop = 1; }

void wait_unpaused(TaskStore& store, WorkItem& item) {
    while (!g_worker_stop) {
        auto fresh = store.load(item.id);
        if (!fresh) break;
        item = *fresh;
        if (item.state == "canceled" || item.state == "failed") break;
        if (!item.paused) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
}

}  // namespace

int run_task_worker(TaskStore& store, const std::string& id, LlmClient::Options opts,
                    std::shared_ptr<HttpTransport> transport) {
    std::signal(SIGTERM, on_term);
    std::signal(SIGINT, on_term);

    auto itemo = store.load(id);
    if (!itemo) return 2;
    WorkItem item = *itemo;
    if (item.state == "canceled") return 0;

    item.state = "running";
    item.started_ms = TaskStore::now_ms();
    item.updated_ms = item.started_ms;
    item.pid = ::getpid();
    store.save(item);
    Json st = Json::object();
    st.set("state", "running");
    store.append_event(id, "task.state", st);

    AgentNode head{"hos", "Head of Staff", "head_of_staff", "active"};
    item.agents = {
        head,
        {"research", "Researcher", "research", "idle"},
        {"code", "Coder", "code", "idle"},
        {"write", "Writer", "writing", "idle"},
    };
    store.save(item);
    for (const auto& a : item.agents) {
        Json ev = Json::object();
        ev.set("id", a.id);
        ev.set("name", a.name);
        ev.set("role", a.role);
        store.append_event(id, "agent.spawned", ev);
    }

    wait_unpaused(store, item);
    if (g_worker_stop || item.state == "canceled") {
        item.state = "canceled";
        item.ended_ms = TaskStore::now_ms();
        item.updated_ms = item.ended_ms;
        item.error = "canceled";
        store.save(item);
        return 0;
    }

    ResolvedModel resolved;
    try {
        resolved = resolve_model_info(*transport, opts);
        opts.model = resolved.id;
        item.model = opts.model;
        item.updated_ms = TaskStore::now_ms();
        store.save(item);
    } catch (const LlmError& e) {
        item.state = "failed";
        item.error = e.what();
        item.ended_ms = TaskStore::now_ms();
        item.updated_ms = item.ended_ms;
        store.save(item);
        Json err = Json::object();
        err.set("error", e.what());
        store.append_event(id, "error", err);
        Json ts = Json::object();
        ts.set("state", "failed");
        store.append_event(id, "task.state", ts);
        return 1;
    }

    auto llm = std::make_shared<LlmClient>(opts, transport);
    Agent::Config acfg;
    acfg.context_tokens = resolved.max_model_len;
    auto agent = std::make_shared<Agent>(llm, "Head of Staff", acfg);

    Json msg = Json::object();
    msg.set("agent", "Head of Staff");
    std::string preview = item.prompt;
    if (static_cast<int>(preview.size()) > kEventPayloadMax)
        preview.resize(static_cast<std::size_t>(kEventPayloadMax));
    msg.set("text", preview);
    store.append_event(id, "agent.message", msg);

    wait_unpaused(store, item);
    TurnResult turn;
    try {
        turn = agent->run_turn(item.prompt);
    } catch (const LlmError& e) {
        LlmUsage u = e.usage();
        u.subagent_id = "hos";
        if (u.model.empty()) u.model = item.model;
        item.state = "failed";
        item.error = e.what();
        item.ended_ms = TaskStore::now_ms();
        item.updated_ms = item.ended_ms;
        store.record_llm_usage(item, std::move(u));
        Json err = Json::object();
        err.set("error", e.what());
        store.append_event(id, "error", err);
        Json ts = Json::object();
        ts.set("state", "failed");
        store.append_event(id, "task.state", ts);
        return 1;
    }

    {
        LlmUsage u = turn.usage;
        u.subagent_id = "hos";
        if (u.model.empty()) u.model = item.model;
        store.record_llm_usage(item, std::move(u));
        auto fresh_u = store.load(id);
        if (fresh_u) item = *fresh_u;
    }
    item.tokens_in += turn.tokens_in;
    item.tokens_out += turn.tokens_out;
    item.result = turn.reply;
    if (static_cast<int>(item.result.size()) > kResultMax) {
        item.result_truncated = true;
        item.summary = item.result.substr(0, static_cast<std::size_t>(kSummaryMax));
    } else {
        item.summary = item.result.size() > static_cast<std::size_t>(kSummaryMax)
                           ? item.result.substr(0, static_cast<std::size_t>(kSummaryMax))
                           : item.result;
    }
    item.updated_ms = TaskStore::now_ms();
    Checkpoint ck;
    ck.seq = 1;
    ck.ts_ms = item.updated_ms;
    ck.summary = item.summary;
    item.checkpoint = ck;
    for (auto& a : item.agents) a.status = a.id == "hos" ? "done" : "idle";
    store.save(item);
    store.write_transcript(id, agent->export_state());

    Json reply = Json::object();
    reply.set("agent", "Head of Staff");
    std::string rprev = turn.reply;
    if (static_cast<int>(rprev.size()) > kEventPayloadMax)
        rprev.resize(static_cast<std::size_t>(kEventPayloadMax));
    reply.set("text", rprev);
    store.append_event(id, "agent.message", reply);

    Json ckv = Json::object();
    ckv.set("seq", ck.seq);
    ckv.set("summary", ck.summary);
    store.append_event(id, "checkpoint", ckv);

    Json as = agent->state_json();
    if (as.contains("context") && as.at("context").at("compactions").as_int() > 0) {
        Json c = Json::object();
        c.set("compactions", as.at("context").at("compactions").as_int());
        store.append_event(id, "compaction", c);
    }

    auto fresh = store.load(id);
    if (fresh) item = *fresh;
    if (item.require_approval) {
        item.state = "waiting_approval";
        item.approval_id = TaskStore::new_id('a');
        item.approval_decision.clear();
        item.updated_ms = TaskStore::now_ms();
        store.save(item);
        Json ev = Json::object();
        ev.set("approval_id", item.approval_id);
        ev.set("reason", "review required before completing the task");
        store.append_event(id, "approval.requested", ev);
        Json ts = Json::object();
        ts.set("state", "waiting_approval");
        store.append_event(id, "task.state", ts);

        while (!g_worker_stop) {
            auto cur = store.load(id);
            if (!cur) break;
            item = *cur;
            if (item.state == "canceled" || item.state == "failed") break;
            if (!item.approval_decision.empty()) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(150));
        }
        if (item.approval_decision == "deny" || item.state == "failed") {
            if (item.state != "failed") {
                item.state = "failed";
                item.error = "denied";
                item.ended_ms = TaskStore::now_ms();
                item.updated_ms = item.ended_ms;
                store.save(item);
            }
            return 1;
        }
        if (item.state == "canceled") return 0;
    }

    item.state = "done";
    item.ended_ms = TaskStore::now_ms();
    item.updated_ms = item.ended_ms;
    item.approval_id.clear();
    store.save(item);
    Json res = Json::object();
    res.set("result", item.summary);
    store.append_event(id, "task.result", res);
    Json ts = Json::object();
    ts.set("state", "done");
    store.append_event(id, "task.state", ts);
    return 0;
}

int open_worker_log(const std::string& path) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, S_IRUSR | S_IWUSR);
    if (fd >= 0)
        ::fchmod(fd, S_IRUSR | S_IWUSR);
    return fd;
}

bool spawn_task_worker(const Cli& cli, const std::string& id, const std::string& exe, std::string& err) {
    pid_t pid = ::fork();
    if (pid < 0) {
        err = "failed to spawn worker";
        return false;
    }
    if (pid > 0) return true;

    ::setsid();
    std::string logp = cli.state_dir + "/tasks/" + id + "/worker.log";
    int logfd = open_worker_log(logp);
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
    if (!cli.api_key.empty())
        ::setenv("LAC_LLM_API_KEY", cli.api_key.c_str(), 1);

    std::vector<std::string> args = {exe, "task", "run", id, "--state-dir", cli.state_dir,
                                     "--llm-url", cli.llm_url, "--timeout",
                                     std::to_string(cli.timeout_ms)};
    if (!cli.model.empty()) {
        args.push_back("--model");
        args.push_back(cli.model);
    }
    std::vector<char*> argv;
    for (auto& s : args) argv.push_back(s.data());
    argv.push_back(nullptr);
    ::execv(exe.c_str(), argv.data());
    _exit(127);
}

}  // namespace la
