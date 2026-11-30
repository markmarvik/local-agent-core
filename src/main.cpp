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

#include "agent.hpp"
#include "http.hpp"
#include "llm_client.hpp"
#include "web_server.hpp"

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int) { g_stop = true; }

struct Cli {
    bool web = false;
    bool local_only = false;
    std::string bind = "0.0.0.0";
    int port = 8080;
    std::string state_dir;
    std::string llm_url = "http://127.0.0.1:18020/v1";
    std::string model = "local";
    std::string api_key;
    int timeout_ms = 30000;
    std::string index_path;
};

void print_usage() {
    std::cout <<
        "local-agent-core — Head of Staff with built-in LAN web UI\n"
        "usage: local-agent-core [options]\n"
        "  --web              start the web UI server\n"
        "  --bind ADDR        bind address (default 0.0.0.0)\n"
        "  --port N           port (default 8080)\n"
        "  --local-only       bind 127.0.0.1 only\n"
        "  --state-dir DIR    persist state to DIR/state.json\n"
        "  --llm-url URL      vLLM base URL (default http://127.0.0.1:18020/v1)\n"
        "  --model NAME       model name (default local)\n"
        "  --api-key KEY      bearer key for the vLLM server (optional)\n"
        "  --timeout MS       upstream timeout in ms (default 30000)\n"
        "  --index PATH       serve an external dashboard file\n"
        "  --help             this text\n";
}

bool parse_args(int argc, char** argv, Cli& cli) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](const char* what) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << what << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--web") cli.web = true;
        else if (a == "--local-only") cli.local_only = true;
        else if (a == "--bind") cli.bind = next("--bind");
        else if (a == "--port") cli.port = std::stoi(next("--port"));
        else if (a == "--state-dir") cli.state_dir = next("--state-dir");
        else if (a == "--llm-url") cli.llm_url = next("--llm-url");
        else if (a == "--model") cli.model = next("--model");
        else if (a == "--api-key") cli.api_key = next("--api-key");
        else if (a == "--timeout") cli.timeout_ms = std::stoi(next("--timeout"));
        else if (a == "--index") cli.index_path = next("--index");
        else if (a == "--help" || a == "-h") {
            print_usage();
            std::exit(0);
        } else {
            std::cerr << "unknown option: " << a << "\n";
            print_usage();
            return false;
        }
    }
    return true;
}

std::string state_path(const Cli& cli) {
    return cli.state_dir + "/state.json";
}

void save_state(const Cli& cli, const la::Json& j) {
    if (cli.state_dir.empty()) return;
    std::filesystem::create_directories(cli.state_dir);
    std::string p = state_path(cli);
    std::string tmp = p + ".tmp";
    if (std::ofstream out(tmp); out) out << j.dump(2);
    std::error_code ec;
    std::filesystem::rename(tmp, p, ec);
}

void load_state(const Cli& cli, la::Agent& agent) {
    if (cli.state_dir.empty()) return;
    std::string p = state_path(cli);
    std::ifstream in(p);
    if (!in) return;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    try {
        agent.import_state(la::Json::parse(text));
        std::cout << "[state] restored " << p << "\n";
    } catch (const std::exception& e) {
        std::cerr << "[state] could not parse " << p << ": " << e.what() << "\n";
    }
}

int run_repl(la::Agent& agent) {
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
    Cli cli;
    if (!parse_args(argc, argv, cli)) return 2;
    if (cli.local_only) cli.bind = "127.0.0.1";

    la::LlmClient::Options lopts;
    lopts.base_url = cli.llm_url;
    lopts.model = cli.model;
    lopts.api_key = cli.api_key;
    lopts.timeout_ms = cli.timeout_ms;
    auto llm = std::make_shared<la::LlmClient>(lopts, std::make_shared<la::SocketTransport>(cli.timeout_ms));
    auto agent = std::make_shared<la::Agent>(llm);
    load_state(cli, *agent);

    if (!cli.web) return run_repl(*agent);

    la::WebOptions wopts;
    wopts.bind = cli.bind;
    wopts.port = cli.port;
    wopts.index_path = cli.index_path;
    la::WebServer server(wopts, agent);
    server.set_state_sink([&cli](const la::Json& j) { save_state(cli, j); });

    if (!server.start()) {
        std::cerr << "[web] failed to bind " << wopts.bind << ":" << wopts.port << "\n";
        return 1;
    }
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    std::cout << "[web] Head of Staff UI on http://" << wopts.bind << ":" << wopts.port
              << " (upstream " << cli.llm_url << ")\n";
    while (!g_stop)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

    server.stop();
    std::cout << "[web] stopped\n";
    return 0;
}
