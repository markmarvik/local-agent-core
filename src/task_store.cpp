#include "task_store.hpp"
#include "cron.hpp"
#include "git_work.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>

namespace la {

namespace {

std::atomic<bool> g_paused_fail{false};

constexpr const char* kStates[] = {
    "queued", "running", "waiting_approval", "done", "failed", "canceled"};

bool known_state(const std::string& s) {
    for (auto* k : kStates)
        if (s == k) return true;
    return false;
}

bool terminal_state(const std::string& s) {
    return s == "done" || s == "failed" || s == "canceled";
}

class TaskFileLock {
public:
    explicit TaskFileLock(const std::string& dir) {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        fd_ = ::open((dir + "/.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0) throw std::runtime_error("cannot open task lock");
        while (::flock(fd_, LOCK_EX) != 0) {
            if (errno != EINTR) {
                ::close(fd_);
                throw std::runtime_error("cannot lock task");
            }
        }
    }
    ~TaskFileLock() {
        ::flock(fd_, LOCK_UN);
        ::close(fd_);
    }
    TaskFileLock(const TaskFileLock&) = delete;
    TaskFileLock& operator=(const TaskFileLock&) = delete;

private:
    int fd_ = -1;
};

WorkItem merge_control(WorkItem incoming, const WorkItem& disk) {
    incoming.paused = disk.paused;
    if (incoming.approval_id == disk.approval_id && !disk.approval_decision.empty())
        incoming.approval_decision = disk.approval_decision;
    if (terminal_state(disk.state)) {
        incoming.state = disk.state;
        incoming.error = disk.error;
        incoming.ended_ms = disk.ended_ms;
    }
    return incoming;
}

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

std::string hex64(uint64_t v) {
    static const char* h = "0123456789abcdef";
    std::string o(16, '0');
    for (int i = 15; i >= 0; --i) {
        o[i] = h[v & 0xf];
        v >>= 4;
    }
    return o;
}

uint64_t fnv1a64(const std::string& s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

class EventFileLock {
public:
    explicit EventFileLock(const std::string& path) {
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd_ < 0) throw std::runtime_error("cannot open event lock");
        while (::flock(fd_, LOCK_EX) != 0) {
            if (errno != EINTR) {
                ::close(fd_);
                throw std::runtime_error("cannot lock events");
            }
        }
    }
    ~EventFileLock() {
        ::flock(fd_, LOCK_UN);
        ::close(fd_);
    }
    EventFileLock(const EventFileLock&) = delete;
    EventFileLock& operator=(const EventFileLock&) = delete;

private:
    int fd_ = -1;
};

long long read_seq(const std::string& path) {
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    char buf[32] = {};
    ssize_t n = ::read(fd, buf, sizeof(buf) - 1);
    ::close(fd);
    if (n <= 0) return 0;
    long long v = 0;
    for (ssize_t i = 0; i < n && buf[i] >= '0' && buf[i] <= '9'; ++i) v = v * 10 + (buf[i] - '0');
    return v;
}

void write_seq(const std::string& path, long long seq) {
    std::string tmp = path + ".tmp";
    int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) throw std::runtime_error("cannot write event seq");
    std::string body = std::to_string(seq) + "\n";
    ssize_t n = ::write(fd, body.data(), body.size());
    ::close(fd);
    if (n != static_cast<ssize_t>(body.size()) || ::rename(tmp.c_str(), path.c_str()) != 0)
        throw std::runtime_error("cannot write event seq");
}

void append_line(const std::string& path, const std::string& line) {
    int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    std::size_t off = 0;
    while (off < line.size()) {
        ssize_t n = ::write(fd, line.data() + off, line.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        off += static_cast<std::size_t>(n);
    }
    ::close(fd);
}

}  // namespace

HttpResponse api_error(int status, const std::string& code, const std::string& message) {
    Json j = Json::object();
    j.set("error", message);
    j.set("code", code);
    return HttpResponse::json(status, j.dump());
}

TaskStore::TaskStore(std::string root) : root_(std::move(root)) {
    std::filesystem::create_directories(root_ + "/tasks");
    std::filesystem::create_directories(root_ + "/idempotency");
}

std::string TaskStore::task_dir(const std::string& id) const {
    return root_ + "/tasks/" + id;
}

bool TaskStore::valid_id(const std::string& id) {
    if (id.size() < 8 || id.size() > static_cast<std::size_t>(kTaskIdMax)) return false;
    if (id[0] != 't') return false;
    for (std::size_t i = 1; i < id.size(); ++i) {
        char c = id[i];
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') return false;
    }
    return true;
}

bool TaskStore::valid_approval_id(const std::string& id) {
    if (id.size() < 8 || id.size() > static_cast<std::size_t>(kApprovalIdMax)) return false;
    if (id[0] != 'a') return false;
    for (std::size_t i = 1; i < id.size(); ++i) {
        char c = id[i];
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-') return false;
    }
    return true;
}

bool TaskStore::valid_idempotency_key(const std::string& key) {
    if (key.empty() || key.size() > static_cast<std::size_t>(kIdempotencyKeyMax)) return false;
    for (char c : key) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-' && c != '.' && c != ':')
            return false;
    }
    return true;
}

std::string TaskStore::new_id(char prefix) {
    std::ifstream in("/dev/urandom", std::ios::binary);
    unsigned char raw[8] = {};
    if (in) in.read(reinterpret_cast<char*>(raw), 8);
    uint64_t v = now_ms();
    for (int i = 0; i < 8; ++i) v = (v << 8) ^ raw[i];
    std::string id(1, prefix);
    id += hex64(v);
    return id;
}

long long TaskStore::now_ms() { return current_now_ms(); }

WorkItem TaskStore::create(const std::string& title, const std::string& prompt,
                           const std::string& parent_id, bool require_approval,
                           const std::string& cwd, const std::string& project,
                           const std::string& schedule_id) {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    WorkItem item;
    item.id = new_id('t');
    item.title = title.empty() ? "untitled" : title;
    item.prompt = prompt;
    item.parent_id = parent_id;
    item.cwd = cwd;
    item.project = project;
    item.schedule_id = schedule_id;
    item.state = "queued";
    item.created_ms = now_ms();
    item.updated_ms = item.created_ms;
    item.require_approval = require_approval;
    if (!cwd.empty()) {
        GitBaseline b = capture_git_baseline(cwd);
        if (b.is_repo) {
            item.git_base_sha = b.sha;
            item.git_dirty_at_start = b.dirty;
        }
    }
    std::filesystem::create_directories(task_dir(item.id));
    write_json_file(task_dir(item.id) + "/task.json", item_to_json(item));
    std::ofstream pr(task_dir(item.id) + "/prompt.txt");
    pr << prompt;
    Json data = Json::object();
    data.set("title", item.title);
    if (!parent_id.empty()) data.set("parent_id", parent_id);
    if (!cwd.empty()) data.set("cwd", cwd);
    if (!project.empty()) data.set("project", project);
    append_event(item.id, "task.created", std::move(data));
    return item;
}

std::optional<WorkItem> TaskStore::load(const std::string& id) const {
    if (!valid_id(id)) return std::nullopt;
    std::lock_guard<std::recursive_mutex> lock(mu_);
    std::string path = task_dir(id) + "/task.json";
    if (!std::filesystem::is_regular_file(path)) return std::nullopt;
    try {
        return item_from_json(read_json_file(path));
    } catch (...) {
        return std::nullopt;
    }
}

void TaskStore::save(const WorkItem& item) {
    if (!valid_id(item.id)) throw std::runtime_error("invalid task id");
    std::lock_guard<std::recursive_mutex> lock(mu_);
    TaskFileLock flock_guard(task_dir(item.id));
    std::string path = task_dir(item.id) + "/task.json";
    WorkItem out = item;
    if (std::filesystem::is_regular_file(path)) {
        try {
            out = merge_control(item, item_from_json(read_json_file(path)));
        } catch (...) {
        }
    }
    write_json_file(path, item_to_json(out));
}

bool TaskStore::update_control(const std::string& id, const std::function<bool(WorkItem&)>& fn) {
    if (!valid_id(id)) return false;
    std::lock_guard<std::recursive_mutex> lock(mu_);
    TaskFileLock flock_guard(task_dir(id));
    std::string path = task_dir(id) + "/task.json";
    if (!std::filesystem::is_regular_file(path)) return false;
    WorkItem item;
    try {
        item = item_from_json(read_json_file(path));
    } catch (...) {
        return false;
    }
    if (!fn(item)) return false;
    write_json_file(path, item_to_json(item));
    return true;
}

TaskPage TaskStore::list(int limit, const std::string& cursor) const {
    if (limit < 1) limit = kLimitDefault;
    if (limit > kLimitMax) limit = kLimitMax;
    std::lock_guard<std::recursive_mutex> lock(mu_);
    std::vector<WorkItem> all;
    std::error_code ec;
    for (auto& ent : std::filesystem::directory_iterator(root_ + "/tasks", ec)) {
        if (!ent.is_directory()) continue;
        std::string id = ent.path().filename().string();
        if (!valid_id(id)) continue;
        try {
            all.push_back(item_from_json(read_json_file(ent.path().string() + "/task.json")));
        } catch (...) {
        }
    }
    std::sort(all.begin(), all.end(), [](const WorkItem& a, const WorkItem& b) {
        if (a.created_ms != b.created_ms) return a.created_ms > b.created_ms;
        return a.id > b.id;
    });
    std::size_t start = 0;
    if (!cursor.empty()) {
        for (std::size_t i = 0; i < all.size(); ++i) {
            if (all[i].id == cursor) {
                start = i + 1;
                break;
            }
        }
    }
    TaskPage page;
    for (std::size_t i = start; i < all.size() && static_cast<int>(page.tasks.size()) < limit; ++i)
        page.tasks.push_back(all[i]);
    if (start + page.tasks.size() < all.size() && !page.tasks.empty())
        page.next_cursor = page.tasks.back().id;
    return page;
}

Json TaskStore::truncate_data(Json data, bool& truncated) const {
    truncated = false;
    std::string dumped = data.dump();
    if (static_cast<int>(dumped.size()) <= kEventPayloadMax) return data;
    truncated = true;
    if (data.is_string()) {
        std::string s = data.as_string().substr(0, static_cast<std::size_t>(kEventPayloadMax));
        return Json(s);
    }
    if (data.is_object() && data.contains("text") && data.at("text").is_string()) {
        std::string s = data.at("text").as_string();
        if (static_cast<int>(s.size()) > kEventPayloadMax)
            data.set("text", s.substr(0, static_cast<std::size_t>(kEventPayloadMax)));
        return data;
    }
    if (data.is_object() && data.contains("summary") && data.at("summary").is_string()) {
        std::string s = data.at("summary").as_string();
        if (static_cast<int>(s.size()) > kEventPayloadMax)
            data.set("summary", s.substr(0, static_cast<std::size_t>(kEventPayloadMax)));
        return data;
    }
    Json wrap = Json::object();
    wrap.set("preview", dumped.substr(0, static_cast<std::size_t>(kEventPayloadMax)));
    return wrap;
}


void add_totals(UsageTotals& tot, const LlmUsage& u) {
    tot.calls += 1;
    if (u.prompt_tokens) {
        tot.prompt_tokens = (tot.prompt_tokens ? *tot.prompt_tokens : 0) + *u.prompt_tokens;
    }
    if (u.completion_tokens) {
        tot.completion_tokens = (tot.completion_tokens ? *tot.completion_tokens : 0) + *u.completion_tokens;
    }
    bool countable = !u.error_code.has_value() || u.total_tokens || u.prompt_tokens || u.completion_tokens;
    if (countable) {
        if (u.total_tokens && tot.total_complete) {
            tot.total_tokens = (tot.total_tokens ? *tot.total_tokens : 0) + *u.total_tokens;
        } else {
            tot.total_complete = false;
            tot.total_tokens.reset();
        }
    }
}

Json totals_to_json(const UsageTotals& tot) {
    Json j = Json::object();
    if (tot.prompt_tokens) j.set("prompt_tokens", *tot.prompt_tokens);
    else j.set("prompt_tokens", nullptr);
    if (tot.completion_tokens) j.set("completion_tokens", *tot.completion_tokens);
    else j.set("completion_tokens", nullptr);
    if (tot.total_complete && tot.total_tokens) j.set("total_tokens", *tot.total_tokens);
    else j.set("total_tokens", nullptr);
    j.set("calls", tot.calls);
    return j;
}

UsageTotals totals_from_json(const Json& j) {
    UsageTotals t;
    if (!j.is_object()) return t;
    if (j.contains("prompt_tokens") && j.at("prompt_tokens").is_number())
        t.prompt_tokens = j.at("prompt_tokens").as_int();
    if (j.contains("completion_tokens") && j.at("completion_tokens").is_number())
        t.completion_tokens = j.at("completion_tokens").as_int();
    if (j.contains("total_tokens") && j.at("total_tokens").is_number())
        t.total_tokens = j.at("total_tokens").as_int();
    if (j.contains("calls") && j.at("calls").is_number())
        t.calls = j.at("calls").as_int();
    t.total_complete = (t.calls == 0) || t.total_tokens.has_value();
    return t;
}

EventRec TaskStore::append_event(const std::string& task_id, const std::string& type, Json data) {
    EventRec ev;
    ev.ts_ms = now_ms();
    ev.type = type;
    ev.task_id = task_id;
    ev.data = truncate_data(std::move(data), ev.truncated);

    EventFileLock seq_lock(root_ + "/events.lock");
    std::string seq_path = root_ + "/events.seq";
    ev.seq = read_seq(seq_path) + 1;
    write_seq(seq_path, ev.seq);
    if (type == "llm.usage" && ev.data.is_object()) {
        ev.data.set("seq", ev.seq);
        ev.data.set("ts", ev.ts_ms);
        ev.data.set("task_id", task_id);
    }

    Json j = event_json(ev);
    std::string line = j.dump() + "\n";
    append_line(root_ + "/events.jsonl", line);
    if (valid_id(task_id)) append_line(task_dir(task_id) + "/events.jsonl", line);
    return ev;
}


EventRec TaskStore::record_llm_usage(WorkItem& item, LlmUsage usage) {
    usage.task_id = item.id;
    apply_usage_rates(usage);
    add_totals(item.usage_totals, usage);
    item.usage_last = usage;
    std::string sid = usage.subagent_id.empty() ? "hos" : usage.subagent_id;
    bool found = false;
    for (auto& kv : item.usage_by_subagent) {
        if (kv.first == sid) {
            add_totals(kv.second, usage);
            found = true;
            break;
        }
    }
    if (!found) {
        UsageTotals one;
        add_totals(one, usage);
        item.usage_by_subagent.emplace_back(sid, one);
    }
    item.updated_ms = now_ms();
    save(item);
    return append_event(item.id, "llm.usage", llm_usage_to_json(usage));
}

EventRec TaskStore::parse_event_line(const std::string& line) const {
    EventRec ev;
    Json j = Json::parse(line);
    ev.seq = j.at("seq").as_int();
    ev.ts_ms = j.at("ts_ms").as_int();
    ev.type = j.at("type").as_string();
    ev.task_id = j.at("task_id").as_string();
    ev.truncated = j.at("truncated").as_bool();
    if (j.contains("data")) ev.data = Json::parse(j.at("data").dump());
    if (!j.at("data").is_null()) {
        const Json& d = j.at("data");
        ev.data = d;
    }
    return ev;
}

EventPage TaskStore::read_events_file(const std::string& path, const std::string& task_filter,
                                      long long since, int limit) const {
    if (limit < 1) limit = kLimitDefault;
    if (limit > kLimitMax) limit = kLimitMax;
    EventPage page;
    page.next_since = since;
    std::ifstream in(path);
    if (!in) return page;
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty()) continue;
        EventRec ev;
        try {
            ev = parse_event_line(line);
        } catch (...) {
            continue;
        }
        if (ev.seq <= since) continue;
        if (!task_filter.empty() && ev.task_id != task_filter) continue;
        if (static_cast<int>(page.events.size()) < limit)
            page.events.push_back(ev);
        page.next_since = ev.seq;
        if (static_cast<int>(page.events.size()) >= limit) break;
    }
    return page;
}

