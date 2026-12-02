#pragma once

#include <memory>
#include <string>
#include <vector>

#include "json.hpp"

#include "llm_client.hpp"
#include "pi_invoker.hpp"
#include "task_store.hpp"

namespace la {

struct PanelSpec {
    bool panel = false;
    int size = 0;
    std::vector<std::string> personas;
};

bool parse_panel_spec(const Json& body, PanelSpec& spec, std::string& err);
long long panel_context_tokens();


struct HarnessOptions {
    LlmClient::Options llm;
    std::shared_ptr<HttpTransport> transport;
    PiRunner pi;
    long long context_tokens = 0;
};

struct SupervisorStep {
    std::string id;
    std::string role;
    std::string prompt;
};

struct SupervisorDecision {
    std::string decision;
    std::string reason;
    std::string guidance;
    std::vector<SupervisorStep> plan;
};

SupervisorDecision parse_supervisor_decision(const std::string& text);
bool supervise_by_default();
int supervisor_max_retries();
int supervisor_max_redirects();
long long supervisor_context_tokens();

int run_harness(TaskStore& store, const std::string& id, HarnessOptions opts);

}  // namespace la
