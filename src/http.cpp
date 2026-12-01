#include "http.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <functional>
#include <stdexcept>


#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace la {

// ---- URL helpers ----------------------------------------------------------

std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '+') {
            out += ' ';
        } else if (c == '%' && i + 2 < s.size()) {
            auto hex = [](char h) -> int {
                if (h >= '0' && h <= '9') return h - '0';
                if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                return -1;
            };
            int hi = hex(s[i + 1]);
            int lo = hex(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
            } else {
                out += c;
            }
        } else {
            out += c;
        }
    }
    return out;
}

void parse_http_url(const std::string& url, std::string& host, int& port, std::string& base) {
    const std::string scheme = "http://";
    if (url.rfind(scheme, 0) != 0)
        throw std::runtime_error("unsupported URL (expected http://): " + url);
    std::size_t start = scheme.size();
    std::size_t end = url.find('/', start);
    std::string authority = end == std::string::npos ? url.substr(start) : url.substr(start, end - start);
    base = end == std::string::npos ? "/" : url.substr(end);

    std::size_t colon = authority.find(':');
    if (colon == std::string::npos) {
        host = authority;
        port = 80;
    } else {
        host = authority.substr(0, colon);
        std::string p = authority.substr(colon + 1);
        if (p.empty()) throw std::runtime_error("missing port in URL: " + url);
        for (char c : p)
            if (c < '0' || c > '9') throw std::runtime_error("bad port in URL: " + url);
        port = std::stoi(p);
    }
    if (host.empty()) throw std::runtime_error("missing host in URL: " + url);
}

// ---- Request parsing ------------------------------------------------------

