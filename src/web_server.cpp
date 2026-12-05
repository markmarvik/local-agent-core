#include "web_server.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <unistd.h>

namespace la {

namespace {

constexpr int kMaxConns = 64;

const char kEmbeddedPage[] = R"WEBPAGE(
<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Head of Staff — local-agent-core</title>
<style>
:root {
  --bg: #0f1115;
  --panel: #171a21;
  --border: #262b36;
  --text: #e6e9ef;
  --dim: #8b93a7;
  --accent: #4f8cff;
  --ok: #2dd4a7;
  --err: #ff5c5c;
}
* { box-sizing: border-box; }
html, body { margin: 0; }
body {
  background: var(--bg);
  color: var(--text);
  font-family: system-ui, -apple-system, "Segoe UI", Roboto, sans-serif;
  font-size: 15px;
}
header {
  display: flex;
  align-items: center;
  justify-content: space-between;
  padding: 12px 16px;
  border-bottom: 1px solid var(--border);
  position: sticky;
  top: 0;
  background: var(--bg);
}
header h1 { font-size: 17px; margin: 0; }
header h1 small { color: var(--dim); font-weight: 400; }
.pill {
  font-size: 12px;
  padding: 3px 10px;
  border-radius: 999px;
  border: 1px solid var(--border);
  color: var(--dim);
}
.pill.ok { color: var(--ok); border-color: var(--ok); }
.pill.bad { color: var(--err); border-color: var(--err); }
main {
  display: grid;
  grid-template-columns: 3fr 2fr;
  gap: 12px;
  padding: 12px;
  max-width: 1200px;
  margin: 0 auto;
}
@media (max-width: 760px) {
  main { grid-template-columns: 1fr; }
}
.panel {
  background: var(--panel);
  border: 1px solid var(--border);
  border-radius: 10px;
  padding: 12px;
  margin-bottom: 12px;
}
.panel h2 { font-size: 13px; text-transform: uppercase; letter-spacing: .08em; color: var(--dim); margin: 0 0 10px; }
#chat-log {
  height: 320px;
  overflow-y: auto;
  display: flex;
  flex-direction: column;
  gap: 8px;
  padding: 4px;
}
@media (max-width: 760px) { #chat-log { height: 220px; } }
.msg { max-width: 85%; padding: 8px 12px; border-radius: 10px; line-height: 1.35; word-wrap: break-word; }
.msg.user { align-self: flex-end; background: var(--accent); color: #fff; }
.msg.assistant { align-self: flex-start; background: #232837; }
.msg.pending { align-self: flex-start; background: #232837; color: var(--dim); }
.msg.system { align-self: center; background: transparent; color: var(--err); font-size: 13px; }
#chat-form { display: flex; gap: 8px; margin-top: 10px; }
#chat-form input {
  flex: 1;
  background: var(--bg);
  border: 1px solid var(--border);
  border-radius: 8px;
  color: var(--text);
  padding: 10px 12px;
  font-size: 15px;
  min-width: 0;
}
#chat-form input:focus { outline: none; border-color: var(--accent); }
#chat-form button {
  background: var(--accent);
  border: none;
  border-radius: 8px;
  color: #fff;
  padding: 10px 18px;
  font-size: 15px;
  cursor: pointer;
}
#chat-form button:disabled { opacity: .5; }
.err { color: var(--err); font-size: 13px; margin-top: 8px; min-height: 1em; }
.kv { display: flex; justify-content: space-between; gap: 10px; padding: 4px 0; font-size: 14px; }
.kv span { color: var(--dim); }
.kv b { font-weight: 600; text-align: right; }
h3 { font-size: 12px; text-transform: uppercase; letter-spacing: .08em; color: var(--dim); margin: 14px 0 6px; }
ul.sub { list-style: none; margin: 0; padding: 0; }
ul.sub li { padding: 4px 0; font-size: 14px; display: flex; align-items: center; gap: 8px; }
ul.sub small { color: var(--dim); }
.dot { width: 8px; height: 8px; border-radius: 50%; background: var(--dim); flex: none; }
.dot.active { background: var(--accent); box-shadow: 0 0 6px var(--accent); }
.dot.done { background: var(--ok); }
ul#events { list-style: none; margin: 0; padding: 0; max-height: 300px; overflow-y: auto; }
ul#events li {
  font-size: 12.5px;
  color: var(--dim);
  padding: 4px 0;
  border-bottom: 1px solid var(--border);
  line-height: 1.3;
}
ul#events li b { color: var(--text); font-weight: 600; }
ul#events li.tool { color: var(--accent); }
ul#events li.compaction { color: var(--ok); }
ul#events li.system { color: var(--err); }
</style>
</head>
<body>
<header>
  <h1>Head of Staff <small>· local-agent-core</small></h1>
  <div id="conn" class="pill">connecting…</div>
</header>
<main>
  <section class="panel">
    <h2>Chat</h2>
    <div id="chat-log"></div>
    <form id="chat-form">
      <input id="chat-input" placeholder="Message the Head of Staff…" autocomplete="off">
      <button id="chat-send" type="submit">Send</button>
    </form>
    <div id="chat-err" class="err"></div>
  </section>
  <aside>
    <section class="panel">
      <h2>State</h2>
      <div id="state"><div class="kv"><span>waiting for state…</span></div></div>
    </section>
    <section class="panel">
      <h2>Events</h2>
      <ul id="events"></ul>
    </section>
  </aside>
</main>
<script>
function $(id) { return document.getElementById(id); }
function esc(s) {
  return String(s).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
}
let lastEventId = 0;
let busy = false;

function setConn(text, cls) {
  const el = $("conn");
  el.textContent = text;
  el.className = "pill" + (cls ? " " + cls : "");
}

function addMsg(cls, text) {
  const div = document.createElement("div");
  div.className = "msg " + cls;
  div.textContent = text;
  $("chat-log").appendChild(div);
  $("chat-log").scrollTop = $("chat-log").scrollHeight;
  return div;
}

$("chat-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  const input = $("chat-input");
  const text = input.value.trim();
  if (!text || busy) return;
  busy = true;
  $("chat-send").disabled = true;
  input.value = "";
  $("chat-err").textContent = "";
  addMsg("user", text);
  const pending = addMsg("pending", "thinking…");
  try {
    const r = await fetch("/api/chat", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify({ prompt: text }),
    });
    let j = {};
    try { j = await r.json(); } catch (_) {}
    pending.remove();
    if (!r.ok) {
      addMsg("system", (j.error || ("HTTP " + r.status)) + (j.hint ? " — " + j.hint : ""));
      if (r.status === 503) setConn("LLM busy / offline", "bad");
    } else {
      addMsg("assistant", j.reply || "");
      setConn("online", "ok");
    }
  } catch (err) {
    pending.remove();
    addMsg("system", "request failed: " + err);
    setConn("offline", "bad");
  }
  busy = false;
  $("chat-send").disabled = false;
  input.focus();
});

