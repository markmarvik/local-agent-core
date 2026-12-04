#pragma once

#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "json.hpp"
#include "task_store.hpp"

namespace la {

struct Schedule {
    std::string id;
    std::string title;
    std::string prompt;
    std::string cron;
    std::string cwd;
    bool enabled = true;
    bool require_approval = false;
    std::string model;
    std::string goal;
    Json gate;
    std::vector<std::string> depends_on;
    std::vector<Json> agents;
    long long next_run_ms = 0;
    long long last_run_ms = 0;
    std::string last_task_id;
    std::string last_state;
    long long created_ms = 0;
    long long updated_ms = 0;
};

class ScheduleStore {
public:
    explicit ScheduleStore(std::string root);

    static bool valid_id(const std::string& id);

    std::vector<Schedule> list() const;
    std::optional<Schedule> load(const std::string& id) const;
    std::optional<Schedule> create(const std::string& title, const std::string& prompt,
                                   const std::string& cron, const std::string& cwd, bool enabled,
                                   bool require_approval, const std::string& model, std::string& err_code,
                                   std::string& err_msg);
    std::optional<Schedule> update(const std::string& id, const std::optional<std::string>& title,
                                   const std::optional<std::string>& prompt,
                                   const std::optional<std::string>& cron,
                                   const std::optional<std::string>& cwd, const std::optional<bool>& enabled,
                                   const std::optional<bool>& require_approval,
                                   const std::optional<std::string>& model, std::string& err_code,
                                   std::string& err_msg);
    std::optional<Schedule> set_enabled(const std::string& id, bool enabled, std::string& err_code,
                                        std::string& err_msg);
    std::optional<Schedule> remove(const std::string& id, std::string& err_code, std::string& err_msg);
    Json public_json(const Schedule& s) const;
    int fire_due(TaskStore& tasks, long long now_ms, const std::function<void(const std::string&)>& spawn);

private:
    std::string path_for(const std::string& id) const;
    Schedule from_json(const Json& j) const;
    Json to_json(const Schedule& s) const;
    void save_locked(const Schedule& s) const;
    std::optional<Schedule> load_locked(const std::string& id) const;
    bool recompute_next(Schedule& s, long long after_ms, std::string& err_code, std::string& err_msg) const;

    std::string root_;
    mutable std::mutex mu_;
};

}  // namespace la