namespace {

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trim(const std::string& s) {
    std::size_t b = 0;
    std::size_t e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

}  // namespace

std::optional<std::string> HttpRequest::header(const std::string& name) const {
    std::string want = lower(name);
    for (const auto& kv : headers)
        if (kv.first == want) return kv.second;
    return std::nullopt;
}

std::optional<std::string> HttpRequest::query_arg(const std::string& name) const {
    if (query.empty()) return std::nullopt;
    std::size_t pos = 0;
    while (pos <= query.size()) {
        std::size_t next = query.find('&', pos);
        std::string pair = next == std::string::npos ? query.substr(pos) : query.substr(pos, next - pos);
        std::size_t eq = pair.find('=');
        std::string k = eq == std::string::npos ? pair : pair.substr(0, eq);
        std::string v = eq == std::string::npos ? "" : pair.substr(eq + 1);
        if (url_decode(k) == name) return url_decode(v);
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    return std::nullopt;
}

HttpRequest parse_request(const std::string& raw) {
    std::size_t header_end = raw.find("\r\n\r\n");
    if (header_end == std::string::npos)
        throw std::runtime_error("bad request: missing header terminator");

    std::string head = raw.substr(0, header_end);
    std::string body = raw.substr(header_end + 4);

    std::string::size_type line_start = 0;
    bool first = true;
    HttpRequest req;
    bool have_request_line = false;

    while (line_start <= head.size()) {
        std::size_t line_end = head.find('\n', line_start);
        std::string line = line_end == std::string::npos ? head.substr(line_start) : head.substr(line_start, line_end - line_start);
        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (first) {
            if (line.empty()) throw std::runtime_error("bad request: empty request line");
            std::size_t sp1 = line.find(' ');
            std::size_t sp2 = line.rfind(' ');
            if (sp1 == std::string::npos || sp2 == sp1)
                throw std::runtime_error("bad request: malformed request line");
            req.method = line.substr(0, sp1);
            std::string target = line.substr(sp1 + 1, sp2 - sp1 - 1);
            std::size_t q = target.find('?');
            if (q == std::string::npos) {
                req.path = target;
            } else {
                req.path = target.substr(0, q);
                req.query = target.substr(q + 1);
            }
            if (req.path.empty()) throw std::runtime_error("bad request: missing path");
            have_request_line = true;
            first = false;
        } else if (!line.empty()) {
            std::size_t colon = line.find(':');
            if (colon == std::string::npos) throw std::runtime_error("bad request: malformed header");
            std::string name = lower(trim(line.substr(0, colon)));
            std::string value = trim(line.substr(colon + 1));
            req.headers.emplace_back(name, value);
        }

        if (line_end == std::string::npos) break;
        line_start = line_end + 1;
    }
    if (!have_request_line) throw std::runtime_error("bad request: no request line");

    if (body.size() > kMaxHttpBody)
        throw HttpError(413, "payload_too_large", "request body too large");
    req.body = std::move(body);
    return req;
}

// ---- Response rendering ---------------------------------------------------

namespace {

const char* status_text(int status) {
    switch (status) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 413: return "Payload Too Large";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default: return "OK";
    }
}

}  // namespace

HttpResponse HttpResponse::json(int status, const std::string& body) {
    HttpResponse r;
    r.status = status;
    r.headers.push_back({"Content-Type", "application/json; charset=utf-8"});
    r.body = body;
    return r;
}

HttpResponse HttpResponse::html(const std::string& body) {
    HttpResponse r;
    r.status = 200;
    r.headers.push_back({"Content-Type", "text/html; charset=utf-8"});
    r.body = body;
    return r;
}

HttpResponse HttpResponse::text(int status, const std::string& body, const std::string& content_type) {
    HttpResponse r;
    r.status = status;
    r.headers.push_back({"Content-Type", content_type});
    r.body = body;
    return r;
}

std::string HttpResponse::render() const {
    std::string out;
    out += "HTTP/1.1 " + std::to_string(status) + " " + status_text(status) + "\r\n";
    bool have_len = false;
    for (const auto& kv : headers) {
        if (kv.first == "Content-Length") have_len = true;
        out += kv.first + ": " + kv.second + "\r\n";
    }
    if (!have_len) out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    out += "Connection: close\r\n\r\n";
    out += body;
    return out;
}

// ---- Socket transport -----------------------------------------------------

namespace {

bool set_timeout(int fd, int timeout_ms) {
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = static_cast<suseconds_t>((timeout_ms % 1000) * 1000);
    return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0;
}

bool send_all(int fd, const std::string& data) {
    std::size_t off = 0;
    while (off < data.size()) {
        ssize_t n = ::send(fd, data.data() + off, data.size() - off, 0);
        if (n <= 0) return false;
        off += static_cast<std::size_t>(n);
    }
    return true;
}

bool recv_some(int fd, char* buf, std::size_t cap, std::size_t* n_out) {
    ssize_t n = ::recv(fd, buf, cap, 0);
    if (n <= 0) return false;
    *n_out = static_cast<std::size_t>(n);
    return true;
}

std::optional<std::string> read_until_headers(int fd, int timeout_ms, std::string* head_out) {
    std::string head;
    char buf[4096];
    for (;;) {
        std::size_t pos = head.find("\r\n\r\n");
        if (pos != std::string::npos) {
            *head_out = head.substr(0, pos + 4);
            return head.substr(pos + 4);
        }
        if (head.size() > 1024 * 1024) return std::nullopt;
        std::size_t n = 0;
        if (!recv_some(fd, buf, sizeof(buf), &n)) return std::nullopt;
        head.append(buf, n);
        (void)timeout_ms;
    }
}

}  // namespace

int parse_status_line(const std::string& head) {
    std::size_t eol = head.find("\r\n");
    std::string status_line = eol == std::string::npos ? head : head.substr(0, eol);
    std::size_t sp1 = status_line.find(' ');
    std::size_t sp2 = status_line.rfind(' ');
    if (sp1 == std::string::npos || sp2 == std::string::npos || sp2 <= sp1 + 1)
        return -1;
    try {
        return std::stoi(status_line.substr(sp1 + 1, sp2 - sp1 - 1));
    } catch (...) {
        return -1;
    }
}

bool stream_body(int fd, std::string buf, const std::string& head,
                 const std::function<void(const char*, std::size_t)>& on_chunk,
                 std::string& out) {
    std::string lower_head = head;
    std::transform(lower_head.begin(), lower_head.end(), lower_head.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    auto fill = [&]() -> bool {
        char tmp[8192];
        std::size_t n = 0;
        if (!recv_some(fd, tmp, sizeof(tmp), &n)) return false;
        buf.append(tmp, n);
        return true;
    };
    auto emit = [&](const char* p, std::size_t n) {
        if (n == 0) return;
        out.append(p, n);
        if (on_chunk) on_chunk(p, n);
    };

    if (lower_head.find("transfer-encoding: chunked") != std::string::npos) {
        for (;;) {
            std::size_t eol;
            while ((eol = buf.find("\r\n")) == std::string::npos) {
                if (!fill()) return false;
            }
            std::string size_line = trim(buf.substr(0, eol));
            buf.erase(0, eol + 2);
            unsigned long size = 0;
            try {
                size = std::stoul(size_line, nullptr, 16);
            } catch (...) {
                return false;
            }
            if (size == 0) {
                while (buf.size() < 2) {
                    if (!fill()) return false;
                }
                return true;
            }
            while (buf.size() < static_cast<std::size_t>(size) + 2) {
                if (!fill()) return false;
            }
            emit(buf.data(), static_cast<std::size_t>(size));
            buf.erase(0, static_cast<std::size_t>(size) + 2);
        }
    }

    auto find_header = [&](const char* name) -> std::optional<std::string> {
        std::size_t pos = lower_head.find(name);
        if (pos == std::string::npos) return std::nullopt;
        std::size_t start = pos + std::strlen(name);
        std::size_t end = lower_head.find("\r\n", start);
        if (end == std::string::npos) end = lower_head.size();
        return trim(lower_head.substr(start, end - start));
    };

    std::optional<std::string> len_str = find_header("content-length:");
    if (len_str) {
        std::size_t want;
        try {
            want = static_cast<std::size_t>(std::stoul(*len_str, nullptr, 10));
        } catch (...) {
            return false;
        }
        std::size_t got = 0;
        auto take = [&]() {
            std::size_t n = std::min(buf.size(), want - got);
            if (n) {
                emit(buf.data(), n);
                buf.erase(0, n);
                got += n;
            }
        };
        take();
        while (got < want) {
            if (!fill()) return false;
            take();
        }
        return true;
    }

    if (!buf.empty()) emit(buf.data(), buf.size());
    buf.clear();
    for (;;) {
        char tmp[8192];
        std::size_t n = 0;
        if (!recv_some(fd, tmp, sizeof(tmp), &n)) break;
        emit(tmp, n);
    }
    return true;
}

std::optional<UpstreamResponse> SocketTransport::request(
    const std::string& host, int port, const std::string& method,
    const std::string& path,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& body) {
    return request_stream(host, port, method, path, headers, body, {});
}

std::optional<UpstreamResponse> SocketTransport::request_stream(
    const std::string& host, int port, const std::string& method,
    const std::string& path,
    const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& body,
    const std::function<void(const char*, std::size_t)>& on_chunk) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    std::string port_str = std::to_string(port);
    if (getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res) != 0 || res == nullptr)
        return std::nullopt;