function renderState(j) {
  const c = j.context || {};
  let html = "";
  html += '<div class="kv"><span>agent</span><b>' + esc(j.agent) + '</b></div>';
  html += '<div class="kv"><span>upstream</span><b>' + esc(j.upstream || "—") + ' · ' + esc(j.model || "—") + '</b></div>';
  html += '<div class="kv"><span>context</span><b>' + (c.messages || 0) + ' msgs · ~' + (c.estimated_tokens || 0) + ' tok</b></div>';
  html += '<div class="kv"><span>usage</span><b>in ' + (c.tokens_in_total || 0) + ' / out ' + (c.tokens_out_total || 0) + '</b></div>';
  html += '<div class="kv"><span>compactions</span><b>' + (c.compactions || 0) + '</b></div>';
  html += '<h3>sub-agents</h3><ul class="sub">';
  for (const s of j.subagents || []) {
    html += '<li><span class="dot ' + esc(s.status) + '"></span>' + esc(s.name) +
            ' <small>(' + esc(s.role) + ', ' + (s.turns || 0) + ' turns)</small></li>';
  }
  html += '</ul><h3>scheduled tasks</h3><ul class="sub">';
  for (const t of j.tasks || []) {
    html += '<li>' + esc(t.name) + ' <small>' + esc(t.schedule) + ' · ' + esc(t.status) + '</small></li>';
  }
  html += '</ul>';
  $("state").innerHTML = html;
}

