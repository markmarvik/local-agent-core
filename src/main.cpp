#include "hyperqwen_client.hpp"
#include "context_manager.hpp"
#include "hierarchy.hpp"
#include "tool_registry.hpp"
#include "scheduler.hpp"
#include "agent.hpp"

#include <httplib.h>
#include <nlohmann/json.hpp>
#include <iostream>
#include <string>
#include <memory>
#include <filesystem>
#include <sstream>

using json = nlohmann::json;

static const char* CHAT_HTML = R"HTML(
<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>local-agent-core</title>
<style>
body { font-family: system-ui, sans-serif; background: #111; color: #eee; margin: 0; padding: 1rem; }
#log { height: 70vh; overflow-y: auto; border: 1px solid #333; padding: 1rem; margin-bottom: 1rem; white-space: pre-wrap; }
.user { color: #8cf; }
.assistant { color: #cec; }
form { display: flex; gap: 0.5rem; }
input { flex: 1; padding: 0.5rem; background: #222; color: #eee; border: 1px solid #444; }
button { padding: 0.5rem 1rem; background: #246; color: #fff; border: none; }
</style>
</head>
<body>
<h2>local-agent-core — Head of Staff</h2>
<div id="log"></div>
<form id="f">
  <input id="msg" placeholder="Message..." autofocus>
  <button type="submit">Send</button>
</form>
<script>
const log = document.getElementById('log');
const form = document.getElementById('f');
const input = document.getElementById('msg');

function add(role, text) {
  const div = document.createElement('div');
  div.className = role;
  div.textContent = (role === 'user' ? 'you> ' : 'hos> ') + text;
  log.appendChild(div);
  log.scrollTop = log.scrollHeight;
}

form.onsubmit = async (e) => {
  e.preventDefault();
  const text = input.value.trim();
  if (!text) return;
  input.value = '';
  add('user', text);
  try {
    const r = await fetch('/api/chat', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ message: text })
    });
    const j = await r.json();
    add('assistant', j.reply || j.error || 'error');
  } catch (err) {
    add('assistant', 'network error');
  }
};
</script>
</body>
</html>
)HTML";

int main() {
    std::cout << "local-agent-core — Head of Staff\n";
    std::cout << "HyperQwen expected at http://127.0.0.1:18020/v1\n";
    std::cout << "Web UI: http://127.0.0.1:8080\n\n";

    auto client = std::make_shared<HyperQwenClient>();
    auto data_dir = std::filesystem::path(std::getenv("HOME")) / ".local" / "share" / "local-agent-core";
    std::filesystem::create_directories(data_dir / "agents");

    auto cm = std::make_shared<ContextManager>(data_dir);
    Hierarchy hierarchy(cm, client);
    ToolRegistry tools;
    Scheduler scheduler;

    // Ensure Head of Staff exists
    std::string hos_id = "head-of-staff";
    try {
        hierarchy.switch_to(hos_id);
    } catch (...) {
        std::string prompt = R"(You are the Head of Staff. The human talks only to you.
You manage a hierarchy of agents (Project Managers and Workers).
Break complex work into clear tasks, create the right agents, sequence or parallelize them, and report results clearly.)";
        hos_id = hierarchy.create_agent("head_of_staff", prompt, "", "Main coordination");
        hierarchy.switch_to(hos_id);
    }

    httplib::Server svr;

    svr.Get("/", [](const httplib::Request&, httplib::Response& res) {
        res.set_content(CHAT_HTML, "text/html");
    });

    svr.Post("/api/chat", [&](const httplib::Request& req, httplib::Response& res) {
        try {
            auto body = json::parse(req.body);
            std::string message = body.value("message", "");
            if (message.empty()) {
                res.status = 400;
                res.set_content(R"({"error":"empty message"})", "application/json");
                return;
            }

            auto& ctx = hierarchy.current();
            ctx.add_message({"user", message, {}, {}});

            std::string reply = client->chat(ctx.messages);
            ctx.add_message({"assistant", reply, {}, {}});
            cm->save(ctx);

            if (cm->needs_compaction(ctx)) {
                cm->compact(ctx, *client);
                cm->save(ctx);
            }

            scheduler.tick();

            json out;
            out["reply"] = reply;
            res.set_content(out.dump(), "application/json");
        } catch (const std::exception& e) {
            res.status = 500;
            json err;
            err["error"] = e.what();
            res.set_content(err.dump(), "application/json");
        }
    });

    std::cout << "Listening on http://127.0.0.1:8080\n";
    if (!svr.listen("127.0.0.1", 8080)) {
        std::cerr << "Failed to bind port 8080\n";
        return 1;
    }

    return 0;
}
