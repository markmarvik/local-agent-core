#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include "agent.hpp"
#include "http.hpp"

namespace la {

struct WebOptions {
    std::string bind = "0.0.0.0";
    int port = 8080;
    // Optional external dashboard file; when missing, the embedded page is served.
    std::string index_path;
    int read_timeout_ms = 30000;
};

// Built-in LAN web UI: HTTP/1.1 server over plain POSIX sockets with no
// external web dependencies.
class WebServer {
public:
    // Called after every successful chat turn (used for state persistence).
    using StateSink = std::function<void(const Json&)>;

    WebServer(WebOptions opts, std::shared_ptr<Agent> agent);
    ~WebServer();

    bool start();
    void stop();
    bool running() const { return running_.load(); }
    int port() const { return opts_.port; }
    const std::string& address() const { return opts_.bind; }

    // Routes one parsed request. Public so unit tests can exercise the
    // handlers without opening a socket.
    HttpResponse handle(const HttpRequest& req);

    void set_state_sink(StateSink sink) { sink_ = std::move(sink); }

    // The embedded single-page dashboard.
    static std::string_view embedded_page();

private:
    void accept_loop();
    void handle_conn(int fd);

    WebOptions opts_;
    std::shared_ptr<Agent> agent_;
    StateSink sink_;
    int listen_fd_ = -1;
    std::thread accept_thread_;
    std::atomic<bool> running_{false};
};

}  // namespace la