function renderEvents(arr) {
  const ul = $("events");
  for (const e of arr) {
    const li = document.createElement("li");
    li.className = e.type;
    const t = new Date(e.ts_ms).toLocaleTimeString();
    li.innerHTML = '<b>' + esc(t) + '</b> ' + esc(e.agent) + ' — ' + esc(e.detail);
    ul.prepend(li);
  }
  while (ul.children.length > 200) ul.removeChild(ul.lastElementChild);
}

async function pollState() {
  try {
    const r = await fetch("/api/state");
    if (!r.ok) throw new Error("HTTP " + r.status);
    renderState(await r.json());
    setConn("online", "ok");
  } catch (e) {
    setConn("offline", "bad");
  }
}

async function pollEvents() {
  try {
    const r = await fetch("/api/events?since=" + lastEventId);
    if (!r.ok) throw new Error("HTTP " + r.status);
    const arr = await r.json();
    for (const e of arr) lastEventId = Math.max(lastEventId, e.id);
    renderEvents(arr);
  } catch (_) {}
}

pollState();
pollEvents();
setInterval(pollState, 2000);
setInterval(pollEvents, 2000);
$("chat-input").focus();
</script>
</body>
</html>
)WEBPAGE";

std::string read_file(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return "";
    std::string out;
    char buf[8192];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0)
        out.append(buf, n);
    std::fclose(f);
    return out;
}

}

std::string_view WebServer::embedded_page() {
    return kEmbeddedPage;
}

bool ipv4_bind_is_loopback(const std::string& addr) {
    in_addr a {};
    if (::inet_pton(AF_INET, addr.c_str(), &a) != 1) return false;
    return (ntohl(a.s_addr) & 0xff000000u) == 0x7f000000u;
}

bool bind_is_loopback(const std::string& addr) {
    if (ipv4_bind_is_loopback(addr)) return true;
    in6_addr a {};
    if (::inet_pton(AF_INET6, addr.c_str(), &a) != 1) return false;
    return IN6_IS_ADDR_LOOPBACK(&a);
}

bool peer_name_is_loopback(int getpeer_rc, const sockaddr_in& peer) {
    if (getpeer_rc != 0) return false;
    if (peer.sin_family != AF_INET) return false;
    return (ntohl(peer.sin_addr.s_addr) & 0xff000000u) == 0x7f000000u;
}

bool peer_name_is_loopback(int getpeer_rc, const sockaddr_storage& peer, socklen_t plen) {
    (void)plen;
    if (getpeer_rc != 0) return false;
    if (peer.ss_family == AF_INET) {
        const auto* p = reinterpret_cast<const sockaddr_in*>(&peer);
        return (ntohl(p->sin_addr.s_addr) & 0xff000000u) == 0x7f000000u;
    }
    if (peer.ss_family == AF_INET6) {
        const auto* p = reinterpret_cast<const sockaddr_in6*>(&peer);
        if (IN6_IS_ADDR_LOOPBACK(&p->sin6_addr)) return true;
        if (IN6_IS_ADDR_V4MAPPED(&p->sin6_addr)) {
            in_addr v4{};
            std::memcpy(&v4, &p->sin6_addr.s6_addr[12], sizeof(v4));
            return (ntohl(v4.s_addr) & 0xff000000u) == 0x7f000000u;
        }
    }
    return false;
}

WebServer::WebServer(WebOptions opts, std::shared_ptr<Agent> agent)
    : opts_(std::move(opts)),
      agent_(std::move(agent)),
      bind_is_loopback_(bind_is_loopback(opts_.bind)) {}

WebServer::~WebServer() { stop(); }

bool WebServer::listen_on(int& fd, const std::string& bind, int port) {
    in_addr v4{};
    in6_addr v6{};
    int family = 0;
    if (::inet_pton(AF_INET, bind.c_str(), &v4) == 1) family = AF_INET;
    else if (::inet_pton(AF_INET6, bind.c_str(), &v6) == 1) family = AF_INET6;
    else return false;

#if defined(SOCK_CLOEXEC)
    fd = ::socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
#else
    fd = ::socket(family, SOCK_STREAM, 0);
#endif
    if (fd < 0) return false;
    int fl = ::fcntl(fd, F_GETFD);
    if (fl >= 0) ::fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    int rc = -1;
    if (family == AF_INET) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<uint16_t>(port));
        addr.sin_addr = v4;
        rc = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    } else {
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &one, sizeof(one));
        sockaddr_in6 addr{};
        addr.sin6_family = AF_INET6;
        addr.sin6_port = htons(static_cast<uint16_t>(port));
        addr.sin6_addr = v6;
        rc = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    }
    if (rc != 0) {
        ::close(fd);
        fd = -1;
        return false;
    }
    if (::listen(fd, 32) != 0) {
        ::close(fd);
        fd = -1;
        return false;
    }
    return true;
}