EventPage TaskStore::events(const std::string& task_id, long long since, int limit) const {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    if (!valid_id(task_id)) return {};
    return read_events_file(task_dir(task_id) + "/events.jsonl", "", since, limit);
}

EventPage TaskStore::all_events(long long since, int limit) const {
    std::lock_guard<std::recursive_mutex> lock(mu_);
    return read_events_file(root_ + "/events.jsonl", "", since, limit);
}

TaskStore::Idempotency TaskStore::check_idempotency(const std::string& key, const std::string& body,
                                                    std::string& existing_id) {
    if (!valid_idempotency_key(key)) return Idempotency::Created;
    std::lock_guard<std::recursive_mutex> lock(mu_);
    prune_idempotency();
    std::string path = root_ + "/idempotency/" + hex64(fnv1a64(key)) + ".json";
    if (!std::filesystem::is_regular_file(path)) return Idempotency::Created;
    try {
        Json j = read_json_file(path);
        if (j.at("key").as_string() != key) return Idempotency::Created;
        if (now_ms() - j.at("created_ms").as_int() > kIdempotencyTtlMs) return Idempotency::Created;
        existing_id = j.at("task_id").as_string();
        if (j.at("body_hash").as_string() == hex64(fnv1a64(body))) return Idempotency::Replay;
        return Idempotency::Conflict;
    } catch (...) {
        return Idempotency::Created;
    }
}

