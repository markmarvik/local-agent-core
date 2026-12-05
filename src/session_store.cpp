#include "session_store.hpp"

#include <cctype>
#include <stdexcept>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>

#include "cron.hpp"

namespace la {

namespace {

constexpr size_t kSessionIdMax = 128;

[[noreturn]] void fail(sqlite3* db, const char* what) {
    std::string msg = std::string("session db: ") + what;
    if (db) {
        msg += ": ";
        msg += sqlite3_errmsg(db);
    }
    throw std::runtime_error(msg);
}

class Txn {
public:
    explicit Txn(sqlite3* db) : db_(db) {
        if (sqlite3_exec(db_, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) fail(db_, "begin");
    }
    ~Txn() {
        if (done_) return;
        const char* stmt = committed_ ? "COMMIT" : "ROLLBACK";
        sqlite3_exec(db_, stmt, nullptr, nullptr, nullptr);
    }
    void commit() {
        if (sqlite3_exec(db_, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) fail(db_, "commit");
        committed_ = true;
        done_ = true;
    }

private:
    sqlite3* db_ = nullptr;
    bool committed_ = false;
    bool done_ = false;
};

}  // namespace

bool SessionStore::valid_id(const std::string& id) {
    if (id.empty() || id.size() > kSessionIdMax) return false;
    for (unsigned char c : id)
        if (c < 0x20 || c == 0x7f) return false;
    return true;
}

std::string SessionStore::db_path() const { return root_ + "/sessions.db"; }

SessionStore::SessionStore(std::string root) : root_(std::move(root)) {
    std::error_code ec;
    std::filesystem::create_directories(root_, ec);
    int fd = ::open(db_path().c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) throw std::runtime_error("cannot open session db");
    ::fchmod(fd, 0600);
    ::close(fd);
    if (sqlite3_open_v2(db_path().c_str(), &db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        nullptr) != SQLITE_OK)
        fail(db_, "open");
    std::lock_guard<std::mutex> lock(mu_);
    migrate_locked();
}

SessionStore::~SessionStore() {
    if (db_) sqlite3_close(db_);
}

bool SessionStore::table_exists_locked(const char* name) const {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT 1 FROM sqlite_master WHERE name = ?", -1, &st, nullptr) != SQLITE_OK)
        return false;
    sqlite3_bind_text(st, 1, name, -1, SQLITE_STATIC);
    bool found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_finalize(st);
    return found;
}

void SessionStore::migrate_locked() {
    const char* ddl = "CREATE TABLE IF NOT EXISTS sessions(rowid INTEGER PRIMARY KEY AUTOINCREMENT, "
                      "id TEXT NOT NULL UNIQUE, title TEXT NOT NULL, content TEXT NOT NULL, "
                      "updated_ms INTEGER NOT NULL);";
    if (sqlite3_exec(db_, ddl, nullptr, nullptr, nullptr) != SQLITE_OK) fail(db_, "create sessions");
    if (table_exists_locked("sessions_fts")) return;
    const char* fts = "CREATE VIRTUAL TABLE sessions_fts USING fts5(title, content, "
                      "content='sessions', content_rowid='rowid');";
    if (sqlite3_exec(db_, fts, nullptr, nullptr, nullptr) != SQLITE_OK) fail(db_, "create fts");
    if (sqlite3_exec(db_, "INSERT INTO sessions_fts(sessions_fts) VALUES('rebuild')", nullptr, nullptr,
                     nullptr) != SQLITE_OK)
        fail(db_, "rebuild fts");
}

void SessionStore::fts_delete_locked(sqlite3_int64 rowid, const std::string& title,
                                     const std::string& content) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(
            db_, "INSERT INTO sessions_fts(sessions_fts, rowid, title, content) VALUES('delete', ?, ?, ?)",
            -1, &st, nullptr) != SQLITE_OK)
        fail(db_, "fts delete");
    sqlite3_bind_int64(st, 1, rowid);
    sqlite3_bind_text(st, 2, title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, content.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) != SQLITE_DONE) fail(db_, "fts delete");
    sqlite3_finalize(st);
}

