#include "remote/remote_media_cache.hpp"
#include "remote/remote_util.hpp"
#include <fcntl.h>
#include <unistd.h>
#include <cstdio>
#include <ctime>
#include <fstream>
namespace lollypop {
namespace {
int64_t now_s() { return static_cast<int64_t>(std::time(nullptr)); }
bool valid_sha256(const std::string& s) {
    if (s.size() != 64) return false;
    for (char c : s) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return false;
    }
    return true;
}
std::string lower_str(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}
bool is_within_root(const std::filesystem::path& root, const std::filesystem::path& p) {
    auto r = root.lexically_normal().string();
    auto s = p.lexically_normal().string();
    return s.size() > r.size() && s.compare(0, r.size(), r) == 0 && s[r.size()] == '/';
}
}  // namespace
RemoteMediaCache::RemoteMediaCache(std::filesystem::path root)
    : root_(std::move(root)) {}
RemoteMediaCache::~RemoteMediaCache() { shutdown(); }
bool RemoteMediaCache::initialize() {
    std::error_code ec;
    std::filesystem::create_directories(root_ / "audio", ec);
    std::filesystem::create_directories(root_ / "tmp", ec);
    if (ec) return false;
    std::string dbpath = (root_ / "cache.sqlite").string();
    if (sqlite3_open(dbpath.c_str(), &db_) != SQLITE_OK) {
        if (db_) { sqlite3_close(db_); db_ = nullptr; }
        return false;
    }
    sqlite3_exec(db_, "PRAGMA journal_mode = WAL;", nullptr, nullptr, nullptr);
    const char* schema =
        "CREATE TABLE IF NOT EXISTS entries (sha256 TEXT PRIMARY KEY, size INTEGER NOT NULL,"
        " path TEXT NOT NULL, state TEXT NOT NULL, created_at INTEGER NOT NULL, last_used_at INTEGER NOT NULL);"
        "CREATE TABLE IF NOT EXISTS pins (sha256 TEXT NOT NULL, reason TEXT NOT NULL, owner TEXT NOT NULL,"
        " PRIMARY KEY (sha256, reason, owner));";
    return sqlite3_exec(db_, schema, nullptr, nullptr, nullptr) == SQLITE_OK;
}
void RemoteMediaCache::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_) { sqlite3_close(db_); db_ = nullptr; }
}
bool RemoteMediaCache::exec_sql(const char* sql) {
    return db_ && sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}
void RemoteMediaCache::set_cache_limit(uint64_t bytes) { limit_.store(bytes); }
uint64_t RemoteMediaCache::usage_locked() const {
    if (!db_) return 0;
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, "SELECT COALESCE(SUM(size),0) FROM entries WHERE state='complete';",
                           -1, &stmt, nullptr) != SQLITE_OK) return 0;
    uint64_t total = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) total = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    return total;
}
uint64_t RemoteMediaCache::get_cache_usage() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return usage_locked();
}
std::filesystem::path RemoteMediaCache::temp_path_for(const std::string& token) const {
    return root_ / "tmp" / (token + ".part");
}
std::filesystem::path RemoteMediaCache::final_path_for(const std::string& sha256) const {
    return root_ / "audio" / (lower_str(sha256) + ".flac");
}
uint64_t RemoteMediaCache::get_cached_size(const std::string& sha256) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return 0;
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, "SELECT size FROM entries WHERE sha256=? AND state='complete';",
                           -1, &stmt, nullptr) != SQLITE_OK) return 0;
    sqlite3_bind_text(stmt, 1, lower_str(sha256).c_str(), -1, SQLITE_TRANSIENT);
    uint64_t out = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) out = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    return out;
}
std::optional<std::string> RemoteMediaCache::cached_path(const std::string& sha256) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return std::nullopt;
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, "SELECT path FROM entries WHERE sha256=? AND state='complete';",
                           -1, &stmt, nullptr) != SQLITE_OK) return std::nullopt;
    sqlite3_bind_text(stmt, 1, lower_str(sha256).c_str(), -1, SQLITE_TRANSIENT);
    std::optional<std::string> out;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* t = sqlite3_column_text(stmt, 0);
        if (t) {
            std::filesystem::path p(reinterpret_cast<const char*>(t));
            std::error_code ec;
            if (is_within_root(root_, p) && std::filesystem::exists(p, ec)) {
                out = p.string();
                const_cast<RemoteMediaCache*>(this)->touch_locked(lower_str(sha256));
            }
        }
    }
    sqlite3_finalize(stmt);
    return out;
}
bool RemoteMediaCache::is_cached(const std::string& sha256) const {
    return cached_path(sha256).has_value();
}
void RemoteMediaCache::touch_locked(const std::string& sha256) {
    if (!db_) return;
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, "UPDATE entries SET last_used_at=? WHERE sha256=?;",
                           -1, &stmt, nullptr) != SQLITE_OK) return;
    sqlite3_bind_int64(stmt, 1, now_s());
    sqlite3_bind_text(stmt, 2, sha256.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}
