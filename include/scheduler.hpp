#pragma once

#include <string>
#include <vector>
#include <chrono>

struct ScheduledJob {
    std::string id;
    std::string cron;          // simple: "every 1h", "daily 08:00", or full cron later
    std::string agent_id;
    std::string prompt;
    std::chrono::system_clock::time_point next_run;
};

class Scheduler {
public:
    void add_job(const std::string& cron, const std::string& agent_id, const std::string& prompt);
    void tick();  // call frequently from main loop; runs any due jobs

    std::vector<ScheduledJob> due_jobs() const;

private:
    std::vector<ScheduledJob> jobs_;
    // Simple next-run calculation (expand later)
    std::chrono::system_clock::time_point compute_next(const std::string& cron);
};