bool WebServer::start() {
    if (!listen_on(listen_fd_, opts_.bind, opts_.port)) return false;
    bind_is_loopback_ = bind_is_loopback(opts_.bind);
    if (api_enabled_ && !bind_is_loopback_) {
        int port = opts_.api_port;
        if (port == opts_.port) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        if (!listen_on(api_listen_fd_, "127.0.0.1", port)) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        api_port_ = port;
    }
    running_ = true;
    accept_thread_ = std::thread([this] { accept_loop(listen_fd_, bind_is_loopback_); });
    if (api_listen_fd_ >= 0)
        api_accept_thread_ = std::thread([this] { accept_loop(api_listen_fd_, true); });
    return true;
}

void WebServer::stop() {
    if (!running_.exchange(false)) return;
    auto close_fd = [](int& fd) {
        if (fd < 0) return;
        ::shutdown(fd, SHUT_RDWR);
        ::close(fd);
        fd = -1;
    };
    close_fd(listen_fd_);
    close_fd(api_listen_fd_);
    if (accept_thread_.joinable()) accept_thread_.join();
    if (api_accept_thread_.joinable()) api_accept_thread_.join();
}

void WebServer::accept_loop(int fd, bool listener_is_loopback) {
    while (running_) {
        int cfd = -1;
        try {
            sockaddr_storage peer{};
            socklen_t len = sizeof(peer);
#if defined(__linux__)
            cfd = ::accept4(fd, reinterpret_cast<sockaddr*>(&peer), &len, SOCK_CLOEXEC);
#else
            cfd = ::accept(fd, reinterpret_cast<sockaddr*>(&peer), &len);
            if (cfd >= 0) {
                int cfl = ::fcntl(cfd, F_GETFD);
                if (cfl >= 0) ::fcntl(cfd, F_SETFD, cfl | FD_CLOEXEC);
            }
#endif
            if (cfd < 0) {
                if (running_) continue;
                break;
            }
            if (conns_.fetch_add(1) >= kMaxConns) {
                conns_.fetch_sub(1);
                ::close(cfd);
                continue;
            }
            std::thread([this, cfd, listener_is_loopback] {
                try {
                    handle_conn(cfd, listener_is_loopback);
                } catch (...) {
                    ::close(cfd);
                }
                --conns_;
            }).detach();
        } catch (...) {
            if (cfd >= 0) ::close(cfd);
        }
    }
}

void WebServer::handle_conn(int fd, bool listener_is_loopback) {
    timeval tv{};
    tv.tv_sec = opts_.read_timeout_ms / 1000;
    tv.tv_usec = static_cast<suseconds_t>((opts_.read_timeout_ms % 1000) * 1000);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    int flag = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &flag, sizeof(flag));

    std::string raw;
    char buf[8192];
    for (;;) {
        auto pos = raw.find("\r\n\r\n");
        if (pos != std::string::npos) {
            std::size_t want;
            try {
                want = 0;
                std::string lower = raw.substr(0, pos + 4);
                std::transform(lower.begin(), lower.end(), lower.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                std::size_t cl = lower.rfind("content-length:");
                if (cl != std::string::npos) {
                    std::size_t v = cl + 15;
                    while (v < lower.size() && (lower[v] == ' ' || lower[v] == '\t')) ++v;
                    want = std::stoul(lower.substr(v));
                }
            } catch (...) {
                want = 0;
            }
            if (raw.size() >= pos + 4 + want) break;
            if (raw.size() > 12 * 1024 * 1024) break;
        } else if (raw.size() > 1024 * 1024) {
            break;
        }
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        raw.append(buf, static_cast<std::size_t>(n));
    }

    HttpResponse resp;
    try {
        HttpRequest req = parse_request(raw);
        sockaddr_storage peer{};
        socklen_t plen = sizeof(peer);
        int gprc = ::getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &plen);
        bool loopback = listener_is_loopback && peer_name_is_loopback(gprc, peer, plen);
        if (api_enabled_ && is_sse_path(req.method, req.path)) {
            if (!loopback) {
                resp = api_error(403, "forbidden", "API is loopback-only");
            } else {
                stream_sse(fd, req, api_, running_);
                ::shutdown(fd, SHUT_RDWR);
                ::close(fd);
                return;
            }
        } else {
            resp = handle(req, loopback, listener_is_loopback);
        }
    } catch (const HttpError& e) {
        Json j = Json::object();
        j.set("error", e.what());
        j.set("code", e.code());
        resp = HttpResponse::json(e.status(), j.dump());
    } catch (const std::exception& e) {
        Json j = Json::object();
        j.set("error", e.what());
        j.set("code", "invalid_request");
        resp = HttpResponse::json(400, j.dump());
    }

    std::string out = resp.render();
    std::size_t off = 0;
    while (off < out.size()) {
        ssize_t n = ::send(fd, out.data() + off, out.size() - off, 0);
        if (n <= 0) break;
        off += static_cast<std::size_t>(n);
    }
    ::shutdown(fd, SHUT_RDWR);
    ::close(fd);
}