void SessionStore::fts_insert_locked(sqlite3_int64 rowid, const std::string& title,
                                     const std::string& content) {
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "INSERT INTO sessions_fts(rowid, title, content) VALUES(?, ?, ?)", -1, &st,
                           nullptr) != SQLITE_OK)
        fail(db_, "fts insert");
    sqlite3_bind_int64(st, 1, rowid);
    sqlite3_bind_text(st, 2, title.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 3, content.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) != SQLITE_DONE) fail(db_, "fts insert");
    sqlite3_finalize(st);
}

Session SessionStore::upsert(const std::string& id, const std::string& title,
                             const std::string& content) {
    if (!valid_id(id)) throw std::runtime_error("invalid session id");
    std::lock_guard<std::mutex> lock(mu_);
    Txn txn(db_);
    Session out;
    out.id = id;
    out.title = title;
    out.content = content;
    out.updated_ms = current_now_ms();

    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT rowid, title, content FROM sessions WHERE id = ?", -1, &st,
                           nullptr) != SQLITE_OK)
        fail(db_, "lookup session");
    sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_STATIC);
    bool exists = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_int64 rowid = 0;
    std::string old_title;
    std::string old_content;
    if (exists) {
        rowid = sqlite3_column_int64(st, 0);
        if (const unsigned char* t = sqlite3_column_text(st, 1))
            old_title = reinterpret_cast<const char*>(t);
        if (const unsigned char* c = sqlite3_column_text(st, 2))
            old_content = reinterpret_cast<const char*>(c);
    }
    sqlite3_finalize(st);

    if (exists) {
        fts_delete_locked(rowid, old_title, old_content);
        st = nullptr;
        if (sqlite3_prepare_v2(db_,
                               "UPDATE sessions SET title = ?, content = ?, updated_ms = ? WHERE id = ?",
                               -1, &st, nullptr) != SQLITE_OK)
            fail(db_, "update session");
        sqlite3_bind_text(st, 1, title.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, content.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 3, out.updated_ms);
        sqlite3_bind_text(st, 4, id.c_str(), -1, SQLITE_STATIC);
        if (sqlite3_step(st) != SQLITE_DONE) fail(db_, "update session");
        sqlite3_finalize(st);
        fts_insert_locked(rowid, title, content);
    } else {
        st = nullptr;
        if (sqlite3_prepare_v2(
                db_, "INSERT INTO sessions(id, title, content, updated_ms) VALUES(?, ?, ?, ?)", -1, &st,
                nullptr) != SQLITE_OK)
            fail(db_, "insert session");
        sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, title.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, content.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 4, out.updated_ms);
        if (sqlite3_step(st) != SQLITE_DONE) fail(db_, "insert session");
        rowid = sqlite3_last_insert_rowid(db_);
        sqlite3_finalize(st);
        fts_insert_locked(rowid, title, content);
    }
    txn.commit();
    return out;
}

std::optional<Session> SessionStore::load(const std::string& id) const {
    if (!valid_id(id)) return std::nullopt;
    std::lock_guard<std::mutex> lock(mu_);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT id, title, content, updated_ms FROM sessions WHERE id = ?", -1, &st,
                           nullptr) != SQLITE_OK)
        return std::nullopt;
    sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_STATIC);
    std::optional<Session> out;
    if (sqlite3_step(st) == SQLITE_ROW) {
        Session s;
        if (const unsigned char* v = sqlite3_column_text(st, 0)) s.id = reinterpret_cast<const char*>(v);
        if (const unsigned char* v = sqlite3_column_text(st, 1))
            s.title = reinterpret_cast<const char*>(v);
        if (const unsigned char* v = sqlite3_column_text(st, 2))
            s.content = reinterpret_cast<const char*>(v);
        s.updated_ms = sqlite3_column_int64(st, 3);
        out = s;
    }
    sqlite3_finalize(st);
    return out;
}