void TaskStore::remember_idempotency(const std::string& key, const std::string& body,
                                     const std::string& task_id) {
    if (!valid_idempotency_key(key)) return;
    std::lock_guard<std::recursive_mutex> lock(mu_);
    Json j = Json::object();
    j.set("key", key);
    j.set("body_hash", hex64(fnv1a64(body)));
    j.set("task_id", task_id);
    j.set("created_ms", now_ms());
    write_json_file(root_ + "/idempotency/" + hex64(fnv1a64(key)) + ".json", j);
}

void TaskStore::prune_idempotency() const {
    std::error_code ec;
    long long now = now_ms();
    for (auto& ent : std::filesystem::directory_iterator(root_ + "/idempotency", ec)) {
        try {
            Json j = read_json_file(ent.path().string());
            if (now - j.at("created_ms").as_int() > kIdempotencyTtlMs)
                std::filesystem::remove(ent.path(), ec);
        } catch (...) {
        }
    }
}

Json TaskStore::item_to_json(const WorkItem& item) const {
    Json j = Json::object();
    j.set("id", item.id);
    j.set("title", item.title);
    j.set("prompt", item.prompt);
    j.set("parent_id", item.parent_id);
    j.set("cwd", item.cwd);
    j.set("project", item.project);
    j.set("model", item.model);
    j.set("state", item.state);
    j.set("summary", item.summary);
    j.set("result", item.result);
    j.set("result_truncated", item.result_truncated);
    j.set("error", item.error);
    j.set("error_code", item.error_code);
    j.set("max_calls", item.max_calls);
    j.set("max_tokens", item.max_tokens);
    j.set("max_prompt_tokens", item.max_prompt_tokens);
    j.set("thinking_off", item.thinking_off);
    Json agents = Json::array();
    for (const auto& a : item.agents) {
        Json aj = Json::object();
        aj.set("id", a.id);
        aj.set("name", a.name);
        aj.set("role", a.role);
        aj.set("status", a.status);
        agents.push_back(std::move(aj));
    }
    j.set("agents", std::move(agents));
    j.set("created_ms", item.created_ms);
    j.set("updated_ms", item.updated_ms);
    j.set("started_ms", item.started_ms);
    j.set("ended_ms", item.ended_ms);
    j.set("tokens_in", item.tokens_in);
    j.set("tokens_out", item.tokens_out);
    j.set("pid", item.pid);
    j.set("pid_start", item.pid_start);
    j.set("pi_pgid", item.pi_pgid);
    j.set("pi_start", item.pi_start);
    if (item.checkpoint) {
        Json c = Json::object();
        c.set("seq", item.checkpoint->seq);
        c.set("ts_ms", item.checkpoint->ts_ms);
        c.set("summary", item.checkpoint->summary);
        j.set("checkpoint", std::move(c));
    } else {
        j.set("checkpoint", nullptr);
    }
    j.set("approval_id", item.approval_id);
    j.set("approval_decision", item.approval_decision);
    j.set("paused", item.paused);
    j.set("require_approval", item.require_approval);
    j.set("supervise", item.supervise);
    j.set("kind", item.kind);
    if (item.kind == "panel") {
        j.set("panel_size", static_cast<long long>(item.panel_size));
        Json ps = Json::array();
        for (const auto& p : item.personas) ps.push_back(Json(p));
        j.set("personas", std::move(ps));
    }
    j.set("schedule_id", item.schedule_id);
    j.set("git_base_sha", item.git_base_sha);
    j.set("git_dirty_at_start", item.git_dirty_at_start);
    j.set("usage_totals", totals_to_json(item.usage_totals));
    if (item.usage_last)
        j.set("usage_last", llm_usage_to_json(*item.usage_last));
    else
        j.set("usage_last", nullptr);
    Json by = Json::object();
    for (const auto& kv : item.usage_by_subagent)
        by.set(kv.first, totals_to_json(kv.second));
    j.set("usage_by_subagent", std::move(by));
    return j;
}

