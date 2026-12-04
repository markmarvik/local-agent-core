#pragma once

#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "api_limits.hpp"

#include <sqlite3.h>

namespace la {

struct Session {
    std::string id;
    std::string title;
    std::string content;
    long long updated_ms = 0;
};

struct SessionHit {
    std::string id;
    std::string title;
    double rank = 0;
    long long updated_ms = 0;
};

class SessionStore {
public:
    explicit SessionStore(std::string root);
    ~SessionStore();
    SessionStore(const SessionStore&) = delete;
    SessionStore& operator=(const SessionStore&) = delete;

    static bool valid_id(const std::string& id);

    std::optional<Session> load(const std::string& id) const;
    Session upsert(const std::string& id, const std::string& title, const std::string& content);
    bool remove(const std::string& id);
    std::vector<Session> list() const;
    std::vector<SessionHit> search(const std::string& query, int limit = kLimitDefault) const;

private:
    std::string db_path() const;
    void migrate_locked();
    bool table_exists_locked(const char* name) const;
    void fts_delete_locked(sqlite3_int64 rowid, const std::string& title, const std::string& content);
    void fts_insert_locked(sqlite3_int64 rowid, const std::string& title, const std::string& content);

    std::string root_;
    sqlite3* db_ = nullptr;
    mutable std::mutex mu_;
};

std::vector<SessionHit> search_sessions(SessionStore& store, const std::string& query,
                                        int limit = kLimitDefault);

}  // namespace la