    int fd = -1;
    for (addrinfo* a = res; a; a = a->ai_next) {
        fd = ::socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (fd < 0) continue;
        if (::connect(fd, a->ai_addr, a->ai_addrlen) == 0) break;
        ::close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) return std::nullopt;

    if (!set_timeout(fd, timeout_ms_)) {
        ::close(fd);
        return std::nullopt;
    }

    std::string req;
    req += method + " " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + ":" + port_str + "\r\n";
    for (const auto& kv : headers)
        req += kv.first + ": " + kv.second + "\r\n";
    bool has_len = std::any_of(headers.begin(), headers.end(),
                               [](const auto& kv) { return kv.first == "Content-Length"; });
    if (!body.empty() && !has_len)
        req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    req += "Connection: close\r\n\r\n";
    req += body;

    if (!send_all(fd, req)) {
        ::close(fd);
        return std::nullopt;
    }

    std::string head;
    std::optional<std::string> leftover = read_until_headers(fd, timeout_ms_, &head);
    if (!leftover) {
        ::close(fd);
        return std::nullopt;
    }

    int status = parse_status_line(head);
    if (status < 0) {
        ::close(fd);
        return std::nullopt;
    }

    std::string full;
    bool ok = stream_body(fd, *leftover, head, on_chunk, full);
    ::close(fd);
    if (!ok && full.empty()) return std::nullopt;

    UpstreamResponse r;
    r.status = status;
    r.body = std::move(full);
    return r;
}

}  // namespace la
