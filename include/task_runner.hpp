#pragma once

#include <csignal>

#include <memory>
#include <optional>
#include <string>

#include "cli.hpp"
#include "http.hpp"
#include "llm_client.hpp"
#include "task_store.hpp"

namespace la {

extern volatile std::sig_atomic_t g_worker_stop;


struct ServeEndpoint {
    long long pid = 0;
    int port = 0;
    std::string token_path;
};

struct ServeSubmit {
    bool reached = false;
    int status = 0;
    std::string body;
};

std::string serve_endpoint_path(const std::string& state_dir);
bool write_serve_endpoint(const std::string& state_dir, const ServeEndpoint& ep);
void remove_serve_endpoint(const std::string& state_dir, long long pid);
std::string serve_lock_path(const std::string& state_dir);
int hold_serve_lock(const std::string& state_dir);
bool serve_lock_held(const std::string& state_dir);
std::optional<ServeEndpoint> live_serve_endpoint(const std::string& state_dir);
ServeSubmit submit_via_serve(const ServeEndpoint& ep, const std::string& token, const std::string& body,
                             const std::string& idempotency_key, HttpTransport& transport);

bool prepare_respawn(TaskStore& store, const WorkItem& item);
int run_task_worker(TaskStore& store, const std::string& id, LlmClient::Options opts,
                    std::shared_ptr<HttpTransport> transport);

int open_worker_log(const std::string& path);
bool spawn_task_worker(const Cli& cli, const std::string& id, const std::string& exe, std::string& err);

}  // namespace la
