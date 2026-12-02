#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <string>

#include "agent.hpp"
#include "http.hpp"
#include "llm_client.hpp"
#include "schedule_store.hpp"
#include "task_store.hpp"

namespace la {

struct ApiContext {
    std::shared_ptr<TaskStore> store;
    std::shared_ptr<ScheduleStore> schedules;
    std::shared_ptr<Agent> agent;
    std::string token;
    std::string token_path;
    std::string llm_url;
    LlmClient::Options llm_opts;
    std::shared_ptr<HttpTransport> transport;
    std::function<void(const std::string& id)> spawn;
};

bool is_api_v1_path(const std::string& path);
bool is_sse_path(const std::string& method, const std::string& path);
bool parse_event_cursor(const HttpRequest& req, long long& since, HttpResponse& err);
bool authorize_ctx(const HttpRequest& req, ApiContext& ctx, HttpResponse& err);
HttpResponse handle_v1(const HttpRequest& req, ApiContext& ctx);
void stream_sse(int fd, const HttpRequest& req, ApiContext& ctx, std::atomic<bool>& running);

}  // namespace la
