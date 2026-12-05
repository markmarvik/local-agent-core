#pragma once

#include <atomic>
#include <netinet/in.h>
#include <sys/socket.h>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

#include "agent.hpp"
#include "api_v1.hpp"
#include "http.hpp"

namespace la {

struct WebOptions {
    std::string bind = "0.0.0.0";
    int port = 8080;
    int api_port = 18090;
    std::string index_path;
    int read_timeout_ms = 30000;
};

bool ipv4_bind_is_loopback(const std::string& addr);
bool bind_is_loopback(const std::string& addr);
bool peer_name_is_loopback(int getpeer_rc, const sockaddr_in& peer);
bool peer_name_is_loopback(int getpeer_rc, const sockaddr_storage& peer, socklen_t plen);

class WebServer {
public:
    using StateSink = std::function<void(const Json&)>;

    WebServer(WebOptions opts, std::shared_ptr<Agent> agent);
    ~WebServer();

    bool start();
    void stop();
    bool running() const { return running_.load(); }
    int port() const { return opts_.port; }
    int api_port() const { return api_listen_fd_ >= 0 ? api_port_ : opts_.port; }
    bool api_on_separate_listener() const { return api_listen_fd_ >= 0; }
    const std::string& address() const { return opts_.bind; }

    HttpResponse handle(const HttpRequest& req);
    HttpResponse handle(const HttpRequest& req, bool loopback);
    HttpResponse handle(const HttpRequest& req, bool loopback, bool serve_api);

    void set_state_sink(StateSink sink) { sink_ = std::move(sink); }
    void set_api_context(ApiContext ctx) { api_ = std::move(ctx); api_enabled_ = true; }

    static std::string_view embedded_page();

private:
    void accept_loop(int fd, bool listener_is_loopback);
    void handle_conn(int fd, bool listener_is_loopback);
    bool listen_on(int& fd, const std::string& bind, int port);

    WebOptions opts_;
    std::shared_ptr<Agent> agent_;
    StateSink sink_;
    ApiContext api_;
    bool api_enabled_ = false;
    bool bind_is_loopback_ = false;
    int listen_fd_ = -1;
    int api_listen_fd_ = -1;
    int api_port_ = 0;
    std::thread accept_thread_;
    std::thread api_accept_thread_;
    std::atomic<bool> running_{false};
    std::atomic<int> conns_{0};
};

}
