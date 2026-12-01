#include "pi_invoker.hpp"

#include "json.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace la {

namespace {

PiRunner g_test_runner;
std::mutex g_test_mu;

std::string env_or(const char* key, const std::string& fallback) {
    if (const char* v = std::getenv(key)) {
        if (*v) return v;
    }
    return fallback;
}

std::string home_dir() {
    if (const char* h = std::getenv("HOME")) return h;
    return "/tmp";
}

void collect_text(const Json& rec, std::string& text, PiRunResult& out) {
    if (!rec.is_object()) return;
    const std::string t = rec.at("type").as_string();
    if (t == "agent_settled") {
        out.settled = true;
        out.aborted = rec.at("aborted").as_bool(false);
        return;
    }
    if (t == "message_update") {
        const Json& ev = rec.at("assistantMessageEvent");
        if (ev.at("type").as_string() == "text_delta") text += ev.at("delta").as_string();
        return;
    }
    if (t == "message_end") {
        const Json& msg = rec.at("message");
        if (msg.at("role").as_string() == "assistant") {
            const std::string em = msg.at("errorMessage").as_string();
            if (!em.empty()) out.error = em;
            if (msg.at("content").is_string() && text.empty()) text = msg.at("content").as_string();
        }
        return;
    }
    if (t == "response" && !rec.at("success").as_bool(true)) {
        const std::string e = rec.at("error").as_string();
        if (!e.empty()) out.error = e;
    }
}

}  // namespace

void set_pi_runner_for_test(PiRunner fn) {
    std::lock_guard<std::mutex> lock(g_test_mu);
    g_test_runner = std::move(fn);
}

void clear_pi_runner_for_test() {
    std::lock_guard<std::mutex> lock(g_test_mu);
    g_test_runner = {};
}

PiRunner active_pi_runner() {
    std::lock_guard<std::mutex> lock(g_test_mu);
    if (g_test_runner) return g_test_runner;
    return [](const PiRunOptions& o) { return run_pi(o); };
}

std::string default_pi_bin() {
    std::string from_env = env_or("LAC_PI_BIN", env_or("ARTIXRICE_PI_BIN", ""));
    if (!from_env.empty()) return from_env;
    std::string home = home_dir();
    std::string local = home + "/.local/bin/pi";
    if (::access(local.c_str(), X_OK) == 0) return local;
    return "pi";
}

std::string default_pi_thinking() {
    std::string v = env_or("LAC_PI_THINKING", env_or("ARTIXRICE_PI_THINKING", "high"));
    if (v == "off" || v == "minimal" || v == "low" || v == "medium" || v == "high") return v;
    return "high";
}

int default_pi_timeout_ms() {
    if (const char* v = std::getenv("LAC_PI_TIMEOUT")) {
        try {
            int n = std::stoi(v);
            if (n >= 1000) return n;
        } catch (...) {
        }
    }
    return 4 * 60 * 60 * 1000;
}

std::string default_pi_session_dir(const std::string& task_id, const std::string& step_id) {
    std::string root = env_or("ARTIXRICE_PI_SESSIONS", home_dir() + "/.local/share/artixrice/pi-sessions");
    return root + "/lac-" + task_id + "-" + step_id;
}

