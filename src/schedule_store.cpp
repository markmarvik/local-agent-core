#include "schedule_store.hpp"
#include "cron.hpp"

#include <optional>
#include <cerrno>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <stdexcept>

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <filesystem>

namespace la {

namespace {

constexpr int kScheduleMax = 50;


class DirLock {
public:
    explicit DirLock(const std::string& dir) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        fd_ = ::open((dir + "/.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ >= 0) {
            while (::flock(fd_, LOCK_EX) != 0 && errno == EINTR) {
            }
        }
    }
    ~DirLock() {
        if (fd_ >= 0) {
            ::flock(fd_, LOCK_UN);
            ::close(fd_);
        }
    }
    DirLock(const DirLock&) = delete;
    DirLock& operator=(const DirLock&) = delete;

private:
    int fd_ = -1;
};

void atomic_write(const std::string& path, const std::string& body) {
    std::string tmp = path + ".tmp." + std::to_string(::getpid());
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("cannot write " + path);
    out << body;
    out.close();
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) throw std::runtime_error("cannot rename " + path);
}

std::string slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

ScheduleStore::ScheduleStore(std::string root) : root_(std::move(root)) {
    std::filesystem::create_directories(root_ + "/schedules");
}

bool ScheduleStore::valid_id(const std::string& id) {
    if (id.size() < 8 || id.size() > 40) return false;
    if (id[0] != 's') return false;
    for (std::size_t i = 1; i < id.size(); ++i) {
        char c = id[i];
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') return false;
    }
    return true;
}

std::string ScheduleStore::path_for(const std::string& id) const {
    return root_ + "/schedules/" + id + ".json";
}

Json ScheduleStore::to_json(const Schedule& s) const {
    Json j = Json::object();
    j.set("id", s.id);
    j.set("title", s.title);
    j.set("prompt", s.prompt);
    j.set("cron", s.cron);
    j.set("cwd", s.cwd);
    j.set("enabled", s.enabled);
    j.set("require_approval", s.require_approval);
    j.set("model", s.model);
    j.set("goal", s.goal);
    j.set("gate", s.gate);
    Json deps = Json::array();
    for (const auto& d : s.depends_on) deps.push_back(Json(d));
    j.set("depends_on", std::move(deps));
    Json agents = Json::array();
    for (const auto& a : s.agents) agents.push_back(a);
    j.set("agents", std::move(agents));
    j.set("next_run_ms", s.next_run_ms);
    j.set("last_run_ms", s.last_run_ms);
    j.set("last_task_id", s.last_task_id);
    j.set("last_state", s.last_state);
    j.set("created_ms", s.created_ms);
    j.set("updated_ms", s.updated_ms);
    return j;
}

Schedule ScheduleStore::from_json(const Json& j) const {
    Schedule s;
    s.id = j.at("id").as_string();
    s.title = j.at("title").as_string();
    s.prompt = j.at("prompt").as_string();
    s.cron = j.at("cron").as_string();
    s.cwd = j.at("cwd").as_string();
    s.enabled = j.at("enabled").as_bool(true);
    s.require_approval = j.at("require_approval").as_bool(false);
    s.model = j.at("model").as_string();
    s.goal = j.at("goal").as_string();
    if (j.at("gate").is_object()) s.gate = j.at("gate");
    const Json& deps = j.at("depends_on");
    if (deps.is_array()) {
        for (std::size_t i = 0; i < deps.size(); ++i)
            if (deps.at(i).is_string()) s.depends_on.push_back(deps.at(i).as_string());
    }
    const Json& agents = j.at("agents");
    if (agents.is_array()) {
        for (std::size_t i = 0; i < agents.size(); ++i)
            if (agents.at(i).is_object()) s.agents.push_back(agents.at(i));
    }
    s.next_run_ms = j.at("next_run_ms").as_int();
    s.last_run_ms = j.at("last_run_ms").as_int();
    s.last_task_id = j.at("last_task_id").as_string();
    s.last_state = j.at("last_state").as_string();
    s.created_ms = j.at("created_ms").as_int();
    s.updated_ms = j.at("updated_ms").as_int();
    return s;
}

Json ScheduleStore::public_json(const Schedule& s) const {
    Json j = Json::object();
    j.set("id", s.id);
    j.set("title", s.title);
    j.set("prompt", s.prompt);
    j.set("cron", s.cron);
    if (s.cwd.empty())
        j.set("cwd", nullptr);
    else
        j.set("cwd", s.cwd);
    j.set("enabled", s.enabled);
    j.set("require_approval", s.require_approval);
    if (s.model.empty())
        j.set("model", nullptr);
    else
        j.set("model", s.model);
    j.set("goal", s.goal);
    j.set("gate", s.gate);
    Json deps = Json::array();
    for (const auto& d : s.depends_on) deps.push_back(Json(d));
    j.set("depends_on", std::move(deps));
    Json agents = Json::array();
    for (const auto& a : s.agents) agents.push_back(a);
    j.set("agents", std::move(agents));
    j.set("next_run_ms", s.next_run_ms);
    if (s.last_run_ms == 0)
        j.set("last_run_ms", nullptr);
    else
        j.set("last_run_ms", s.last_run_ms);
    if (s.last_task_id.empty())
        j.set("last_task_id", nullptr);
    else
        j.set("last_task_id", s.last_task_id);
    if (s.last_state.empty())
        j.set("last_state", nullptr);
    else
        j.set("last_state", s.last_state);
    j.set("created_ms", s.created_ms);
    j.set("updated_ms", s.updated_ms);
    return j;
}

void ScheduleStore::save_locked(const Schedule& s) const {
    atomic_write(path_for(s.id), to_json(s).dump(2));
}

std::optional<Schedule> ScheduleStore::load_locked(const std::string& id) const {
    if (!valid_id(id)) return std::nullopt;
    std::string path = path_for(id);
    if (!std::filesystem::is_regular_file(path)) return std::nullopt;
    try {
        Schedule s = from_json(Json::parse(slurp(path)));
        s.id = id;
        return s;
    } catch (...) {
        return std::nullopt;
    }
}

bool ScheduleStore::recompute_next(Schedule& s, long long after_ms, std::string& err_code,
                                   std::string& err_msg) const {
    auto next = cron_next_ms(s.cron, after_ms);
    if (!next) {
        err_code = "invalid_cron";
        err_msg = "cannot compute next run";
        return false;
    }
    s.next_run_ms = *next;
    return true;
}

std::vector<Schedule> ScheduleStore::list() const {
    std::lock_guard<std::mutex> lock(mu_);
    DirLock dirlock(root_ + "/schedules");
    std::vector<Schedule> out;
    std::error_code ec;
    for (auto& ent : std::filesystem::directory_iterator(root_ + "/schedules", ec)) {
        if (!ent.is_regular_file(ec)) continue;
        auto name = ent.path().filename().string();
        if (name.size() < 6 || name.substr(name.size() - 5) != ".json") continue;
        std::string id = name.substr(0, name.size() - 5);
        auto s = load_locked(id);
        if (s) out.push_back(*s);
    }
    std::sort(out.begin(), out.end(), [](const Schedule& a, const Schedule& b) {
        if (a.created_ms != b.created_ms) return a.created_ms < b.created_ms;
        return a.id < b.id;
    });
    return out;
}

std::optional<Schedule> ScheduleStore::load(const std::string& id) const {
    std::lock_guard<std::mutex> lock(mu_);
    DirLock dirlock(root_ + "/schedules");
    return load_locked(id);
}

std::optional<Schedule> ScheduleStore::create(const std::string& title, const std::string& prompt,
                                              const std::string& cron, const std::string& cwd, bool enabled,
                                              bool require_approval, const std::string& model,
                                              std::string& err_code, std::string& err_msg) {
    err_code.clear();
    err_msg.clear();
    if (prompt.empty()) {
        err_code = "invalid_request";
        err_msg = "missing or empty prompt";
        return std::nullopt;
    }
    CronExpr expr;
    if (!parse_cron(cron, expr, err_msg)) {
        err_code = "invalid_cron";
        if (err_msg.empty()) err_msg = "invalid cron";
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mu_);
    DirLock dirlock(root_ + "/schedules");
    int n = 0;
    std::error_code ec;
    for (auto& ent : std::filesystem::directory_iterator(root_ + "/schedules", ec)) {
        if (!ent.is_regular_file(ec)) continue;
        auto name = ent.path().filename().string();
        if (name.size() < 6 || name.substr(name.size() - 5) != ".json") continue;
        if (valid_id(name.substr(0, name.size() - 5))) ++n;
    }
    if (n >= kScheduleMax) {
        err_code = "schedule_limit";
        err_msg = "at most 50 schedules are allowed";
        return std::nullopt;
    }
    Schedule s;
    s.id = TaskStore::new_id('s');
    s.title = title.empty() ? "untitled" : title;
    s.prompt = prompt;
    s.cron = cron;
    s.cwd = cwd;
    s.enabled = enabled;
    s.require_approval = require_approval;
    s.model = model;
    s.created_ms = current_now_ms();
    s.updated_ms = s.created_ms;
    if (!recompute_next(s, s.created_ms, err_code, err_msg)) return std::nullopt;
    save_locked(s);
    return s;
}

std::optional<Schedule> ScheduleStore::update(const std::string& id, const std::optional<std::string>& title,
                                              const std::optional<std::string>& prompt,
                                              const std::optional<std::string>& cron,
                                              const std::optional<std::string>& cwd,
                                              const std::optional<bool>& enabled,
                                              const std::optional<bool>& require_approval,
                                              const std::optional<std::string>& model, std::string& err_code,
                                              std::string& err_msg) {
    err_code.clear();
    err_msg.clear();
    if (!valid_id(id)) {
        err_code = "not_found";
        err_msg = "schedule not found";
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mu_);
    DirLock dirlock(root_ + "/schedules");
    auto cur = load_locked(id);
    if (!cur) {
        err_code = "not_found";
        err_msg = "schedule not found";
        return std::nullopt;
    }
    Schedule s = *cur;
    bool cron_changed = false;
    if (title) s.title = title->empty() ? "untitled" : *title;
    if (prompt) {
        if (prompt->empty()) {
            err_code = "invalid_request";
            err_msg = "missing or empty prompt";
            return std::nullopt;
        }
        s.prompt = *prompt;
    }
    if (cron) {
        CronExpr expr;
        if (!parse_cron(*cron, expr, err_msg)) {
            err_code = "invalid_cron";
            if (err_msg.empty()) err_msg = "invalid cron";
            return std::nullopt;
        }
        if (s.cron != *cron) cron_changed = true;
        s.cron = *cron;
    }
    if (cwd) s.cwd = *cwd;
    bool was_enabled = s.enabled;
    if (enabled) s.enabled = *enabled;
    if (require_approval) s.require_approval = *require_approval;
    if (model) s.model = *model;
    s.updated_ms = current_now_ms();
    if (cron_changed || (!was_enabled && s.enabled)) {
        if (!recompute_next(s, s.updated_ms, err_code, err_msg)) return std::nullopt;
    }
    save_locked(s);
    return s;
}

std::optional<Schedule> ScheduleStore::set_enabled(const std::string& id, bool enabled, std::string& err_code,
                                                   std::string& err_msg) {
    return update(id, std::nullopt, std::nullopt, std::nullopt, std::nullopt, enabled, std::nullopt, std::nullopt,
                  err_code, err_msg);
}

std::optional<Schedule> ScheduleStore::remove(const std::string& id, std::string& err_code, std::string& err_msg) {
    err_code.clear();
    err_msg.clear();
    if (!valid_id(id)) {
        err_code = "not_found";
        err_msg = "schedule not found";
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mu_);
    DirLock dirlock(root_ + "/schedules");
    auto cur = load_locked(id);
    if (!cur) {
        err_code = "not_found";
        err_msg = "schedule not found";
        return std::nullopt;
    }
    std::error_code ec;
    std::filesystem::remove(path_for(id), ec);
    if (ec) {
        err_code = "internal_error";
        err_msg = "failed to delete schedule";
        return std::nullopt;
    }
    return cur;
}

int ScheduleStore::fire_due(TaskStore& tasks, long long now_ms, const std::function<void(const std::string&)>& spawn) {
    std::lock_guard<std::mutex> lock(mu_);
    DirLock dirlock(root_ + "/schedules");
    std::vector<Schedule> due;
    std::error_code ec;
    for (auto& ent : std::filesystem::directory_iterator(root_ + "/schedules", ec)) {
        if (!ent.is_regular_file(ec)) continue;
        auto name = ent.path().filename().string();
        if (name.size() < 6 || name.substr(name.size() - 5) != ".json") continue;
        auto s = load_locked(name.substr(0, name.size() - 5));
        if (!s || !s->enabled) continue;
        if (s->next_run_ms > 0 && s->next_run_ms <= now_ms) due.push_back(*s);
    }
    int n = 0;
    for (auto& s : due) {
        WorkItem item = tasks.create(s.title, s.prompt, "", s.require_approval, s.cwd, "", s.id);
        if (!s.model.empty()) {
            item.model = s.model;
            tasks.save(item);
        }
        if (spawn) spawn(item.id);
        auto fresh = tasks.load(item.id);
        s.last_run_ms = now_ms;
        s.last_task_id = item.id;
        s.last_state = fresh ? fresh->state : item.state;
        std::string ecode, emsg;
        if (!recompute_next(s, now_ms, ecode, emsg)) s.next_run_ms = 0;
        s.updated_ms = now_ms;
        save_locked(s);
        ++n;
    }
    return n;
}

}  // namespace la