WorkItem TaskStore::item_from_json(const Json& j) const {
    WorkItem item;
    item.id = j.at("id").as_string();
    item.title = j.at("title").as_string();
    item.prompt = j.at("prompt").as_string();
    item.parent_id = j.at("parent_id").as_string();
    item.cwd = j.at("cwd").as_string();
    item.project = j.at("project").as_string();
    item.model = j.at("model").as_string();
    item.state = j.at("state").as_string();
    if (!known_state(item.state)) item.state = "failed";
    item.summary = j.at("summary").as_string();
    item.result = j.at("result").as_string();
    item.result_truncated = j.at("result_truncated").as_bool();
    item.error = j.at("error").as_string();
    item.error_code = j.at("error_code").as_string();
    item.max_calls = j.at("max_calls").as_int(0);
    item.max_tokens = j.at("max_tokens").as_int(0);
    item.max_prompt_tokens = j.at("max_prompt_tokens").as_int(0);
    item.thinking_off = j.at("thinking_off").as_bool(false);
    const Json& agents = j.at("agents");
    if (agents.is_array()) {
        for (std::size_t i = 0; i < agents.size(); ++i) {
            const Json& a = agents.at(i);
            item.agents.push_back({a.at("id").as_string(), a.at("name").as_string(),
                                   a.at("role").as_string(), a.at("status").as_string()});
        }
    }
    item.created_ms = j.at("created_ms").as_int();
    item.updated_ms = j.at("updated_ms").as_int();
    item.started_ms = j.at("started_ms").as_int();
    item.ended_ms = j.at("ended_ms").as_int();
    item.tokens_in = j.at("tokens_in").as_int();
    item.tokens_out = j.at("tokens_out").as_int();
    item.pid = j.at("pid").as_int();
    item.pid_start = j.at("pid_start").as_int();
    item.pi_pgid = j.at("pi_pgid").as_int();
    item.pi_start = j.at("pi_start").as_int();
    const Json& ck = j.at("checkpoint");
    if (ck.is_object()) {
        Checkpoint c;
        c.seq = ck.at("seq").as_int();
        c.ts_ms = ck.at("ts_ms").as_int();
        c.summary = ck.at("summary").as_string();
        item.checkpoint = c;
    }
    item.approval_id = j.at("approval_id").as_string();
    item.approval_decision = j.at("approval_decision").as_string();
    item.paused = j.at("paused").as_bool();
    item.require_approval = j.at("require_approval").as_bool();
    item.supervise = j.at("supervise").as_bool(false);
    if (j.at("kind").is_string() && j.at("kind").as_string() == "panel") {
        item.kind = "panel";
        item.panel_size = static_cast<int>(j.at("panel_size").as_int());
        const Json& ps = j.at("personas");
        if (ps.is_array())
            for (std::size_t i = 0; i < ps.size(); ++i)
                if (ps.at(i).is_string()) item.personas.push_back(ps.at(i).as_string());
    }
    item.schedule_id = j.at("schedule_id").as_string();
    item.git_base_sha = j.at("git_base_sha").as_string();
    item.git_dirty_at_start = j.at("git_dirty_at_start").as_bool(false);
    if (j.contains("usage_totals"))
        item.usage_totals = totals_from_json(j.at("usage_totals"));
    if (j.contains("usage_last") && j.at("usage_last").is_object())
        item.usage_last = llm_usage_from_json(j.at("usage_last"));
    if (j.contains("usage_by_subagent") && j.at("usage_by_subagent").is_object()) {
        for (const auto& kv : j.at("usage_by_subagent").items())
            item.usage_by_subagent.emplace_back(kv.first, totals_from_json(kv.second));
    }
    return item;
}