bool RemoteMediaCache::pin(const std::string& sha256, const std::string& reason,
                           const std::string& owner) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return false;
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, "INSERT OR IGNORE INTO pins(sha256, reason, owner) VALUES(?,?,?);",
                           -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, lower_str(sha256).c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, reason.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, owner.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}
bool RemoteMediaCache::unpin(const std::string& sha256, const std::string& reason,
                             const std::string& owner) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return false;
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, "DELETE FROM pins WHERE sha256=? AND reason=? AND owner=?;",
                           -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, lower_str(sha256).c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, reason.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, owner.c_str(), -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE;
}
bool RemoteMediaCache::is_pinned(const std::string& sha256) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return false;
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, "SELECT 1 FROM pins WHERE sha256=? LIMIT 1;",
                           -1, &stmt, nullptr) != SQLITE_OK) return false;
    sqlite3_bind_text(stmt, 1, lower_str(sha256).c_str(), -1, SQLITE_TRANSIENT);
    bool out = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_finalize(stmt);
    return out;
}
Result<std::string> RemoteMediaCache::admit_file(const std::string& temp_path,
                                                 const std::string& expected_sha256,
                                                 uint64_t expected_size) {
    if (!valid_sha256(expected_sha256))
        return Result<std::string>::fail(RemoteErrorCode::CorruptMedia, "invalid sha256");
    std::string sha = lower_str(expected_sha256);
    std::error_code ec;
    auto temp = std::filesystem::path(temp_path);
    if (!std::filesystem::exists(temp, ec))
        return Result<std::string>::fail(RemoteErrorCode::CorruptMedia, "temp download missing");
    uint64_t actual_size = std::filesystem::file_size(temp, ec);
    if (ec || (expected_size != 0 && actual_size != expected_size)) {
        std::filesystem::remove(temp, ec);
        return Result<std::string>::fail(RemoteErrorCode::CorruptMedia, "size mismatch");
    }
    std::string digest = sha256_of_file(temp_path);
    if (digest != sha) {
        std::filesystem::remove(temp, ec);
        return Result<std::string>::fail(RemoteErrorCode::CorruptMedia, "sha256 mismatch");
    }
    auto dest = final_path_for(sha);
    // fsync temp before the atomic rename so the index never points at lost data.
    int fd = ::open(temp_path.c_str(), O_RDONLY);
    if (fd >= 0) { ::fsync(fd); ::close(fd); }
    std::filesystem::rename(temp, dest, ec);
    if (ec) {
        // rename across filesystems shouldn't happen (same root); fall back to copy.
        std::filesystem::copy_file(temp, dest, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) return Result<std::string>::fail(RemoteErrorCode::DiskFull, "cache rename failed");
        std::filesystem::remove(temp, ec);
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!db_) return Result<std::string>::fail(RemoteErrorCode::Internal, "cache closed");
        sqlite3_stmt* stmt;
        const char* sql = "INSERT OR REPLACE INTO entries(sha256,size,path,state,created_at,last_used_at)"
                          " VALUES(?,?,?,?,?,?);";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return Result<std::string>::fail(RemoteErrorCode::Internal, "cache index failed");
        sqlite3_bind_text(stmt, 1, sha.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(actual_size));
        sqlite3_bind_text(stmt, 3, dest.string().c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, "complete", -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 5, now_s());
        sqlite3_bind_int64(stmt, 6, now_s());
        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE)
            return Result<std::string>::fail(RemoteErrorCode::Internal, "cache index failed");
    }
    evict();
    return Result<std::string>::ok(dest.string());
}
EvictResult RemoteMediaCache::evict() {
    EvictResult result;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return result;
    while (usage_locked() > limit_.load()) {
        const char* sql =
            "SELECT e.sha256, e.size, e.path FROM entries e WHERE e.state='complete' "
            "AND e.sha256 NOT IN (SELECT sha256 FROM pins) "
            "ORDER BY e.last_used_at ASC LIMIT 1;";
        sqlite3_stmt* stmt;
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) break;
        std::string sha, path;
        uint64_t size = 0;
        bool found = false;
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* a = sqlite3_column_text(stmt, 0);
            const unsigned char* b = sqlite3_column_text(stmt, 2);
            if (a && b) {
                sha = reinterpret_cast<const char*>(a);
                path = reinterpret_cast<const char*>(b);
                size = static_cast<uint64_t>(sqlite3_column_int64(stmt, 1));
                found = true;
            }
        }
        sqlite3_finalize(stmt);
        if (!found) break;
        sqlite3_stmt* del;
        if (sqlite3_prepare_v2(db_, "DELETE FROM entries WHERE sha256=?;", -1, &del, nullptr) != SQLITE_OK)
            break;
        sqlite3_bind_text(del, 1, sha.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(del);
        sqlite3_finalize(del);
        std::error_code ec;
        std::filesystem::remove(path, ec);
        result.freed_bytes += size;
        result.entries_removed++;
    }
    return result;
}
}  // namespace lollypop
