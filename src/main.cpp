#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <cerrno>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "agent.hpp"
#include "api_auth.hpp"
#include "api_v1.hpp"
#include "cli.hpp"
#include "harness.hpp"
#include "http.hpp"
#include "json.hpp"
#include "llm_client.hpp"
#include "task_runner.hpp"
#include "schedule_store.hpp"
#include "task_store.hpp"
#include "harness.hpp"
#include "web_server.hpp"

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int) { g_stop = true; }

void on_sigchld(int) {
    int saved = errno;
    while (::waitpid(-1, nullptr, WNOHANG) > 0) {
    }
    errno = saved;
}

void install_serve_signals() {
    struct sigaction chld{};
    chld.sa_handler = on_sigchld;
    sigemptyset(&chld.sa_mask);
    chld.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &chld, nullptr);

    struct sigaction stop{};
    stop.sa_handler = on_signal;
    sigemptyset(&stop.sa_mask);
    stop.sa_flags = SA_RESTART;
    sigaction(SIGINT, &stop, nullptr);
    sigaction(SIGTERM, &stop, nullptr);

    struct sigaction pipe{};
    pipe.sa_handler = SIG_IGN;
    sigemptyset(&pipe.sa_mask);
    pipe.sa_flags = SA_RESTART;
    sigaction(SIGPIPE, &pipe, nullptr);
}

int fail_json(int code, const std::string& err, const std::string& key = "invalid_request") {
    la::Json j = la::Json::object();
    j.set("error", err);
    j.set("code", key);
    std::cerr << j.dump() << "\n";
    return code;
}

void print_json(const la::Json& j) { std::cout << j.dump() << "\n"; }

la::LlmClient::Options llm_opts_from_cli(const la::Cli& cli) {
    la::LlmClient::Options o;
    o.base_url = cli.llm_url;
    o.model = cli.model;
    if (o.model.empty()) {
        const char* env = std::getenv("LAC_MODEL");
        if (env) o.model = env;
    }
    std::string key_warning;
    o.api_key = la::resolve_llm_api_key(cli.api_key, key_warning);
    if (!key_warning.empty()) std::cerr << "[llm] warning: " << key_warning << "\n";
    o.timeout_ms = cli.timeout_ms;
    return o;
}

std::string self_exe() {
    char buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = 0;
        return std::string(buf);
    }
    return {};
}

int cmd_submit(const la::Cli& cli) {
    std::string err;
    std::string prompt = la::read_prompt_source(cli, err);
    if (prompt.empty()) return fail_json(2, err.empty() ? "empty prompt" : err);
    if (static_cast<int>(cli.title.size()) > la::kTitleMax)
        return fail_json(2, "title exceeds 200 characters", "payload_too_large");
    if (static_cast<int>(prompt.size()) > la::kPromptMax)
        return fail_json(2, "prompt exceeds 65536 characters", "payload_too_large");
    if (static_cast<int>(cli.cwd.size()) > la::kCwdMax)
        return fail_json(2, "cwd exceeds 1024 characters", "payload_too_large");
    if (static_cast<int>(cli.project.size()) > la::kProjectMax)
        return fail_json(2, "project exceeds 200 characters", "payload_too_large");

    la::TaskStore store(cli.state_dir);
    std::string body;
    la::PanelSpec panel;
    std::string panel_err;
    {
        la::Json b = la::Json::object();
        if (!cli.title.empty()) b.set("title", cli.title);
        b.set("prompt", prompt);
        if (!cli.cwd.empty()) b.set("cwd", cli.cwd);
        if (!cli.project.empty()) b.set("project", cli.project);
        if (cli.require_approval) b.set("require_approval", true);
        if (cli.supervise) b.set("supervise", *cli.supervise);
        if (cli.kind == "panel") {
            b.set("kind", "panel");
            if (cli.panel_size) b.set("panel_size", static_cast<long long>(cli.panel_size));
            if (!cli.personas_file.empty()) {
                std::ifstream pin(cli.personas_file);
                if (!pin) return fail_json(2, "cannot read personas file");
                la::Json ps = la::Json::array();
                std::string line;
                while (std::getline(pin, line)) {
                    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                    if (!line.empty()) ps.push_back(la::Json(line));
                }
                b.set("personas", std::move(ps));
            }
        }
        if (!la::parse_panel_spec(b, panel, panel_err)) return fail_json(2, panel_err);
        body = b.dump();
    }
    if (!cli.idempotency_key.empty()) {
        if (!la::TaskStore::valid_idempotency_key(cli.idempotency_key))
            return fail_json(2, "invalid idempotency key");
        std::string existing;
        auto kind = store.check_idempotency(cli.idempotency_key, body, existing);
        if (kind == la::TaskStore::Idempotency::Replay) {
            auto item = store.load(existing);
            if (item) {
                print_json(store.public_json(*item));
                return 0;
            }
        }
        if (kind == la::TaskStore::Idempotency::Conflict)
            return fail_json(1, "Idempotency-Key reused with a different body", "idempotency_conflict");
    }

    if (auto ep = la::live_serve_endpoint(cli.state_dir)) {
        std::string token;
        bool token_ok = true;
        try {
            token = la::load_api_token(ep->token_path);
        } catch (const std::exception& e) {
            token_ok = false;
            std::cerr << "[submit] warning: a serve is running but its API token is unusable ("
                      << e.what() << "); submitting locally\n";
        }
        if (token_ok) {
            la::SocketTransport t(10000);
            auto r = la::submit_via_serve(*ep, token, body, cli.idempotency_key, t);
            if (r.reached) {
                if (r.status >= 200 && r.status < 300) {
                    std::cout << r.body << "\n";
                    return 0;
                }
                std::cerr << r.body << "\n";
                return 1;
            }
            std::cerr << "[submit] warning: serve did not answer; submitting locally\n";
        }
    }

    auto item = store.create(cli.title, prompt, "", cli.require_approval, cli.cwd, cli.project);
    if (cli.supervise.value_or(la::supervise_by_default())) item.supervise = true;
    if (panel.panel) {
        item.kind = "panel";
        item.panel_size = panel.size;
        item.personas = panel.personas;
    }
    if (item.supervise || panel.panel) {
        store.save(item);
    }
    if (!cli.idempotency_key.empty())
        store.remember_idempotency(cli.idempotency_key, body, item.id);
    std::string spawn_err;
    std::string exe = self_exe();
    if (exe.empty()) return fail_json(1, "cannot resolve executable path", "internal_error");
    if (!la::spawn_task_worker(cli, item.id, exe, spawn_err))
        return fail_json(1, spawn_err, "internal_error");
    auto saved = store.load(item.id);
    print_json(store.public_json(saved ? *saved : item));
    return 0;
}

