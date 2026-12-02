#include "pi_invoker.hpp"

#include "json.hpp"

#include <cctype>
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
#include <algorithm>
#include <thread>
#include <vector>

extern char** environ;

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

void collect_text(const Json& rec, std::string& text, PiRunResult& out, long long* session_tokens = nullptr) {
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
            const Json& us = msg.at("usage");
            if (session_tokens && us.is_object() && us.at("input").is_number()) {
                long long n = us.at("input").as_int();
                if (us.at("cacheRead").is_number()) n += us.at("cacheRead").as_int();
                if (us.at("cacheWrite").is_number()) n += us.at("cacheWrite").as_int();
                if (us.at("output").is_number()) n += us.at("output").as_int();
                *session_tokens = n;
            }
            if (!msg.at("errorMessage").as_string().empty()) out.error = "pi model error";
            if (msg.at("content").is_string() && text.empty()) text = msg.at("content").as_string();
        }
        return;
    }
    if (t == "response" && !rec.at("success").as_bool(true)) {
        out.error = "pi request failed";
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

long long pi_session_budget_tokens() {
    if (const char* v = std::getenv("LAC_PI_SESSION_BUDGET")) {
        try {
            long long n = std::stoll(v);
            if (n >= 0) return n;
        } catch (...) {
        }
    }
    return 32768;
}

long long pi_step_cap_tokens() {
    if (const char* v = std::getenv("LAC_PI_STEP_CAP")) {
        try {
            long long n = std::stoll(v);
            if (n >= 0) return n;
        } catch (...) {
        }
    }
    return 65536;
}

bool pi_session_has_history(const std::string& session_dir) {
    std::error_code ec;
    if (session_dir.empty() || !std::filesystem::is_directory(session_dir, ec)) return false;
    for (const auto& ent : std::filesystem::directory_iterator(session_dir, ec)) {
        if (ent.is_regular_file(ec) && ent.path().extension() == ".jsonl" && ent.file_size(ec) > 0) return true;
    }
    return false;
}

namespace {

std::string pi_sessions_root() {
    return env_or("ARTIXRICE_PI_SESSIONS", home_dir() + "/.local/share/artixrice/pi-sessions");
}

bool safe_name(const std::string& s, std::size_t max) {
    if (s.empty() || s.size() > max) return false;
    for (char c : s) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') return false;
    }
    return true;
}

}

bool valid_step_id(const std::string& id) { return safe_name(id, 32); }

std::string default_pi_session_dir(const std::string& task_id, const std::string& step_id) {
    std::string tid = safe_name(task_id, 64) ? task_id : "task";
    std::string sid = valid_step_id(step_id) ? step_id : "step";
    return pi_sessions_root() + "/lac-" + tid + "-" + sid;
}

bool valid_pi_session_dir(const std::string& dir, const std::string& task_id) {
    if (!safe_name(task_id, 64)) return false;
    std::string prefix = pi_sessions_root() + "/lac-" + task_id + "-";
    if (dir.size() <= prefix.size() || dir.compare(0, prefix.size(), prefix) != 0) return false;
    return valid_step_id(dir.substr(prefix.size()));
}

std::string resolve_pi_bin(const std::string& bin, const std::string& path, std::string& err) {
    err.clear();
    auto runnable = [](const std::string& p) {
        struct stat st {};
        return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(p.c_str(), X_OK) == 0;
    };
    if (bin.empty()) {
        err = "pi binary is not set";
        return {};
    }
    if (bin.find('/') != std::string::npos) {
        if (bin.front() != '/') {
            err = "pi binary must be an absolute path";
            return {};
        }
        if (!runnable(bin)) {
            err = "pi binary is not executable";
            return {};
        }
        return bin;
    }
    std::size_t start = 0;
    while (start <= path.size()) {
        std::size_t end = path.find(':', start);
        if (end == std::string::npos) end = path.size();
        std::string dir = path.substr(start, end - start);
        start = end + 1;
        if (dir.empty() || dir.front() != '/') continue;
        std::string cand = dir + "/" + bin;
        if (runnable(cand)) return cand;
    }
    err = "pi not found on PATH";
    return {};
}

