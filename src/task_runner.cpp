#include "task_runner.hpp"

#include "api_auth.hpp"
#include "harness.hpp"

#include <cerrno>
#include <iostream>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include "json.hpp"

namespace la {

std::string serve_endpoint_path(const std::string& state_dir) { return state_dir + "/serve.json"; }

bool write_serve_endpoint(const std::string& state_dir, const ServeEndpoint& ep) {
    std::error_code ec;
    std::filesystem::create_directories(state_dir, ec);
    Json j = Json::object();
    j.set("pid", ep.pid);
    j.set("port", static_cast<long long>(ep.port));
    j.set("token_path", ep.token_path);
    std::string body = j.dump();
    std::string path = serve_endpoint_path(state_dir);
    std::string tmp = path + ".tmp." + std::to_string(::getpid());
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, S_IRUSR | S_IWUSR);
    if (fd < 0) return false;
    bool ok = ::fchmod(fd, S_IRUSR | S_IWUSR) == 0 &&
              ::write(fd, body.data(), body.size()) == static_cast<ssize_t>(body.size());
    ::close(fd);
    if (!ok) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::filesystem::rename(tmp, path, ec);
    return !ec;
}

void remove_serve_endpoint(const std::string& state_dir, long long pid) {
    std::string path = serve_endpoint_path(state_dir);
    std::ifstream in(path);
    if (!in) return;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    try {
        Json j = Json::parse(text);
        if (j.at("pid").as_int() != pid) return;
    } catch (...) {
        return;
    }
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

std::string serve_lock_path(const std::string& state_dir) { return state_dir + "/serve.lock"; }

int hold_serve_lock(const std::string& state_dir) {
    std::error_code ec;
    std::filesystem::create_directories(state_dir, ec);
    int fd = ::open(serve_lock_path(state_dir).c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool serve_lock_held(const std::string& state_dir) {
    int fd = ::open(serve_lock_path(state_dir).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    bool held = ::flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    ::close(fd);
    return held;
}

std::optional<ServeEndpoint> live_serve_endpoint(const std::string& state_dir) {
    std::string text;
    if (read_private_file(serve_endpoint_path(state_dir), text) != PrivateRead::ok) return std::nullopt;
    ServeEndpoint ep;
    try {
        Json j = Json::parse(text);
        ep.pid = j.at("pid").as_int();
        ep.port = static_cast<int>(j.at("port").as_int());
        ep.token_path = j.at("token_path").as_string();
    } catch (...) {
        return std::nullopt;
    }
    if (ep.pid <= 0 || ep.port <= 0 || ep.port > 65535 || ep.token_path.empty()) return std::nullopt;
    if (::kill(static_cast<pid_t>(ep.pid), 0) != 0) return std::nullopt;
    if (!serve_lock_held(state_dir)) return std::nullopt;
    return ep;
}

ServeSubmit submit_via_serve(const ServeEndpoint& ep, const std::string& token, const std::string& body,
                             const std::string& idempotency_key, HttpTransport& transport) {
    ServeSubmit out;
    std::vector<std::pair<std::string, std::string>> headers = {
        {"Authorization", "Bearer " + token},
        {"Content-Type", "application/json"},
    };
    if (!idempotency_key.empty()) headers.push_back({"Idempotency-Key", idempotency_key});
    auto r = transport.request("127.0.0.1", ep.port, "POST", "/api/v1/tasks", headers, body);
    if (!r) return out;
    out.reached = true;
    out.status = r->status;
    out.body = r->body;
    return out;
}

volatile std::sig_atomic_t g_worker_stop = 0;

namespace {
void on_term(int) { g_worker_stop = 1; }
}  // namespace

void share_lock_with_children(int fd) {
    int fl = ::fcntl(fd, F_GETFD);
    if (fl >= 0) ::fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC);
}

int run_task_worker(TaskStore& store, const std::string& id, LlmClient::Options opts,
                    std::shared_ptr<HttpTransport> transport) {
    g_worker_stop = 0;
    std::signal(SIGTERM, on_term);
    std::signal(SIGINT, on_term);
    set_llm_slot_stop([] { return g_worker_stop != 0; });
    auto itemo = store.load(id);
    if (!itemo) return 2;
    if (itemo->state == "canceled") return 0;
    int lock_fd = store.acquire_worker_lock(id);
    if (lock_fd < 0) {
        std::cerr << "[worker] another worker holds this task\n";
        return 0;
    }
    share_lock_with_children(lock_fd);
    HarnessOptions ho;
    ho.llm = std::move(opts);
    ho.transport = std::move(transport);
    int rc = run_harness(store, id, std::move(ho));
    ::close(lock_fd);
    return rc;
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