int cmd_show(const la::Cli& cli) {
    la::TaskStore store(cli.state_dir);
    auto item = store.load(cli.task_id);
    if (!item) return fail_json(2, "task not found", "not_found");
    print_json(store.public_json(*item));
    return 0;
}

int cmd_list(const la::Cli& cli) {
    la::TaskStore store(cli.state_dir);
    auto page = store.list(la::kLimitDefault, "");
    la::Json arr = la::Json::array();
    for (const auto& t : page.tasks) arr.push_back(store.public_json(t));
    la::Json j = la::Json::object();
    j.set("tasks", std::move(arr));
    if (page.next_cursor.empty())
        j.set("next_cursor", nullptr);
    else
        j.set("next_cursor", page.next_cursor);
    print_json(j);
    return 0;
}

int cmd_cancel(const la::Cli& cli) {
    la::TaskStore store(cli.state_dir);
    if (!store.load(cli.task_id)) return fail_json(2, "task not found", "not_found");
    if (!store.request_cancel(cli.task_id))
        return fail_json(1, "task is not cancelable", "conflict");
    auto item = store.load(cli.task_id);
    print_json(store.public_json(*item));
    return 0;
}

int cmd_run(const la::Cli& cli) {
    la::TaskStore store(cli.state_dir);
    auto opts = llm_opts_from_cli(cli);
    auto transport = std::make_shared<la::SocketTransport>(cli.timeout_ms);
    return la::run_task_worker(store, cli.task_id, opts, transport);
}

