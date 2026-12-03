#include "git_work.hpp"
#include "run_cmd.hpp"

#if defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wfree-nonheap-object"
#endif

#include <algorithm>
#include <cstdlib>
#include <cctype>
#include <filesystem>
#include <sstream>
#include <vector>

namespace la {

namespace {

constexpr const char* kGit = "/usr/bin/git";
constexpr int kGitTimeoutMs = 8000;
constexpr int kPatchMax = 200000;

std::vector<std::string> git_env() {
    std::vector<std::string> env;
    env.push_back("PATH=/usr/bin:/bin");
    env.push_back("GIT_TERMINAL_PROMPT=0");
    env.push_back("GIT_OPTIONAL_LOCKS=0");
    env.push_back("GIT_CONFIG_NOSYSTEM=1");
    env.push_back("GIT_CONFIG_GLOBAL=/dev/null");
    env.push_back("GIT_PAGER=cat");
    env.push_back("LC_ALL=C");
    if (const char* home = std::getenv("HOME")) env.push_back(std::string("HOME=") + home);
    if (const char* tz = std::getenv("TZ")) env.push_back(std::string("TZ=") + tz);
    return env;
}

CmdResult git(const std::string& cwd, const std::vector<std::string>& args) {
    std::vector<std::string> argv = {
        kGit,
        "-c",
        "core.hooksPath=/dev/null",
        "-c",
        "core.fsmonitor=false",
    };
    if (!args.empty()) {
        argv.push_back(args.front());
        if (args.front() == "diff") {
            argv.push_back("--no-ext-diff");
            argv.push_back("--no-textconv");
        }
        argv.insert(argv.end(), args.begin() + 1, args.end());
    }
    return run_cmd(argv, cwd, kGitTimeoutMs, git_env());
}

std::string trim_nl(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    return s;
}

bool is_repo(const std::string& cwd) {
    if (cwd.empty() || !std::filesystem::is_directory(cwd)) return false;
    auto r = git(cwd, {"rev-parse", "--is-inside-work-tree"});
    return (r.status == 0) && trim_nl(r.out) == "true";
}

int parse_numstat_count(const std::string& tok) {
    if (tok == "-") return 0;
    try {
        int n = std::stoi(tok);
        return n < 0 ? 0 : n;
    } catch (...) {
        return 0;
    }
}

char status_letter(const std::string& raw) {
    if (raw.empty()) return 'M';
    char c = raw[0];
    if (c == 'A' || c == 'M' || c == 'D' || c == 'R') return c;
    if (c == 'C') return 'A';
    if (c == 'T') return 'M';
    return 'M';
}

struct FileCh {
    std::string path;
    char status = 'M';
    int additions = 0;
    int deletions = 0;
};

}  // namespace

GitBaseline capture_git_baseline(const std::string& cwd) {
    GitBaseline b;
    b.is_repo = is_repo(cwd);
    if (!b.is_repo) return b;
    auto head = git(cwd, {"rev-parse", "HEAD"});
    if (head.status == 0) b.sha = trim_nl(head.out);
    auto st = git(cwd, {"status", "--porcelain=v1"});
    if (st.status == 0) {
        std::string s = st.out;
        b.dirty = !s.empty() && s.find_first_not_of(" \t\r\n") != std::string::npos;
    }
    return b;
}

Json git_diff_since(const std::string& cwd, const std::string& base_sha, std::string& err_code,
                    std::string& err_msg) {
    err_code.clear();
    err_msg.clear();
    if (cwd.empty() || !std::filesystem::is_directory(cwd)) {
        err_code = "not_a_repository";
        err_msg = "cwd is not a git repository";
        return Json();
    }
    if (!is_repo(cwd)) {
        err_code = "not_a_repository";
        err_msg = "cwd is not a git repository";
        return Json();
    }
    std::string base = base_sha;
    if (base.empty()) {
        auto head = git(cwd, {"rev-parse", "HEAD"});
        if (head.status != 0 || trim_nl(head.out).empty()) {
            err_code = "not_a_repository";
            err_msg = "repository has no HEAD";
            return Json();
        }
        base = trim_nl(head.out);
    }

    auto name_st = git(cwd, {"diff", "--find-renames", "--name-status", base, "--", "."});
    auto num_st = git(cwd, {"diff", "--find-renames", "--numstat", base, "--", "."});
    auto patch_st = git(cwd, {"diff", "--find-renames", base, "--", "."});
    if ((name_st.status != 0 && name_st.status != 1) || (num_st.status != 0 && num_st.status != 1) ||
        (patch_st.status != 0 && patch_st.status != 1) || name_st.timed_out || num_st.timed_out ||
        patch_st.timed_out) {
        err_code = "git_failed";
        err_msg = "failed to compute git diff";
        return Json();
    }

    std::vector<FileCh> files;
    {
        std::istringstream in(name_st.out);
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            auto tab = line.find('\t');
            if (tab == std::string::npos) continue;
            FileCh f;
            f.status = status_letter(line.substr(0, tab));
            std::string rest = line.substr(tab + 1);
            auto tab2 = rest.find('\t');
            if (tab2 != std::string::npos)
                f.path = rest.substr(tab2 + 1);
            else
                f.path = rest;
            files.push_back(std::move(f));
        }
    }
    {
        std::istringstream in(num_st.out);
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty()) continue;
            auto t1 = line.find('\t');
            if (t1 == std::string::npos) continue;
            auto t2 = line.find('\t', t1 + 1);
            if (t2 == std::string::npos) continue;
            int add = parse_numstat_count(line.substr(0, t1));
            int del = parse_numstat_count(line.substr(t1 + 1, t2 - t1 - 1));
            std::string rest = line.substr(t2 + 1);
            auto t3 = rest.find('\t');
            std::string path = t3 == std::string::npos ? rest : rest.substr(t3 + 1);
            auto sep = path.find(" => ");
            if (sep != std::string::npos) {
                auto brace = path.rfind('{', sep);
                auto close = path.find('}', sep + 1);
                if (brace != std::string::npos && close != std::string::npos) {
                    path = path.substr(0, brace) + path.substr(sep + 4, close - sep - 4) +
                           path.substr(close + 1);
                } else {
                    path = path.substr(sep + 4);
                }
            }
            for (auto& f : files) {
                if (f.path == path) {
                    f.additions = add;
                    f.deletions = del;
                    break;
                }
            }
        }
    }

    std::string patch = patch_st.out;
    auto others = git(cwd, {"ls-files", "--others", "--exclude-standard", "--", "."});
    if (others.status == 0) {
        std::istringstream in(others.out);
        std::string path;
        while (std::getline(in, path)) {
            if (path.empty()) continue;
            FileCh f;
            f.path = path;
            f.status = 'A';
            auto nd = git(cwd, {"diff", "--no-index", "--", "/dev/null", path});
            if (nd.status == 0 || nd.status == 1) {
                std::istringstream ns(nd.out);
                std::string ln;
                int adds = 0;
                while (std::getline(ns, ln)) {
                    if (ln.size() >= 1 && ln[0] == '+' && (ln.size() < 3 || ln.substr(0, 3) != "+++")) ++adds;
                }
                f.additions = adds;
                if (!nd.out.empty()) {
                    if (!patch.empty() && patch.back() != '\n') patch += '\n';
                    patch += nd.out;
                }
            }
            files.push_back(std::move(f));
        }
    }

    bool truncated = false;
    if (static_cast<int>(patch.size()) > kPatchMax) {
        std::size_t cut = static_cast<std::size_t>(kPatchMax);
        auto nl = patch.rfind('\n', cut);
        if (nl != std::string::npos && nl > static_cast<std::size_t>(kPatchMax) / 2) cut = nl + 1;
        patch.resize(cut);
        truncated = true;
    }

    Json arr = Json::array();
    for (const auto& f : files) {
        Json j = Json::object();
        j.set("path", f.path);
        j.set("status", std::string(1, f.status));
        j.set("additions", static_cast<long long>(f.additions));
        j.set("deletions", static_cast<long long>(f.deletions));
        arr.push_back(std::move(j));
    }
    Json out = Json::object();
    out.set("base", base);
    out.set("files", std::move(arr));
    out.set("patch", patch);
    out.set("truncated", truncated);
    return out;
}

}  // namespace la
