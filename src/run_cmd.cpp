#include "run_cmd.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace la {

namespace {

void close_pipe(int& fd) {
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

void set_nonblock(int fd) {
    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl >= 0) ::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

void drain_fd(int fd, std::string& out, std::size_t cap) {
    char buf[4096];
    while (true) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        if (out.size() < cap)
            out.append(buf, std::min(static_cast<std::size_t>(n), cap - out.size()));
    }
}

}  // namespace

CmdResult run_cmd(const std::vector<std::string>& argv, const std::string& cwd, int timeout_ms,
                  const std::vector<std::string>& env) {
    CmdResult r;
    if (argv.empty() || argv[0].empty() || argv[0][0] != '/') return r;

    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
        close_pipe(out_pipe[0]);
        close_pipe(out_pipe[1]);
        close_pipe(err_pipe[0]);
        close_pipe(err_pipe[1]);
        return r;
    }
    ::fcntl(out_pipe[0], F_SETFD, FD_CLOEXEC);
    ::fcntl(err_pipe[0], F_SETFD, FD_CLOEXEC);

    pid_t pid = ::fork();
    if (pid < 0) {
        close_pipe(out_pipe[0]);
        close_pipe(out_pipe[1]);
        close_pipe(err_pipe[0]);
        close_pipe(err_pipe[1]);
        return r;
    }
    if (pid == 0) {
        ::setpgid(0, 0);
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        if (::dup2(out_pipe[1], STDOUT_FILENO) < 0) _exit(127);
        if (::dup2(err_pipe[1], STDERR_FILENO) < 0) _exit(127);
        ::close(out_pipe[1]);
        ::close(err_pipe[1]);
        int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            ::dup2(devnull, STDIN_FILENO);
            ::close(devnull);
        }
        if (!cwd.empty() && ::chdir(cwd.c_str()) != 0) _exit(127);
        std::vector<char*> cargv;
        cargv.reserve(argv.size() + 1);
        for (const auto& a : argv) cargv.push_back(const_cast<char*>(a.c_str()));
        cargv.push_back(nullptr);
        if (!env.empty()) {
            std::vector<char*> cenv;
            cenv.reserve(env.size() + 1);
            for (const auto& e : env) cenv.push_back(const_cast<char*>(e.c_str()));
            cenv.push_back(nullptr);
            ::execve(argv[0].c_str(), cargv.data(), cenv.data());
        } else {
            ::execve(argv[0].c_str(), cargv.data(), environ);
        }
        _exit(127);
    }

    close_pipe(out_pipe[1]);
    close_pipe(err_pipe[1]);
    ::setpgid(pid, pid);
    r.started = true;
    set_nonblock(out_pipe[0]);
    set_nonblock(err_pipe[0]);

    const std::size_t cap = 8 * 1024 * 1024;
    int status = 0;
    bool done = false;
    const int slice = 20;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!done) {
        pollfd fds[2]{};
        fds[0].fd = out_pipe[0];
        fds[0].events = POLLIN;
        fds[1].fd = err_pipe[0];
        fds[1].events = POLLIN;
        int pr = ::poll(fds, 2, slice);
        (void)pr;
        drain_fd(out_pipe[0], r.out, cap);
        drain_fd(err_pipe[0], r.err, cap);
        pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            done = true;
            break;
        }
        if (w < 0 && errno != EINTR) {
            done = true;
            break;
        }
        if (timeout_ms > 0 && std::chrono::steady_clock::now() >= deadline) {
            r.timed_out = true;
            ::kill(-pid, SIGKILL);
            ::kill(pid, SIGKILL);
            while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
            }
            done = true;
            break;
        }
    }
    drain_fd(out_pipe[0], r.out, cap);
    drain_fd(err_pipe[0], r.err, cap);
    close_pipe(out_pipe[0]);
    close_pipe(err_pipe[0]);
    if (r.timed_out) {
        r.status = -1;
        return r;
    }
    if (WIFEXITED(status)) r.status = WEXITSTATUS(status);
    else if (WIFSIGNALED(status)) r.status = 128 + WTERMSIG(status);
    else r.status = -1;
    return r;
}

}  // namespace la