int run_server(const la::Cli& cli) {
    install_serve_signals();
    auto opts = llm_opts_from_cli(cli);
    auto transport = std::make_shared<la::SocketTransport>(cli.timeout_ms);
    auto llm = std::make_shared<la::LlmClient>(opts, transport);
    auto agent = std::make_shared<la::Agent>(llm);
    auto store = std::make_shared<la::TaskStore>(cli.state_dir);
    auto schedules = std::make_shared<la::ScheduleStore>(cli.state_dir);

    std::string token_path = la::token_path_from_env();
    std::string token;
    try {
        token = la::load_or_create_api_token(token_path);
    } catch (const std::exception& e) {
        return fail_json(1, std::string("cannot initialize API token: ") + e.what(), "internal_error");
    }

    if (cli.bind_ignored)
        std::cerr << "[serve] warning: --bind is ignored; the API listens on 127.0.0.1 only\n";
    la::WebOptions wopts;
    wopts.bind = cli.bind;
    wopts.port = cli.port;
    wopts.api_port = la::api_port_from_env();
    wopts.index_path = cli.index_path;
    la::WebServer server(wopts, agent);
    if (!cli.state_dir.empty()) {
        server.set_state_sink([&cli](const la::Json& j) {
            std::filesystem::create_directories(cli.state_dir);
            std::string p = cli.state_dir + "/state.json";
            std::string tmp = p + ".tmp";
            if (std::ofstream out(tmp); out) out << j.dump(2);
            std::error_code ec;
            std::filesystem::rename(tmp, p, ec);
        });
        std::ifstream in(cli.state_dir + "/state.json");
        if (in) {
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            try {
                agent->import_state(la::Json::parse(text));
            } catch (...) {
            }
        }
    }

    la::ApiContext api;
    api.store = store;
    api.schedules = schedules;
    api.agent = agent;
    api.token = token;
    api.token_path = token_path;
    api.llm_url = cli.llm_url;
    api.llm_opts = opts;
    api.transport = transport;
    std::string exe = self_exe();
    la::Cli spawn_cli = cli;
    auto spawn = [spawn_cli, exe](const std::string& id) {
        std::string err;
        la::spawn_task_worker(spawn_cli, id, exe, err);
    };
    api.spawn = spawn;
    server.set_api_context(std::move(api));

    if (!server.start()) {
        std::cerr << "{\"error\":\"failed to bind requested address\",\"code\":\"bind_failed\"}\n";
        return 1;
    }
    int serve_lock_fd = la::hold_serve_lock(cli.state_dir);
    if (serve_lock_fd < 0)
        std::cerr << "[serve] warning: another serve holds this state dir; shell submits will not use this one\n";
    if (serve_lock_fd >= 0) {
        la::ServeEndpoint ep;
        ep.pid = ::getpid();
        ep.port = server.api_on_separate_listener() ? server.api_port() : wopts.port;
        ep.token_path = std::filesystem::absolute(token_path).string();
        if (!la::write_serve_endpoint(cli.state_dir, ep))
            std::cerr << "[serve] warning: cannot write serve.json; shell submits will run locally\n";
    }
    {
        auto listed = store->list(100, "");
        for (const auto& t : listed.tasks) {
            if (t.state != "running" && t.state != "queued" && t.state != "waiting_approval")
                continue;
            if (!la::prepare_respawn(*store, t))
                continue;
            std::string err;
            la::spawn_task_worker(spawn_cli, t.id, exe, err);
        }
    }
    if (server.api_on_separate_listener()) {
        std::cout << "[web] UI started; Head of Staff API on http://127.0.0.1:" << server.api_port()
                  << "/api/v1\n";
    } else if (la::bind_is_loopback(wopts.bind)) {
        std::cout << "[serve] Head of Staff API on http://" << wopts.bind << ":" << wopts.port
                  << "/api/v1\n";
    } else {
        std::cout << "[serve] Head of Staff API is loopback-only\n";
    }
    long long last_fire_ms = 0;
    while (!g_stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        long long now = la::TaskStore::now_ms();
        if (now - last_fire_ms >= 1000) {
            last_fire_ms = now;
            schedules->fire_due(*store, now, spawn);
        }
    }
    server.stop();
    la::remove_serve_endpoint(cli.state_dir, ::getpid());
    if (serve_lock_fd >= 0) ::close(serve_lock_fd);
    std::cout << "[serve] stopped\n";
    return 0;
}

int run_repl(const la::Cli& cli) {
    auto opts = llm_opts_from_cli(cli);
    auto llm = std::make_shared<la::LlmClient>(opts, std::make_shared<la::SocketTransport>(cli.timeout_ms));
    la::Agent agent(llm);
    std::cout << "Head of Staff (type a prompt, 'exit' to quit)\n";
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line == "exit" || line == "quit") break;
        if (line.empty()) continue;
        try {
            la::TurnResult t = agent.run_turn(line);
            std::cout << t.reply << "\n\n";
        } catch (const la::LlmError& e) {
            std::cout << "[llm] " << e.what() << "\n\n";
        }
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);
    la::Cli cli;
    auto st = la::parse_cli(args, cli);
    if (cli.help) {
        std::cout << la::usage_text();
        return 0;
    }
    if (!st.ok) {
        std::cerr << st.error << "\n" << la::usage_text();
        return 2;
    }
    if (cli.mode == la::Cli::Mode::Task) {
        switch (cli.task) {
            case la::Cli::TaskCmd::Submit: return cmd_submit(cli);
            case la::Cli::TaskCmd::Status:
            case la::Cli::TaskCmd::Result: return cmd_show(cli);
            case la::Cli::TaskCmd::List: return cmd_list(cli);
            case la::Cli::TaskCmd::Cancel: return cmd_cancel(cli);
            case la::Cli::TaskCmd::Run: return cmd_run(cli);
            default: return fail_json(2, "missing task command");
        }
    }
    if (cli.mode == la::Cli::Mode::Serve || cli.web) return run_server(cli);
    return run_repl(cli);
}