void TaskStore::write_json_file(const std::string& path, const Json& j) const {
    atomic_write(path, j.dump(2));
}

Json TaskStore::read_json_file(const std::string& path) const {
    return Json::parse(slurp(path));
}

Json TaskStore::public_json(const WorkItem& item) const {
    Json j = Json::object();
    j.set("id", item.id);
    j.set("title", item.title);
    j.set("state", item.state);
    if (item.parent_id.empty())
        j.set("parent_id", nullptr);
    else
        j.set("parent_id", item.parent_id);
    if (item.cwd.empty())
        j.set("cwd", nullptr);
    else
        j.set("cwd", item.cwd);
    if (item.project.empty())
        j.set("project", nullptr);
    else
        j.set("project", item.project);
    if (item.schedule_id.empty())
        j.set("schedule_id", nullptr);
    else
        j.set("schedule_id", item.schedule_id);
    Json agents = Json::array();
    for (const auto& a : item.agents) {
        Json aj = Json::object();
        aj.set("id", a.id);
        aj.set("name", a.name);
        aj.set("role", a.role);
        aj.set("status", a.status);
        agents.push_back(std::move(aj));
    }
    j.set("agents", std::move(agents));
    j.set("created_ms", item.created_ms);
    j.set("updated_ms", item.updated_ms);
    Json usage = Json::object();
    usage.set("totals", totals_to_json(item.usage_totals));
    if (item.usage_last)
        usage.set("last", llm_usage_to_json(*item.usage_last));
    else
        usage.set("last", nullptr);
    Json by = Json::object();
    for (const auto& kv : item.usage_by_subagent)
        by.set(kv.first, totals_to_json(kv.second));
    usage.set("by_subagent", std::move(by));
    j.set("usage", std::move(usage));
    if (item.checkpoint) {
        Json c = Json::object();
        c.set("seq", item.checkpoint->seq);
        c.set("ts_ms", item.checkpoint->ts_ms);
        std::string sum = item.checkpoint->summary;
        if (static_cast<int>(sum.size()) > kSummaryMax) sum.resize(static_cast<std::size_t>(kSummaryMax));
        c.set("summary", sum);
        j.set("checkpoint", std::move(c));
    } else {
        j.set("checkpoint", nullptr);
    }
    std::string summary = item.summary;
    if (static_cast<int>(summary.size()) > kSummaryMax) summary.resize(static_cast<std::size_t>(kSummaryMax));
    j.set("summary", summary);
    std::string result = item.result;
    bool trunc = item.result_truncated;
    if (static_cast<int>(result.size()) > kResultMax) {
        result.resize(static_cast<std::size_t>(kResultMax));
        trunc = true;
    }
    j.set("result", result);
    j.set("result_truncated", trunc);
    if (item.error.empty())
        j.set("error", nullptr);
    else
        j.set("error", item.error);
    if (item.error_code.empty())
        j.set("code", nullptr);
    else
        j.set("code", item.error_code);
    if (item.model.empty())
        j.set("model", nullptr);
    else
        j.set("model", item.model);
    if (item.max_calls > 0) j.set("max_calls", item.max_calls);
    if (item.max_tokens > 0) j.set("max_tokens", item.max_tokens);
    if (item.max_prompt_tokens > 0) j.set("max_prompt_tokens", item.max_prompt_tokens);
    if (item.thinking_off) j.set("thinking", false);
    if (item.paused) j.set("paused", true);
    j.set("supervise", item.supervise);
    if (!item.approval_id.empty()) j.set("approval_id", item.approval_id);
    j.set("kind", item.kind);
    if (item.kind == "panel") {
        j.set("panel_size", static_cast<long long>(item.panel_size));
        Json ps = Json::array();
        for (const auto& p : item.personas) ps.push_back(Json(p));
        j.set("personas", std::move(ps));
    }
    return j;
}

