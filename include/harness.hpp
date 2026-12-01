#pragma once

#include <memory>
#include <string>

#include "llm_client.hpp"
#include "pi_invoker.hpp"
#include "task_store.hpp"

namespace la {

struct HarnessOptions {
    LlmClient::Options llm;
    std::shared_ptr<HttpTransport> transport;
    PiRunner pi;
    long long context_tokens = 60000;
};

int run_harness(TaskStore& store, const std::string& id, HarnessOptions opts);

}  // namespace la