PiRunResult run_pi(const PiRunOptions& opts) {
    {
        std::lock_guard<std::mutex> lock(g_test_mu);
        if (g_test_runner) return g_test_runner(opts);
    }

    PiRunResult out;
    std::string cwd = opts.cwd.empty() ? "." : opts.cwd;
    std::error_code ec;
    if (!std::filesystem::is_directory(cwd, ec)) {
        out.error = "pi cwd is not a directory";
        return out;
    }

    std::string bin = opts.bin.empty() ? default_pi_bin() : opts.bin;
    if (!bin.empty() && bin.front() != '/') {
        std::error_code aec;
        auto abs = std::filesystem::absolute(bin, aec);
        if (!aec) bin = abs.string();
    }
    std::string thinking = opts.thinking.empty() ? default_pi_thinking() : opts.thinking;
    int timeout_ms = opts.timeout_ms > 0 ? opts.timeout_ms : default_pi_timeout_ms();
    out.session_dir = opts.session_dir;
    if (out.session_dir.empty())
        out.session_dir = default_pi_session_dir("task", "step");
    std::filesystem::create_directories(out.session_dir, ec);

    std::string node_dir = home_dir() + "/.local/opt/node/bin";
    std::string local_bin = home_dir() + "/.local/bin";
    std::string path = node_dir + ":" + local_bin + ":" + env_or("PATH", "/usr/bin");

    std::vector<std::string> args = {
        bin, "--mode", "json", "--print", "--offline", "--provider", "hyperqwen",
        "--model", "hyperqwen", "--thinking", thinking, "--session-dir", out.session_dir,
        "--continue", "--", opts.prompt,
    };

    int fds[2];
    if (::pipe(fds) != 0) {
        out.error = "failed to create pipe for pi";
        return out;
    }
    pid_t pid = ::fork();
    if (pid < 0) {
        ::close(fds[0]);
        ::close(fds[1]);
        out.error = "failed to fork pi";
        return out;
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        ::close(fds[0]);
        int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::dup2(devnull, STDERR_FILENO);
            if (devnull != STDIN_FILENO && devnull != STDERR_FILENO) ::close(devnull);
        }
        ::dup2(fds[1], STDOUT_FILENO);
        if (fds[1] != STDOUT_FILENO) ::close(fds[1]);
        if (::chdir(cwd.c_str()) != 0) _exit(127);
        ::setenv("PATH", path.c_str(), 1);
        ::setenv("TERM", "dumb", 1);
        ::setenv("NO_COLOR", "1", 1);
        ::setenv("NODE_DISABLE_COLORS", "1", 1);
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        ::execvp(bin.c_str(), argv.data());
        _exit(127);
    }
    ::close(fds[1]);
    ::fcntl(fds[0], F_SETFL, O_NONBLOCK);
    ::setpgid(pid, pid);

    std::string buf;
    std::string line_acc;
    std::string text;
    auto start = std::chrono::steady_clock::now();
    bool timed_out = false;
    bool stopped = false;
    auto last_stop_check = start;
    int status = 0;
    bool exited = false;

    auto consume = [&](const char* data, ssize_t n) {
        line_acc.append(data, static_cast<std::size_t>(n));
        std::size_t pos = 0;
        while (true) {
            auto nl = line_acc.find('\n', pos);
            if (nl == std::string::npos) break;
            std::string line = line_acc.substr(pos, nl - pos);
            pos = nl + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            try {
                Json rec = Json::parse(line);
                collect_text(rec, text, out);
            } catch (...) {
                if (text.empty()) {
                    if (!buf.empty()) buf.push_back('\n');
                    buf += line;
                }
            }
        }
        if (pos) line_acc.erase(0, pos);
    };

    while (!exited) {
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - start)
                           .count();
        auto now = std::chrono::steady_clock::now();
        if (!stopped && opts.should_stop && now - last_stop_check >= std::chrono::milliseconds(500)) {
            last_stop_check = now;
            stopped = opts.should_stop();
        }
        if (!timed_out && (elapsed >= timeout_ms || stopped)) {
            timed_out = true;
            ::kill(-pid, SIGTERM);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            ::kill(-pid, SIGKILL);
        }
        pollfd pfd{fds[0], POLLIN, 0};
        int pr = ::poll(&pfd, 1, 200);
        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
            char tmp[4096];
            while (true) {
                ssize_t n = ::read(fds[0], tmp, sizeof(tmp));
                if (n > 0) consume(tmp, n);
                else break;
            }
        }
        pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) exited = true;
        else if (timed_out) {
            ::waitpid(pid, &status, 0);
            exited = true;
        }
    }
    char tmp[4096];
    while (true) {
        ssize_t n = ::read(fds[0], tmp, sizeof(tmp));
        if (n > 0) consume(tmp, n);
        else break;
    }
    if (!line_acc.empty()) {
        try {
            Json rec = Json::parse(line_acc);
            collect_text(rec, text, out);
        } catch (...) {
            if (text.empty()) buf += line_acc;
        }
    }
    ::close(fds[0]);

    if (WIFEXITED(status)) out.exit_code = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) out.exit_code = 128 + WTERMSIG(status);
    if (stopped) out.error = "canceled";
    else if (timed_out) out.error = out.error.empty() ? "pi timed out" : out.error;
    if (text.empty()) text = buf;
    out.text = text;
    out.ok = !timed_out && out.exit_code == 0 && !out.aborted && out.error.empty() &&
             (out.settled || !text.empty());
    if (!out.ok && out.error.empty()) {
        if (out.exit_code == 127) out.error = "pi failed to start";
        else if (!out.settled && text.empty()) out.error = "pi did not finish";
        else if (out.aborted) out.error = "pi aborted";
        else out.error = "pi exited with code " + std::to_string(out.exit_code);
    }
    return out;
}

}  // namespace la
