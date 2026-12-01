#pragma once

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "json.hpp"
#include "llm_client.hpp"

namespace la {

struct SubAgent {
    std::string name;
    std::string role;
    std::string status = "idle";  // "idle" | "active" | "done"
    long long turns = 0;

    Json to_json() const {
        Json j = Json::object();
        j.set("name", name);
        j.set("role", role);
        j.set("status", status);
        j.set("turns", turns);
        return j;
    }
};

struct Task {
    long long id = 0;
    std::string name;
    std::string schedule;
    std::string status = "pending";  // "pending" | "due" | "done"
    long long last_run_ms = 0;

    Json to_json() const {
        Json j = Json::object();
        j.set("id", id);
        j.set("name", name);
        j.set("schedule", schedule);
        j.set("status", status);
        j.set("last_run_ms", last_run_ms);
        return j;
    }
};

struct Event {
    long long id = 0;
    long long ts_ms = 0;
    std::string type;   // "chat" | "tool" | "subagent" | "compaction" | "system"
    std::string agent;
    std::string detail;

    Json to_json() const {
        Json j = Json::object();
        j.set("id", id);
        j.set("ts_ms", ts_ms);
        j.set("type", type);
        j.set("agent", agent);
        j.set("detail", detail);
        return j;
    }
};

struct TurnResult {
    std::string reply;
    long long tokens_in = 0;
    long long tokens_out = 0;
    LlmUsage usage;
};

struct CompactionRecord {
    std::string agent;
    long long before_tokens = 0;
    long long after_tokens = 0;
    long long index = 0;
};

// The "Head of Staff": owns the conversation, dispatches sub-agents,
// tracks context usage, scheduled tasks and the live event log.
class Agent {
public:
    static long long now_ms();
    static long long estimate_tokens(const std::string& text);

    struct Config {
        long long context_tokens = 163840;
        std::string role_preamble;
        long long compact_at = 0;
        long long reply_reserve = 4096;
    };

    explicit Agent(std::shared_ptr<LlmClient> llm, std::string name = "Head of Staff");
    Agent(std::shared_ptr<LlmClient> llm, std::string name, Config cfg);

    // Runs one conversation turn through the LLM. Throws LlmError on any
    // upstream problem (unreachable, busy, bad envelope).
    TurnResult run_turn(const std::string& prompt);

    // Read-only views (safe to call from any thread).
    Json state_json() const;
    Json events_json(long long since_id) const;
    long long last_event_id() const;
    const std::string& name() const { return name_; }
    std::string system_prompt() const;
    std::vector<LlmMessage> history_snapshot() const;

    void record_event(const std::string& type, const std::string& agent, const std::string& detail);
    void compact_if_needed();
    void compact_now();
    std::vector<CompactionRecord> take_compactions();

    // Persistence: JSON snapshot of everything the web UI shows.
    Json export_state() const;
    void import_state(const Json& j);

private:
    void compact_history_locked();

    std::shared_ptr<LlmClient> llm_;
    std::string name_;

    mutable std::mutex mu_;
    std::vector<LlmMessage> history_;
    std::vector<SubAgent> subagents_;
    std::vector<Task> tasks_;
    std::vector<Event> events_;
    long long tokens_in_total_ = 0;
    long long tokens_out_total_ = 0;
    long long compactions_ = 0;
    std::vector<CompactionRecord> pending_compactions_;
    long long next_event_id_ = 1;
    long long next_task_id_ = 1;
    long long created_ms_ = 0;
    int subagent_rr_ = 0;
    Config cfg_;
    long long estimate_history_tokens_locked() const;
};

}  // namespace la
