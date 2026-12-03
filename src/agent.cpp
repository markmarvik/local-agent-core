#include "agent.hpp"
#include "model_check.hpp"

#include <algorithm>
#include <utility>

namespace la {

namespace {
constexpr int kKeepRecent = 12;

constexpr const char* kBaseSystemPrompt =
    "You are the Head of Staff, a local orchestrating agent. You coordinate "
    "sub-agents (research, code, writing), keep the context lean, and answer "
    "the user directly and concisely.";

std::string stable_system_prompt(const std::string& role_preamble) {
    std::string s = kBaseSystemPrompt;
    if (!role_preamble.empty()) {
        s += "\n\n";
        s += role_preamble;
    }
    return s;
}

std::string truncate(const std::string& s, std::size_t n) {
    if (s.size() <= n) return s;
    return s.substr(0, n) + "...";
}
}  // namespace

long long Agent::now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

long long Agent::estimate_tokens(const std::string& text) {
    return std::max(1LL, static_cast<long long>(text.size()) / 4);
}

long long Agent::estimate_history_tokens_locked() const {
    long long n = 0;
    for (const auto& m : history_) n += estimate_tokens(m.content);
    return n;
}

Agent::Agent(std::shared_ptr<LlmClient> llm, std::string name)
    : Agent(std::move(llm), std::move(name), Config()) {}

Agent::Agent(std::shared_ptr<LlmClient> llm, std::string name, Config cfg)
    : llm_(std::move(llm)), name_(std::move(name)), created_ms_(now_ms()), cfg_(cfg) {
    history_.push_back({"system", stable_system_prompt(cfg_.role_preamble)});

    subagents_.push_back({"Researcher", "research", "idle", 0});
    subagents_.push_back({"Coder", "code", "idle", 0});
    subagents_.push_back({"Writer", "writing", "idle", 0});
}

std::string Agent::system_prompt() const {
    std::lock_guard<std::mutex> lock(mu_);
    return history_.empty() ? std::string() : history_.front().content;
}

std::vector<LlmMessage> Agent::history_snapshot() const {
    std::lock_guard<std::mutex> lock(mu_);
    return history_;
}

TurnResult Agent::run_turn(const std::string& prompt) {
    std::lock_guard<std::mutex> lock(mu_);

    history_.push_back({"user", prompt});
    record_event("chat", name_, "prompt: " + truncate(prompt, 160));

    SubAgent* sa = nullptr;
    if (!subagents_.empty()) {
        int sub = subagent_rr_ % static_cast<int>(subagents_.size());
        subagent_rr_++;
        sa = &subagents_[sub];
        sa->status = "active";
        record_event("subagent", sa->name, "switched to " + sa->name + " (" + sa->role + ")");
    }

    TurnResult result;
    try {
        LlmChatResult got = llm_->chat_detailed(history_);
        result.reply = got.content;
        result.usage = got.usage;
    } catch (const LlmError& e) {
        if (sa) sa->status = "idle";
        record_event("system", name_, std::string("turn failed: ") + e.what());
        history_.pop_back();
        throw;
    } catch (const std::exception& e) {
        if (sa) sa->status = "idle";
        record_event("system", name_, std::string("turn failed: ") + e.what());
        history_.pop_back();
        throw;
    }

    result.tokens_in = estimate_tokens(prompt);
    result.tokens_out = estimate_tokens(result.reply);
    tokens_in_total_ += result.tokens_in;
    tokens_out_total_ += result.tokens_out;

    history_.push_back({"assistant", result.reply});
    record_event("tool", name_, "chat.completions (in=" + std::to_string(result.tokens_in) +
                                    "tok, out=" + std::to_string(result.tokens_out) + "tok)");
    record_event("chat", name_, "reply: " + truncate(result.reply, 160));

    if (sa) {
        sa->turns++;
        sa->status = "done";
    }

    long long threshold = compact_threshold(cfg_.context_tokens, cfg_.compact_at, cfg_.reply_reserve);
    if (estimate_history_tokens_locked() >= threshold)
        compact_history_locked();

    return result;
}

void Agent::compact_history_locked() {
    long long before = estimate_history_tokens_locked();
    std::vector<LlmMessage> kept;
    kept.push_back(history_.front());
    std::size_t keep = static_cast<std::size_t>(kKeepRecent);
    std::size_t body = history_.size() - 1;
    if (body <= keep) keep = body / 2 > 1 ? body / 2 : 1;
    if (body <= keep) return;
    std::size_t start = history_.size() - keep;
    for (std::size_t i = start; i < history_.size(); ++i)
        kept.push_back(history_[i]);
    history_ = std::move(kept);
    compactions_++;
    long long after = estimate_history_tokens_locked();
    pending_compactions_.push_back({name_, before, after, compactions_});
    record_event("compaction", name_, "context compacted (compaction #" +
                  std::to_string(compactions_) + ", kept " +
                  std::to_string(history_.size()) + " messages)");
}

std::vector<CompactionRecord> Agent::take_compactions() {
    std::lock_guard<std::mutex> lock(mu_);
    return std::exchange(pending_compactions_, {});
}

void Agent::record_event(const std::string& type, const std::string& agent, const std::string& detail) {
    Event e;
    e.id = next_event_id_++;
    e.ts_ms = now_ms();
    e.type = type;
    e.agent = agent;
    e.detail = detail;
    events_.push_back(e);
    if (events_.size() > 500)
        events_.erase(events_.begin(), events_.begin() + (events_.size() - 500));
}

Json Agent::state_json() const {
    std::lock_guard<std::mutex> lock(mu_);
    Json ctx = Json::object();
    ctx.set("messages", static_cast<long long>(history_.size()));
    ctx.set("tokens_in_total", tokens_in_total_);
    ctx.set("tokens_out_total", tokens_out_total_);
    ctx.set("estimated_tokens", estimate_tokens([&] {
        std::string all;
        for (const auto& m : history_) all += m.content;
        return all;
    }()));
    ctx.set("compactions", compactions_);

    Json subs = Json::array();
    for (const auto& s : subagents_) subs.push_back(s.to_json());

    Json ts = Json::array();
    for (const auto& t : tasks_) ts.push_back(t.to_json());

    Json j = Json::object();
    j.set("agent", name_);
    j.set("created_ms", created_ms_);
    j.set("upstream", llm_ ? llm_->options().base_url : std::string(""));
    j.set("model", llm_ ? llm_->options().model : std::string(""));
    j.set("context", std::move(ctx));
    j.set("subagents", std::move(subs));
    j.set("tasks", std::move(ts));
    return j;
}

Json Agent::events_json(long long since_id) const {
    std::lock_guard<std::mutex> lock(mu_);
    Json arr = Json::array();
    for (const auto& e : events_)
        if (e.id > since_id) arr.push_back(e.to_json());
    return arr;
}

long long Agent::last_event_id() const {
    std::lock_guard<std::mutex> lock(mu_);
    return events_.empty() ? 0 : events_.back().id;
}

Json Agent::export_state() const {
    Json j = state_json();

    Json hist = Json::array();
    {
        std::lock_guard<std::mutex> lock(mu_);
        for (const auto& m : history_) {
            Json mj = Json::object();
            mj.set("role", m.role);
            mj.set("content", m.content);
            hist.push_back(mj);
        }
    }
    j.set("history", std::move(hist));
    return j;
}

void Agent::import_state(const Json& j) {
    std::lock_guard<std::mutex> lock(mu_);

    const Json& hist = j.at("history");
    if (hist.is_array()) {
        history_.clear();
        for (std::size_t i = 0; i < hist.size(); ++i) {
            const Json& m = hist.at(i);
            history_.push_back({m.at("role").as_string(), m.at("content").as_string()});
        }
    }
    std::string sys = stable_system_prompt(cfg_.role_preamble);
    if (history_.empty() || history_.front().role != "system")
        history_.insert(history_.begin(), {"system", sys});
    else
        history_.front().content = sys;

    const Json& ctx = j.at("context");
    tokens_in_total_ = ctx.at("tokens_in_total").as_int();
    tokens_out_total_ = ctx.at("tokens_out_total").as_int();
    compactions_ = ctx.at("compactions").as_int();

    const Json& subs = j.at("subagents");
    if (subs.is_array()) {
        subagents_.clear();
        for (std::size_t i = 0; i < subs.size(); ++i) {
            const Json& s = subs.at(i);
            subagents_.push_back({s.at("name").as_string(), s.at("role").as_string(),
                                  s.at("status").as_string(), s.at("turns").as_int()});
        }
    }

    const Json& ts = j.at("tasks");
    if (ts.is_array()) {
        tasks_.clear();
        next_task_id_ = 1;
        for (std::size_t i = 0; i < ts.size(); ++i) {
            const Json& t = ts.at(i);
            tasks_.push_back({t.at("id").as_int(), t.at("name").as_string(),
                              t.at("schedule").as_string(), t.at("status").as_string(),
                              t.at("last_run_ms").as_int()});
            next_task_id_ = std::max(next_task_id_, t.at("id").as_int() + 1);
        }
    }
}

void Agent::compact_if_needed() {
    std::lock_guard<std::mutex> lock(mu_);
    long long threshold = compact_threshold(cfg_.context_tokens, cfg_.compact_at, cfg_.reply_reserve);
    if (estimate_history_tokens_locked() >= threshold)
        compact_history_locked();
}

void Agent::compact_now() {
    std::lock_guard<std::mutex> lock(mu_);
    if (history_.size() > 1)
        compact_history_locked();
}

}  // namespace la
