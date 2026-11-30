#include "scheduler.hpp"
#include <iostream>

void Scheduler::add_job(const std::string& cron, const std::string& agent_id, const std::string& prompt) {
    ScheduledJob job;
    job.id = "job-" + std::to_string(jobs_.size());
    job.cron = cron;
    job.agent_id = agent_id;
    job.prompt = prompt;
    job.next_run = compute_next(cron);
    jobs_.push_back(job);
}

void Scheduler::tick() {
    auto now = std::chrono::system_clock::now();
    for (auto& job : jobs_) {
        if (now >= job.next_run) {
            std::cout << "[scheduler] running job " << job.id << " for agent " << job.agent_id << "\n";
            // TODO: inject prompt into the agent and trigger a turn
            job.next_run = compute_next(job.cron);
        }
    }
}

std::vector<ScheduledJob> Scheduler::due_jobs() const { return {}; }

std::chrono::system_clock::time_point Scheduler::compute_next(const std::string& cron) {
    // Very simple: treat "every Nh" or just add 1 hour for now
    return std::chrono::system_clock::now() + std::chrono::hours(1);
}