bool SessionStore::remove(const std::string& id) {
    if (!valid_id(id)) return false;
    std::lock_guard<std::mutex> lock(mu_);
    Txn txn(db_);
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT rowid, title, content FROM sessions WHERE id = ?", -1, &st,
                           nullptr) != SQLITE_OK)
        fail(db_, "lookup session");
    sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_STATIC);
    bool found = sqlite3_step(st) == SQLITE_ROW;
    sqlite3_int64 rowid = 0;
    std::string old_title;
    std::string old_content;
    if (found) {
        rowid = sqlite3_column_int64(st, 0);
        if (const unsigned char* t = sqlite3_column_text(st, 1))
            old_title = reinterpret_cast<const char*>(t);
        if (const unsigned char* c = sqlite3_column_text(st, 2))
            old_content = reinterpret_cast<const char*>(c);
    }
    sqlite3_finalize(st);
    if (!found) return false;
    fts_delete_locked(rowid, old_title, old_content);
    st = nullptr;
    if (sqlite3_prepare_v2(db_, "DELETE FROM sessions WHERE id = ?", -1, &st, nullptr) != SQLITE_OK)
        fail(db_, "delete session");
    sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_STATIC);
    if (sqlite3_step(st) != SQLITE_DONE) fail(db_, "delete session");
    sqlite3_finalize(st);
    txn.commit();
    return true;
}

std::vector<Session> SessionStore::list() const {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<Session> out;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "SELECT id, title, content, updated_ms FROM sessions "
                           "ORDER BY updated_ms DESC, rowid",
                           -1, &st, nullptr) != SQLITE_OK)
        return out;
    while (sqlite3_step(st) == SQLITE_ROW) {
        Session s;
        if (const unsigned char* v = sqlite3_column_text(st, 0)) s.id = reinterpret_cast<const char*>(v);
        if (const unsigned char* v = sqlite3_column_text(st, 1))
            s.title = reinterpret_cast<const char*>(v);
        if (const unsigned char* v = sqlite3_column_text(st, 2))
            s.content = reinterpret_cast<const char*>(v);
        s.updated_ms = sqlite3_column_int64(st, 3);
        out.push_back(std::move(s));
    }
    sqlite3_finalize(st);
    return out;
}

std::vector<SessionHit> SessionStore::search(const std::string& query, int limit) const {
    if (limit < 1) limit = kLimitDefault;
    if (limit > kLimitMax) limit = kLimitMax;
    if (query.empty()) return {};
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<SessionHit> hits;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(
            db_,
            "SELECT s.id, s.title, s.updated_ms, f.rank "
            "FROM sessions_fts AS f JOIN sessions AS s ON s.rowid = f.rowid "
            "WHERE sessions_fts MATCH ? ORDER BY f.rank LIMIT ?",
            -1, &st, nullptr) != SQLITE_OK)
        throw std::runtime_error("session db: prepare search");
    std::string fts = "\"";
    for (char c : query) {
        fts += c;
        if (c == '"') fts += '"';
    }
    fts += '"';
    sqlite3_bind_text(st, 1, fts.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 2, limit);
    int rc = SQLITE_DONE;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        SessionHit h;
        if (const unsigned char* v = sqlite3_column_text(st, 0)) h.id = reinterpret_cast<const char*>(v);
        if (const unsigned char* v = sqlite3_column_text(st, 1))
            h.title = reinterpret_cast<const char*>(v);
        h.updated_ms = sqlite3_column_int64(st, 2);
        h.rank = sqlite3_column_double(st, 3);
        hits.push_back(std::move(h));
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) throw std::runtime_error(std::string("session db: search: ") + sqlite3_errmsg(db_));
    return hits;
}

std::vector<SessionHit> search_sessions(SessionStore& store, const std::string& query, int limit) {
    return store.search(query, limit);
}

}  // namespace la
