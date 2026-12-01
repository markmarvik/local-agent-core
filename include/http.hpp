#pragma once

#include <cstddef>
#include <functional>
#include <stdexcept>
#include <optional>
#include <string>
#include <vector>

namespace la {

constexpr std::size_t kMaxHttpBody = 10 * 1024 * 1024;

class HttpError : public std::runtime_error {
public:
    HttpError(int status, std::string code, const std::string& message)
        : std::runtime_error(message), status_(status), code_(std::move(code)) {}
    int status() const { return status_; }
    const std::string& code() const { return code_; }

private:
    int status_ = 400;
    std::string code_;
};

// ---- Client-side ----------------------------------------------------------

// Result of an outgoing HTTP request performed through an HttpTransport.
struct UpstreamResponse {
    int status = 0;
    std::string body;
};

// Abstraction over the network so unit tests can mock it (no live vLLM
// needed during verify.sh).
class HttpTransport {
public:
    virtual ~HttpTransport() = default;

    // Perform an HTTP/1.1 request. Returns nullopt when the peer is
    // unreachable or the connection/read times out.
    virtual std::optional<UpstreamResponse> request(
        const std::string& host, int port, const std::string& method,
        const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& headers,
        const std::string& body) = 0;

    virtual std::optional<UpstreamResponse> request_stream(
        const std::string& host, int port, const std::string& method,
        const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& headers,
        const std::string& body,
        const std::function<void(const char*, std::size_t)>& on_chunk) {
        auto r = request(host, port, method, path, headers, body);
        if (r && on_chunk && !r->body.empty())
            on_chunk(r->body.data(), r->body.size());
        return r;
    }
};

// Real implementation over POSIX sockets with a hard timeout.
class SocketTransport : public HttpTransport {
public:
    explicit SocketTransport(int timeout_ms = 600000) : timeout_ms_(timeout_ms) {}

    std::optional<UpstreamResponse> request(
        const std::string& host, int port, const std::string& method,
        const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& headers,
        const std::string& body) override;

    std::optional<UpstreamResponse> request_stream(
        const std::string& host, int port, const std::string& method,
        const std::string& path,
        const std::vector<std::pair<std::string, std::string>>& headers,
        const std::string& body,
        const std::function<void(const char*, std::size_t)>& on_chunk) override;

private:
    int timeout_ms_;
};

// ---- Server-side ----------------------------------------------------------

struct HttpRequest {
    std::string method;
    std::string path;      // path without query string
    std::string query;     // raw query string (empty when none)
    std::vector<std::pair<std::string, std::string>> headers;  // lowercased names
    std::string body;

    // Case-insensitive lookup; names are stored lowercased.
    std::optional<std::string> header(const std::string& name) const;

    // URL-decoded query parameter (percent and '+' decoding).
    std::optional<std::string> query_arg(const std::string& name) const;
};

struct HttpResponse {
    int status = 200;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;

    static HttpResponse json(int status, const std::string& body);
    static HttpResponse html(const std::string& body);
    static HttpResponse text(int status, const std::string& body,
                             const std::string& content_type);

    // Renders the full on-the-wire HTTP/1.1 response.
    std::string render() const;
};

// Parses a raw HTTP/1.1 request (headers + body). Throws std::runtime_error
// on malformed input.
HttpRequest parse_request(const std::string& raw);

// Percent-decodes a string, treating '+' as a space.
std::string url_decode(const std::string& s);

// Splits "http://host:port/base" into host, port and base path.
// Throws std::runtime_error on anything that is not a plain http:// URL.
void parse_http_url(const std::string& url, std::string& host, int& port, std::string& base);

}  // namespace la
