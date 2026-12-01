#include "task_runner.hpp"

#include "harness.hpp"

#include <csignal>
#include <cstdlib>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace la {

volatile std::sig_atomic_t g_worker_stop = 0;

namespace {
void on_term(int) { g_worker_stop = 1; }
}  // namespace

int run_task_worker(TaskStore& store, const std::string& id, LlmClient::Options opts,
                    std::shared_ptr<HttpTransport> transport) {
    g_worker_stop = 0;
    std::signal(SIGTERM, on_term);
    std::signal(SIGINT, on_term);
    auto itemo = store.load(id);
    if (!itemo) return 2;
    if (itemo->state == "canceled") return 0;
    HarnessOptions ho;
    ho.llm = std::move(opts);
    ho.transport = std::move(transport);
    return run_harness(store, id, std::move(ho));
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
