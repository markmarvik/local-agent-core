#include "cli.hpp"

#include <cstdlib>
#include "web_server.hpp"

#include <unistd.h>
#include <cstdio>

#include <fstream>
#include <iostream>
#include <sstream>

namespace la {

std::string usage_text() {
    return
        "local-agent-core — Head of Staff harness for HyperQwen\n"
        "usage: local-agent-core [options] [serve | task <command>]\n"
        "\n"
        "  serve              long-lived loopback API + web UI\n"
        "                     (default http://127.0.0.1:18090, override with --port or LAC_API_PORT)\n"
        "  task submit        queue a task and return an id immediately\n"
        "                     --prompt-file PATH | --prompt TEXT | stdin\n"
        "  panel submit       run a panel of 3-6 agents on one topic, then synthesize\n"
        "                     --topic-file PATH [--n 3..6] [--personas-file PATH]\n"
        "  task status <id>   compact JSON status\n"
        "  task result <id>   compact JSON result\n"
        "  task list          compact JSON list\n"
        "  task cancel <id>   request cancel\n"
        "\n"
        "options:\n"
        "  --web              start the web UI (default bind 0.0.0.0:8080)\n"
        "  --bind ADDR        bind address\n"
        "  --port N           port\n"
        "  --local-only       bind 127.0.0.1 only\n"
        "  --state-dir DIR    state and task store (default ~/.local/share/local-agent-core)\n"
        "  --llm-url URL      vLLM base URL (default http://127.0.0.1:18020/v1)\n"
        "  --model NAME       override model (must still be Qwen 3.8 or newer)\n"
        "  --api-key KEY      bearer key for the vLLM server (optional)\n"
        "  --timeout MS       upstream read timeout in ms (default 600000, or LAC_LLM_TIMEOUT_MS)\n"
        "  --index PATH       serve an external dashboard file\n"
        "  --title TEXT       task title (submit)\n"
        "  --cwd PATH         working directory for the task\n"
        "  --project NAME     project or companion id\n"
        "  --require-approval pause for approve/deny before finishing\n"
        "  --supervise        review each step with the supervisor (default: LAC_SUPERVISOR)\n"
        "  --no-supervise     run without the supervisor\n"
        "  --idempotency-key K  replay-safe submit key\n"
        "  --help             this text\n"
        "\n"
        "API token file: ~/.local/share/local-agent-core/api-token (0600), override with LAC_TOKEN_FILE.\n";
}

ParseStatus parse_cli(const std::vector<std::string>& args, Cli& cli) {
    ParseStatus st;
    auto fail = [&](const std::string& e) {
        st.ok = false;
        st.error = e;
        return st;
    };
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& a = args[i];
        auto next = [&](const char* what) -> std::string {
            if (i + 1 >= args.size()) {
                st.ok = false;
                st.error = std::string("missing value for ") + what;
                return {};
            }
            return args[++i];
        };
        if (a == "--web") cli.web = true;
        else if (a == "--local-only") cli.local_only = true;
        else if (a == "--bind") {
            cli.bind = next("--bind");
            cli.bind_set = true;
        }
        else if (a == "--port") {
            try {
                std::size_t used = 0;
                std::string v = next("--port");
                int p = std::stoi(v, &used);
                if (used != v.size() || p < 1 || p > 65535) return fail("invalid --port");
                cli.port = p;
                cli.port_set = true;
            } catch (...) {
                return fail("invalid --port");
            }
        } else if (a == "--state-dir") cli.state_dir = next("--state-dir");
        else if (a == "--llm-url") cli.llm_url = next("--llm-url");
        else if (a == "--model") cli.model = next("--model");
        else if (a == "--api-key") cli.api_key = next("--api-key");
        else if (a == "--timeout") {
            try {
                cli.timeout_ms = std::stoi(next("--timeout"));
                cli.timeout_set = true;
            } catch (...) {
                return fail("invalid --timeout");
            }
        } else if (a == "--index") cli.index_path = next("--index");
        else if (a == "--prompt-file") cli.prompt_file = next("--prompt-file");
        else if (a == "--topic-file") cli.prompt_file = next("--topic-file");
        else if (a == "--personas-file") cli.personas_file = next("--personas-file");
        else if (a == "--n") {
            try {
                std::size_t used = 0;
                std::string v = next("--n");
                cli.panel_size = std::stoi(v, &used);
                if (used != v.size()) return fail("invalid --n");
            } catch (...) {
                return fail("invalid --n");
            }
        }
        else if (a == "--prompt") cli.prompt = next("--prompt");
        else if (a == "--title") cli.title = next("--title");
        else if (a == "--cwd") cli.cwd = next("--cwd");
        else if (a == "--project") cli.project = next("--project");
        else if (a == "--require-approval") cli.require_approval = true;
        else if (a == "--supervise") cli.supervise = true;
        else if (a == "--no-supervise") cli.supervise = false;
        else if (a == "--idempotency-key") cli.idempotency_key = next("--idempotency-key");
        else if (a == "--help" || a == "-h") cli.help = true;
        else if (a == "serve" && cli.mode == Cli::Mode::Repl) {
            cli.mode = Cli::Mode::Serve;
            cli.web = true;
        } else if (a == "task" && cli.mode == Cli::Mode::Repl) {
            cli.mode = Cli::Mode::Task;
        } else if (a == "panel" && cli.mode == Cli::Mode::Repl) {
            cli.mode = Cli::Mode::Task;
            cli.kind = "panel";
        } else if (cli.mode == Cli::Mode::Task && cli.task == Cli::TaskCmd::None) {
            if (cli.kind == "panel" && a != "submit") return fail("unknown panel command: " + a);
            if (a == "submit") cli.task = Cli::TaskCmd::Submit;
            else if (a == "status") cli.task = Cli::TaskCmd::Status;
            else if (a == "result") cli.task = Cli::TaskCmd::Result;
            else if (a == "list") cli.task = Cli::TaskCmd::List;
            else if (a == "cancel") cli.task = Cli::TaskCmd::Cancel;
            else if (a == "run") cli.task = Cli::TaskCmd::Run;
            else return fail("unknown task command: " + a);
        } else if (cli.mode == Cli::Mode::Task && cli.task_id.empty() &&
                   (cli.task == Cli::TaskCmd::Status || cli.task == Cli::TaskCmd::Result ||
                    cli.task == Cli::TaskCmd::Cancel || cli.task == Cli::TaskCmd::Run)) {
            cli.task_id = a;
        } else if (!a.empty() && a[0] == '-') {
            return fail("unknown option: " + a);
        } else {
            return fail("unexpected argument: " + a);
        }
        if (!st.ok) return st;
    }
    if (cli.mode == Cli::Mode::Serve && !cli.port_set)
        cli.port = api_port_from_env();
    if (cli.mode == Cli::Mode::Serve) {
        bool loop = false;
        if (cli.bind_set)
            loop = bind_is_loopback(cli.bind);
        if (cli.bind_set && !loop) {
            cli.bind_ignored = true;
            cli.bind = "127.0.0.1";
        } else if (!cli.bind_set) {
            cli.bind = "127.0.0.1";
        }
    }
    if (cli.local_only) cli.bind = "127.0.0.1";
    if (cli.state_dir.empty()) cli.state_dir = default_state_dir();
    if (!cli.timeout_set) {
        if (const char* env = std::getenv("LAC_LLM_TIMEOUT_MS")) {
            try {
                int n = std::stoi(env);
                if (n >= 1000) cli.timeout_ms = n;
            } catch (...) {
            }
        }
    }
    if (cli.mode == Cli::Mode::Task && cli.task == Cli::TaskCmd::None && !cli.help)
        return fail("missing task command");
    if (cli.mode == Cli::Mode::Task && cli.task_id.empty() &&
        (cli.task == Cli::TaskCmd::Status || cli.task == Cli::TaskCmd::Result ||
         cli.task == Cli::TaskCmd::Cancel || cli.task == Cli::TaskCmd::Run) &&
        !cli.help)
        return fail("missing task id");
    return st;
}

std::string read_prompt_source(const Cli& cli, std::string& err) {
    if (!cli.prompt.empty()) return cli.prompt;
    if (!cli.prompt_file.empty()) {
        if (cli.prompt_file == "-") {
            std::ostringstream ss;
            ss << std::cin.rdbuf();
            return ss.str();
        }
        std::ifstream in(cli.prompt_file);
        if (!in) {
            err = "cannot read prompt file";
            return {};
        }
        std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return s;
    }
    if (!isatty(STDIN_FILENO)) {
        std::ostringstream ss;
        ss << std::cin.rdbuf();
        return ss.str();
    }
    err = "provide --prompt-file, --prompt, or stdin";
    return {};
}

}  // namespace la