HttpResponse WebServer::handle(const HttpRequest& req) {
    return handle(req, true, bind_is_loopback_);
}

HttpResponse WebServer::handle(const HttpRequest& req, bool loopback) {
    return handle(req, loopback, bind_is_loopback_);
}

HttpResponse WebServer::handle(const HttpRequest& req, bool loopback, bool serve_api) {
    const std::string& path = req.path;

    if (is_api_v1_path(path)) {
        if (!loopback || !serve_api)
            return api_error(403, "forbidden", "API is loopback-only");
        if (!api_enabled_)
            return api_error(503, "unavailable", "API is not configured");
        return handle_v1(req, api_);
    }

    if (req.method == "GET" && (path == "/" || path == "/index.html")) {
        if (!opts_.index_path.empty()) {
            std::string page = read_file(opts_.index_path);
            if (!page.empty()) return HttpResponse::html(page);
        }
        return HttpResponse::html(std::string(embedded_page()));
    }

    auto require_dashboard_auth = [&](HttpResponse& err) -> bool {
        if (serve_api) return true;
        if (!api_enabled_) {
            err = api_error(503, "unavailable", "API is not configured");
            return false;
        }
        return authorize_ctx(req, api_, err);
    };

    if (req.method == "GET" && path == "/api/state") {
        HttpResponse err;
        if (!require_dashboard_auth(err)) return err;
        return HttpResponse::json(200, agent_->state_json().dump());
    }

    if (req.method == "GET" && path == "/api/events") {
        HttpResponse err;
        if (!require_dashboard_auth(err)) return err;
        long long since = 0;
        if (!parse_event_cursor(req, since, err)) return err;
        return HttpResponse::json(200, agent_->events_json(since).dump());
    }

    if (req.method == "POST" && path == "/api/chat") {
        HttpResponse err;
        if (!require_dashboard_auth(err)) return err;
        Json body;
        try {
            body = Json::parse(req.body);
        } catch (...) {
            Json j = Json::object();
            j.set("error", "body must be JSON");
            return HttpResponse::json(400, j.dump());
        }
        std::string prompt = body.at("prompt").is_string() ? body.at("prompt").as_string() : "";
        if (prompt.empty()) {
            Json j = Json::object();
            j.set("error", "missing or empty \"prompt\"");
            return HttpResponse::json(400, j.dump());
        }

        try {
            TurnResult t = agent_->run_turn(prompt);
            if (sink_) sink_(agent_->export_state());
            Json j = Json::object();
            j.set("reply", t.reply);
            j.set("tokens_in", t.tokens_in);
            j.set("tokens_out", t.tokens_out);
            j.set("event_id", agent_->last_event_id());
            return HttpResponse::json(200, j.dump());
        } catch (const LlmError& e) {
            Json j = Json::object();
            j.set("error", e.what());
            j.set("hint", "the upstream vLLM server is busy or unreachable; try again shortly");
            return HttpResponse::json(503, j.dump());
        } catch (const std::exception& e) {
            Json j = Json::object();
            j.set("error", std::string("internal error: ") + e.what());
            return HttpResponse::json(500, j.dump());
        }
    }

    Json j = Json::object();
    j.set("error", "not found");
    return HttpResponse::json(404, j.dump());
}

}
