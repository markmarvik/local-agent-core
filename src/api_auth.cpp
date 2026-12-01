#include "api_auth.hpp"
#include <cstdlib>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace la {

bool token_equals(std::string_view a, std::string_view b) {
    volatile unsigned char acc = static_cast<unsigned char>(a.size() != b.size());
    const std::size_t n = a.size() > b.size() ? a.size() : b.size();
    for (std::size_t i = 0; i < n; ++i) {
        unsigned char ca = i < a.size() ? static_cast<unsigned char>(a[i]) : 0;
        unsigned char cb = i < b.size() ? static_cast<unsigned char>(b[i]) : 0;
        acc = static_cast<unsigned char>(acc | (ca ^ cb));
    }
    return acc == 0;
}

static std::string random_hex(std::size_t nbytes) {
    std::ifstream in("/dev/urandom", std::ios::binary);
    if (!in) throw std::runtime_error("cannot read /dev/urandom");
    std::string raw(nbytes, '\0');
    in.read(raw.data(), static_cast<std::streamsize>(nbytes));
    if (in.gcount() != static_cast<std::streamsize>(nbytes))
        throw std::runtime_error("short read from /dev/urandom");
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.resize(nbytes * 2);
    for (std::size_t i = 0; i < nbytes; ++i) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        out[i * 2] = kHex[c >> 4];
        out[i * 2 + 1] = kHex[c & 0xf];
    }
    return out;
}

std::string load_api_token(const std::string& path) {
    std::filesystem::path p(path);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec))
        throw std::runtime_error("API token file is missing");
    struct stat st {};
    if (::stat(p.c_str(), &st) != 0)
        throw std::runtime_error("cannot stat API token file");
    if (st.st_mode & (S_IRGRP | S_IWGRP | S_IXGRP | S_IROTH | S_IWOTH | S_IXOTH))
        throw std::runtime_error("API token file is group- or world-readable");
    std::ifstream in(p);
    std::string tok((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    while (!tok.empty() && (tok.back() == '\n' || tok.back() == '\r' || tok.back() == ' ' || tok.back() == '\t'))
        tok.pop_back();
    if (tok.size() < 16)
        throw std::runtime_error("API token file is invalid");
    return tok;
}

std::string llm_key_path_from_env() {
    const char* p = std::getenv("LAC_LLM_API_KEY_FILE");
    if (p && *p) return p;
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    std::string base;
    if (xdg && *xdg) {
        base = xdg;
    } else {
        const char* home = std::getenv("HOME");
        base = std::string(home && *home ? home : ".") + "/.config";
    }
    return base + "/local-agent-core/llm-api-key";
}

std::string resolve_llm_api_key(const std::string& explicit_key, std::string& warning) {
    warning.clear();
    if (!explicit_key.empty()) return explicit_key;
    const char* env = std::getenv("LAC_LLM_API_KEY");
    if (env && *env) return env;
    std::string path = llm_key_path_from_env();
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return {};
    if (!S_ISREG(st.st_mode)) {
        warning = "LLM API key file is not a regular file; ignoring it";
        return {};
    }
    if (st.st_uid != ::getuid()) {
        warning = "LLM API key file is not owned by the current user; ignoring it";
        return {};
    }
    if (st.st_mode & (S_IRWXG | S_IRWXO)) {
        warning = "LLM API key file is group- or world-accessible; chmod 600 it";
        return {};
    }
    std::ifstream in(path, std::ios::binary);
    std::string key((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    while (!key.empty() && (key.back() == '\n' || key.back() == '\r' || key.back() == ' ' || key.back() == '\t'))
        key.pop_back();
    return key;
}

std::string load_or_create_api_token(const std::string& path) {
    std::filesystem::path p(path);
    std::error_code ec;
    if (p.has_parent_path())
        std::filesystem::create_directories(p.parent_path(), ec);
    if (std::filesystem::is_regular_file(p, ec))
        return load_api_token(path);
    std::string tok = random_hex(32);
    std::string tmp = path + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, S_IRUSR | S_IWUSR);
    if (fd < 0) throw std::runtime_error("cannot create api token file");
    if (::fchmod(fd, S_IRUSR | S_IWUSR) != 0) {
        ::close(fd);
        throw std::runtime_error("cannot set api token file mode");
    }
    ssize_t n = ::write(fd, tok.data(), tok.size());
    ::close(fd);
    if (n != static_cast<ssize_t>(tok.size())) {
        std::filesystem::remove(tmp, ec);
        throw std::runtime_error("cannot write api token file");
    }
    std::filesystem::rename(tmp, p, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        throw std::runtime_error("cannot install api token file");
    }
    return tok;
}

std::optional<std::string> bearer_token(const HttpRequest& req) {
    auto h = req.header("authorization");
    if (!h) return std::nullopt;
    const std::string& v = *h;
    const std::string prefix = "Bearer ";
    if (v.size() < prefix.size()) return std::nullopt;
    if (v.compare(0, 7, "Bearer ") != 0 && v.compare(0, 7, "bearer ") != 0) return std::nullopt;
    std::string tok = v.substr(7);
    while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t')) tok.erase(tok.begin());
    if (tok.empty()) return std::nullopt;
    return tok;
}

bool authorize_bearer(const HttpRequest& req, const std::string& expected) {
    if (expected.empty()) return false;
    auto tok = bearer_token(req);
    if (!tok) return false;
    return token_equals(*tok, expected);
}

}  // namespace la
