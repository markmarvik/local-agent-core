#pragma once

#include <csignal>

#include <memory>
#include <string>

#include "cli.hpp"
#include "http.hpp"
#include "llm_client.hpp"
#include "task_store.hpp"

namespace la {

extern volatile std::sig_atomic_t g_worker_stop;


int run_task_worker(TaskStore& store, const std::string& id, LlmClient::Options opts,
                    std::shared_ptr<HttpTransport> transport);

int open_worker_log(const std::string& path);
bool spawn_task_worker(const Cli& cli, const std::string& id, const std::string& exe, std::string& err);

}  // namespace la
