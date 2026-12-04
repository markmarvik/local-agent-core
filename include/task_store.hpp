#pragma once

#include <functional>

#include <mutex>
#include <chrono>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "api_limits.hpp"
#include "http.hpp"
#include "json.hpp"
#include "llm_client.hpp"

namespace la {

long long process_start_time(long long pid);
bool process_matches(long long pid, long long start);

void set_paused_fail_for_test(bool fail);
void clear_paused_fail_for_test();


struct AgentNode {
    std::string id;
    std::string name;
    std::string role;
    std::string status;
};

struct Checkpoint {
    long long seq = 0;
    long long ts_ms = 0;
    std::string summary;
};

struct UsageTotals {
    std::optional<long long> prompt_tokens;
    std::optional<long long> completion_tokens;
    std::optional<long long> total_tokens;
    long long calls = 0;
    bool total_complete = true;
};

struct WorkItem {

    std::string id;
    std::string title;
    std::string prompt;
    std::string parent_id;
    std::string cwd;
    std::string project;
    std::string model;
    std::string state;
    std::string summary;
    std::string result;
    bool result_truncated = false;
    std::string error;
    std::string error_code;
    long long max_calls = 0;
    long long max_tokens = 0;
    long long max_prompt_tokens = 0;
    bool thinking_off = false;
    std::vector<AgentNode> agents;
    long long created_ms = 0;
    long long updated_ms = 0;
    long long started_ms = 0;
    long long ended_ms = 0;
    long long tokens_in = 0;
    long long tokens_out = 0;
    long long pid = 0;
    long long pid_start = 0;
    long long pi_pgid = 0;
    long long pi_start = 0;
    std::optional<Checkpoint> checkpoint;
    std::string approval_id;
    std::string approval_decision;
    bool paused = false;
    bool require_approval = false;
    bool supervise = false;
    std::string kind = "task";
    int panel_size = 0;
    std::vector<std::string> personas;
    std::string schedule_id;
    std::string git_base_sha;
    bool git_dirty_at_start = false;
    UsageTotals usage_totals;
    std::optional<LlmUsage> usage_last;
    std::vector<std::pair<std::string, UsageTotals>> usage_by_subagent;
};

struct EventRec {
    long long seq = 0;
    long long ts_ms = 0;
    std::string type;
    std::string task_id;
    Json data;
    bool truncated = false;
};

struct TaskPage {
    std::vector<WorkItem> tasks;
    std::string next_cursor;
};

struct EventPage {
    std::vector<EventRec> events;
    long long next_since = 0;
};

class TaskStore {
public:
    explicit TaskStore(std::string root);

    const std::string& root() const { return root_; }
    std::string task_dir(const std::string& id) const;

    static bool valid_id(const std::string& id);
    static bool valid_approval_id(const std::string& id);
    static bool valid_idempotency_key(const std::string& key);
    static std::string new_id(char prefix = 't');
    static long long now_ms();

    WorkItem create(const std::string& title, const std::string& prompt, const std::string& parent_id,
                    bool require_approval, const std::string& cwd = "",
                    const std::string& project = "", const std::string& schedule_id = "");
    std::optional<WorkItem> load(const std::string& id) const;
    void save(const WorkItem& item);
    TaskPage list(int limit, const std::string& cursor) const;

    EventRec append_event(const std::string& task_id, const std::string& type, Json data);
    EventRec record_llm_usage(WorkItem& item, LlmUsage usage);
    EventPage events(const std::string& task_id, long long since, int limit) const;
    EventPage all_events(long long since, int limit) const;

    enum class Idempotency { Created, Replay, Conflict };
    Idempotency check_idempotency(const std::string& key, const std::string& body, std::string& existing_id);
    void remember_idempotency(const std::string& key, const std::string& body, const std::string& task_id);

    Json public_json(const WorkItem& item) const;
    Json event_json(const EventRec& ev) const;
    Json compact_status(const WorkItem& item) const;

    void write_transcript(const std::string& id, const Json& transcript);
    bool request_cancel(const std::string& id);
    int acquire_worker_lock(const std::string& id) const;
    bool signal_pi_group(const WorkItem& item) const;
    bool worker_running(const std::string& id) const;
    bool set_paused(const std::string& id, bool paused);
    bool apply_approval(const std::string& id, const std::string& approval_id, bool approve, std::string& err_code);

private:
    Json item_to_json(const WorkItem& item) const;
    WorkItem item_from_json(const Json& j) const;
    void write_json_file(const std::string& path, const Json& j) const;
    Json read_json_file(const std::string& path) const;
    EventRec parse_event_line(const std::string& line) const;
    EventPage read_events_file(const std::string& path, const std::string& task_filter, long long since, int limit) const;
    Json truncate_data(Json data, bool& truncated) const;
    void prune_idempotency() const;
    bool update_control(const std::string& id, const std::function<bool(WorkItem&)>& fn);

    std::string root_;
    mutable std::recursive_mutex mu_;
};

HttpResponse api_error(int status, const std::string& code, const std::string& message);

}  // namespace la