Json TaskStore::event_json(const EventRec& ev) const {
    Json j = Json::object();
    j.set("seq", ev.seq);
    j.set("ts_ms", ev.ts_ms);
    j.set("type", ev.type);
    j.set("task_id", ev.task_id);
    j.set("data", ev.data);
    j.set("truncated", ev.truncated);
    return j;
}

Json TaskStore::compact_status(const WorkItem& item) const {
    return public_json(item);
}

void TaskStore::write_transcript(const std::string& id, const Json& transcript) {
    if (!valid_id(id)) return;
    std::lock_guard<std::recursive_mutex> lock(mu_);
    write_json_file(task_dir(id) + "/transcript.json", transcript);
}

int TaskStore::acquire_worker_lock(const std::string& id) const {
    if (!valid_id(id)) return -1;
    int fd = ::open((task_dir(id) + "/worker.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool TaskStore::worker_running(const std::string& id) const {
    if (!valid_id(id)) return false;
    int fd = ::open((task_dir(id) + "/worker.lock").c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    bool held = ::flock(fd, LOCK_SH | LOCK_NB) != 0 && errno == EWOULDBLOCK;
    ::close(fd);
    return held;
}

long long process_start_time(long long pid) {
    if (pid <= 0) return -1;
    std::ifstream in("/proc/" + std::to_string(pid) + "/stat");
    if (!in) return -1;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto rp = text.rfind(')');
    if (rp == std::string::npos) return -1;
    std::istringstream fields(text.substr(rp + 1));
    std::string f;
    for (int i = 3; i <= 22; ++i) {
        if (!(fields >> f)) return -1;
        if (i == 3 && f == "Z") return -1;
    }
    try {
        return std::stoll(f);
    } catch (...) {
        return -1;
    }
}

bool process_matches(long long pid, long long start) {
    return pid > 0 && start > 0 && process_start_time(pid) == start;
}

bool TaskStore::signal_pi_group(const WorkItem& item) const {
    if (item.pi_pgid <= 0 || item.pi_pgid == ::getpid()) return false;
    if (!process_matches(item.pi_pgid, item.pi_start)) return false;
    if (::getpgid(static_cast<pid_t>(item.pi_pgid)) != static_cast<pid_t>(item.pi_pgid)) return false;
    return ::kill(-static_cast<pid_t>(item.pi_pgid), SIGTERM) == 0;
}

bool TaskStore::request_cancel(const std::string& id) {
    long long pid = 0;
    long long pid_start = 0;
    WorkItem snapshot;
    bool ok = update_control(id, [&](WorkItem& item) {
        if (terminal_state(item.state)) return false;
        pid = item.pid;
        pid_start = item.pid_start;
        snapshot = item;
        item.state = "canceled";
        item.ended_ms = now_ms();
        item.updated_ms = item.ended_ms;
        item.error = "canceled";
        return true;
    });
    if (!ok) return false;
    Json data = Json::object();
    data.set("state", "canceled");
    append_event(id, "task.state", data);
    bool worker_signaled = false;
    if (pid > 0 && pid != ::getpid() && worker_running(id) && process_matches(pid, pid_start))
        worker_signaled = ::kill(static_cast<pid_t>(pid), SIGTERM) == 0;
    if (!worker_signaled) signal_pi_group(snapshot);
    return true;
}

void set_paused_fail_for_test(bool fail) { g_paused_fail.store(fail); }

void clear_paused_fail_for_test() { g_paused_fail.store(false); }

bool TaskStore::set_paused(const std::string& id, bool paused) {
    if (g_paused_fail.load()) return false;
    bool ok = update_control(id, [&](WorkItem& item) {
        if (paused) {
            if (item.state != "running") return false;
            item.paused = true;
            item.updated_ms = now_ms();
            return true;
        }
        if (!item.paused && item.state != "running") return false;
        if (terminal_state(item.state)) return false;
        item.paused = false;
        item.updated_ms = now_ms();
        if (item.state != "waiting_approval") item.state = "running";
        return true;
    });
    if (!ok) return false;
    Json data = Json::object();
    data.set("paused", paused);
    append_event(id, "task.state", data);
    return true;
}

bool TaskStore::apply_approval(const std::string& id, const std::string& approval_id, bool approve,
                               std::string& err_code) {
    bool found = false;
    bool ok = update_control(id, [&](WorkItem& item) {
        found = true;
        if (item.state != "waiting_approval" || item.approval_id.empty() || item.approval_id != approval_id)
            return false;
        item.approval_decision = approve ? "approve" : "deny";
        item.updated_ms = now_ms();
        if (!approve) {
            item.state = "failed";
            item.error = "denied";
            item.ended_ms = item.updated_ms;
            item.approval_id.clear();
        }
        return true;
    });
    if (!ok) {
        err_code = found ? "stale_approval" : "not_found";
        return false;
    }
    Json data = Json::object();
    data.set("approval_id", approval_id);
    data.set("decision", approve ? "approve" : "deny");
    append_event(id, "task.state", data);
    err_code.clear();
    return true;
}

}  // namespace la
