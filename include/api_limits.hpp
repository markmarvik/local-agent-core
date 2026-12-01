#pragma once

#include <cstdlib>
#include <string>

namespace la {

inline constexpr int kApiVersionMajor = 1;
inline constexpr const char* kApiVersion = "v1";
inline constexpr const char* kServerVersion = "1.0.0";
inline constexpr int kApiDefaultPort = 18090;
inline constexpr int kTitleMax = 200;
inline constexpr int kPromptMax = 65536;
inline constexpr int kLimitDefault = 20;
inline constexpr int kLimitMax = 100;
inline constexpr int kEventPayloadMax = 4096;
inline constexpr int kResultMax = 4096;
inline constexpr int kSummaryMax = 2048;
inline constexpr int kIdempotencyKeyMax = 128;
inline constexpr int kApprovalIdMax = 40;
inline constexpr int kCwdMax = 1024;
inline constexpr int kProjectMax = 200;
inline constexpr int kTaskIdMax = 40;
inline constexpr long long kIdempotencyTtlMs = 24LL * 60 * 60 * 1000;

inline int api_port_from_env() {
    const char* v = std::getenv("LAC_API_PORT");
    if (!v || !*v) return kApiDefaultPort;
    try {
        int p = std::stoi(v);
        if (p > 0 && p < 65536) return p;
    } catch (...) {
    }
    return kApiDefaultPort;
}

inline std::string default_state_dir() {
    const char* home = std::getenv("HOME");
    std::string base = home && *home ? std::string(home) : std::string(".");
    return base + "/.local/share/local-agent-core";
}

inline std::string token_path_from_env() {
    const char* v = std::getenv("LAC_TOKEN_FILE");
    if (v && *v) return std::string(v);
    return default_state_dir() + "/api-token";
}

}  // namespace la