std::vector<std::string> pi_child_env(const std::string& path) {
    std::vector<std::string> env;
    for (char** e = environ; e && *e; ++e) {
        std::string kv = *e;
        auto eq = kv.find('=');
        std::string name = eq == std::string::npos ? kv : kv.substr(0, eq);
        static const char* const kExact[] = {"HOME", "USER", "LOGNAME", "SHELL", "LANG", "LANGUAGE", "TMPDIR", "TZ"};
        static const char* const kPrefix[] = {"LC_", "XDG_", "PI_"};
        bool keep = false;
        for (const char* k : kExact)
            if (name == k) keep = true;
        for (const char* p : kPrefix)
            if (name.rfind(p, 0) == 0) keep = true;
        if (keep) env.push_back(std::move(kv));
    }
    env.push_back("PATH=" + path);
    env.push_back("TERM=dumb");
    env.push_back("NO_COLOR=1");
    env.push_back("NODE_DISABLE_COLORS=1");
    return env;
}

std::vector<LlmUsage> read_pi_session_usage(const std::string& session_dir, long long since_ms) {
    std::vector<std::pair<long long, LlmUsage>> found;
    std::error_code ec;
    if (session_dir.empty() || !std::filesystem::is_directory(session_dir, ec)) return {};
    for (const auto& ent : std::filesystem::directory_iterator(session_dir, ec)) {
        if (!ent.is_regular_file() || ent.path().extension() != ".jsonl") continue;
        std::ifstream in(ent.path());
        std::string line;
        std::string sid;
        long long idx = 0;
        while (std::getline(in, line)) {
            Json e;
            try {
                e = Json::parse(line);
            } catch (...) {
                continue;
            }
            if (!e.is_object()) continue;
            const Json& type = e.at("type");
            if (type.is_string() && type.as_string() == "session" && e.at("id").is_string()) {
                sid = e.at("id").as_string();
                continue;
            }
            if (!type.is_string() || type.as_string() != "message") continue;
            const Json& m = e.at("message");
            if (!m.is_object() || !m.at("role").is_string() || m.at("role").as_string() != "assistant") continue;
            ++idx;
            long long ts = m.at("timestamp").is_number() ? m.at("timestamp").as_int() : 0;
            if (ts < since_ms) continue;
            LlmUsage u;
            if (m.at("responseId").is_string() && !m.at("responseId").as_string().empty())
                u.call_id = "pi-" + m.at("responseId").as_string();
            else
                u.call_id = "pi-" + (sid.empty() ? std::string("session") : sid) + "-" + std::to_string(idx);
            if (!sid.empty()) u.session_id = sid;
            if (m.at("responseModel").is_string() && !m.at("responseModel").as_string().empty())
                u.model = m.at("responseModel").as_string();
            else if (m.at("model").is_string())
                u.model = m.at("model").as_string();
            std::string stop = m.at("stopReason").is_string() ? m.at("stopReason").as_string() : "";
            if (m.at("rawStopReason").is_string())
                u.finish_reason = m.at("rawStopReason").as_string();
            else if (!stop.empty())
                u.finish_reason = stop;
            if (m.at("durationMs").is_number()) u.duration_ms = m.at("durationMs").as_int();
            if (stop == "error" || stop == "aborted") {
                u.error_code = stop == "error" ? "pi_error" : "pi_aborted";
                u.finish_reason.reset();
            } else {
                const Json& us = m.at("usage");
                if (us.is_object()) {
                    if (us.at("input").is_number()) {
                        long long p = us.at("input").as_int();
                        if (us.at("cacheRead").is_number()) p += us.at("cacheRead").as_int();
                        if (us.at("cacheWrite").is_number()) p += us.at("cacheWrite").as_int();
                        u.prompt_tokens = p;
                    }
                    if (us.at("output").is_number()) u.completion_tokens = us.at("output").as_int();
                    if (us.at("totalTokens").is_number()) u.total_tokens = us.at("totalTokens").as_int();
                }
            }
            found.push_back({ts, std::move(u)});
        }
    }
    std::stable_sort(found.begin(), found.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<LlmUsage> out;
    out.reserve(found.size());
    for (auto& f : found) out.push_back(std::move(f.second));
    return out;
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

    std::string thinking = opts.thinking.empty() ? default_pi_thinking() : opts.thinking;
    int timeout_ms = opts.timeout_ms > 0 ? opts.timeout_ms : default_pi_timeout_ms();
    out.session_dir = opts.session_dir;
    if (out.session_dir.empty())
        out.session_dir = default_pi_session_dir("task", "step");
    std::filesystem::create_directories(out.session_dir, ec);

    std::string node_dir = home_dir() + "/.local/opt/node/bin";
    std::string local_bin = home_dir() + "/.local/bin";
    std::string path = node_dir + ":" + local_bin + ":" + env_or("PATH", "/usr/bin");
    std::string bin_err;
    std::string bin = resolve_pi_bin(opts.bin.empty() ? default_pi_bin() : opts.bin, path, bin_err);
    if (bin.empty()) {
        out.error = bin_err;
        return out;
    }
    std::vector<std::string> child_env = pi_child_env(path);

    std::vector<std::string> args = {
        bin, "--mode", "json", "--print", "--offline", "--provider", "hyperqwen",
        "--model", opts.model.empty() ? "hyperqwen" : opts.model, "--thinking", thinking,
        "--session-dir", out.session_dir,
        "--continue", "--", opts.prompt,
    };

    long long wall_start_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count();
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
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        std::vector<char*> envp;
        for (auto& e : child_env) envp.push_back(e.data());
        envp.push_back(nullptr);
        ::execve(bin.c_str(), argv.data(), envp.data());
        _exit(127);
    }
    ::close(fds[1]);
    ::fcntl(fds[0], F_SETFL, O_NONBLOCK);
    ::setpgid(pid, pid);
    if (opts.on_started) opts.on_started(pid);

    std::string buf;
    std::string line_acc;
    std::string text;
    std::size_t flushed = 0;
    auto flush_usage = [&]() {
        auto all = read_pi_session_usage(out.session_dir, wall_start_ms);
        if (opts.on_usage && all.size() > flushed) {
            for (std::size_t i = flushed; i < all.size(); ++i) opts.on_usage(all[i]);
            flushed = all.size();
        }
        return all;
    };
    auto start = std::chrono::steady_clock::now();
    bool timed_out = false;
    bool stopped = false;
    bool capped = false;
    auto last_stop_check = start;
    auto last_tick = start;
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
                long long session_tokens = 0;
                collect_text(rec, text, out, &session_tokens);
                if (!capped && opts.max_session_tokens > 0 && session_tokens > opts.max_session_tokens) {
                    capped = true;
                    ::kill(-pid, SIGTERM);
                }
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
        flush_usage();
        if (opts.on_tick && now - last_tick >= std::chrono::milliseconds(2000)) {
            last_tick = now;
            opts.on_tick();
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
    out.usages = flush_usage();
    out.stopped = stopped;
    if (stopped) out.error = "canceled";
    else if (timed_out) out.error = out.error.empty() ? "pi timed out" : out.error;
    if (text.empty()) text = buf;
    out.text = text;
    out.ok = !timed_out && out.exit_code == 0 && !out.aborted && out.error.empty() &&
             (out.settled || !text.empty());
    out.capped = capped && !out.ok;
    if (out.capped) out.error = "pi session capped";
    if (!out.ok && out.error.empty()) {
        if (out.exit_code == 127) out.error = "pi failed to start";
        else if (!out.settled && text.empty()) out.error = "pi did not finish";
        else if (out.aborted) out.error = "pi aborted";
        else out.error = "pi exited with code " + std::to_string(out.exit_code);
    }
    return out;
}

}  // namespace la
