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
    std::filesystem::create_directories(root_ / "artwork", ec);
    if (ec) return false;
    std::string dbpath = (root_ / "cache.sqlite").string();
    if (sqlite3_open(dbpath.c_str(), &db_) != SQLITE_OK) {
        if (db_) { sqlite3_close(db_); db_ = nullptr; }
        return false;
    }
    sqlite3_exec(db_, "PRAGMA journal_mode = WAL;", nullptr, nullptr, nullptr);
    const char* schema =
        "CREATE TABLE IF NOT EXISTS entries (sha256 TEXT PRIMARY KEY, size INTEGER NOT NULL,"
        " path TEXT NOT NULL, state TEXT NOT NULL, created_at INTEGER NOT NULL, last_used_at INTEGER NOT NULL,"
        " expires_at INTEGER NOT NULL DEFAULT 0, kind TEXT NOT NULL DEFAULT 'audio');"
        "CREATE TABLE IF NOT EXISTS pins (sha256 TEXT NOT NULL, reason TEXT NOT NULL, owner TEXT NOT NULL,"
        " PRIMARY KEY (sha256, reason, owner));";
    if (sqlite3_exec(db_, schema, nullptr, nullptr, nullptr) != SQLITE_OK) {
        sqlite3_close(db_); db_ = nullptr;
        return false;
    }
    if (!migrate_ttl_columns_locked()) return false;
    if (!migrate_kind_column_locked()) return false;
    return true;
}
void RemoteMediaCache::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (db_) { sqlite3_close(db_); db_ = nullptr; }
}
bool RemoteMediaCache::exec_sql(const char* sql) {
    return db_ && sqlite3_exec(db_, sql, nullptr, nullptr, nullptr) == SQLITE_OK;
}

bool RemoteMediaCache::migrate_ttl_columns_locked() {
    // Add expires_at column to existing entries tables that lack it.
    if (!db_) return false;
    // Check if column already exists.
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, "SELECT expires_at FROM entries LIMIT 1;",
                           -1, &stmt, nullptr) != SQLITE_OK) {
        // Column missing; add it.
        const char* alter =
            "ALTER TABLE entries ADD COLUMN expires_at INTEGER NOT NULL DEFAULT 0;";
        return sqlite3_exec(db_, alter, nullptr, nullptr, nullptr) == SQLITE_OK;
    }
    sqlite3_finalize(stmt);
    return true;
}

bool RemoteMediaCache::migrate_kind_column_locked() {
    // Add kind column to existing entries tables that lack it.
    if (!db_) return false;
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, "SELECT kind FROM entries LIMIT 1;",
                           -1, &stmt, nullptr) != SQLITE_OK) {
        // Column missing; add it with default 'audio'.
        const char* alter =
            "ALTER TABLE entries ADD COLUMN kind TEXT NOT NULL DEFAULT 'audio';";
        return sqlite3_exec(db_, alter, nullptr, nullptr, nullptr) == SQLITE_OK;
    }
    sqlite3_finalize(stmt);
    return true;
}

void RemoteMediaCache::set_cache_limit(uint64_t bytes) { limit_.store(bytes); }
void RemoteMediaCache::set_artwork_limit(uint64_t bytes) { artwork_limit_.store(bytes); }
uint64_t RemoteMediaCache::usage_locked() const {
    if (!db_) return 0;
    sqlite3_stmt* stmt;
    int64_t now = now_s();
    if (sqlite3_prepare_v2(db_,
                           "SELECT COALESCE(SUM(size),0) FROM entries "
                           "WHERE state='complete' AND (expires_at = 0 OR expires_at > ?);",
                           -1, &stmt, nullptr) != SQLITE_OK) return 0;
    sqlite3_bind_int64(stmt, 1, now);
    uint64_t total = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) total = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    return total;
}
uint64_t RemoteMediaCache::usage_locked(Kind kind) const {
    if (!db_) return 0;
    sqlite3_stmt* stmt;
    int64_t now = now_s();
    const char* kind_sql = (kind == Kind::Artwork) ? "artwork" : "audio";
    if (sqlite3_prepare_v2(db_,
                           "SELECT COALESCE(SUM(size),0) FROM entries "
                           "WHERE state='complete' AND kind=? "
                           "AND (expires_at = 0 OR expires_at > ?);",
                           -1, &stmt, nullptr) != SQLITE_OK) return 0;
    sqlite3_bind_text(stmt, 1, kind_sql, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, now);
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

std::filesystem::path RemoteMediaCache::artwork_path_for(const std::string& sha256,
                                                          const std::string& ext) const {
    // Validate sha256: 64 hex chars.
    if (sha256.size() != 64) return std::filesystem::path{};
    for (char c : sha256) {
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!ok) return std::filesystem::path{};
    }
    // Allowlist safe image extensions.
    if (ext != ".jpg" && ext != ".jpeg" && ext != ".png" && ext != ".webp")
        return std::filesystem::path{};
    return root_ / "artwork" / (lower_str(sha256) + ext);
}
uint64_t RemoteMediaCache::get_cached_size(const std::string& sha256) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return 0;
    sqlite3_stmt* stmt;
    int64_t now = now_s();
    if (sqlite3_prepare_v2(db_,
                           "SELECT size FROM entries WHERE sha256=? AND state='complete' "
                           "AND (expires_at = 0 OR expires_at > ?);",
                           -1, &stmt, nullptr) != SQLITE_OK) return 0;
    sqlite3_bind_text(stmt, 1, lower_str(sha256).c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 2, now);
    uint64_t out = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) out = static_cast<uint64_t>(sqlite3_column_int64(stmt, 0));
    sqlite3_finalize(stmt);
    return out;
}
std::optional<std::string> RemoteMediaCache::cached_path(const std::string& sha256) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return std::nullopt;
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, "SELECT path, expires_at FROM entries WHERE sha256=? AND state='complete';",
                           -1, &stmt, nullptr) != SQLITE_OK) return std::nullopt;
    sqlite3_bind_text(stmt, 1, lower_str(sha256).c_str(), -1, SQLITE_TRANSIENT);
    std::optional<std::string> out;
    int64_t expires_at = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* t = sqlite3_column_text(stmt, 0);
        expires_at = sqlite3_column_int64(stmt, 1);
        if (t) {
            std::filesystem::path p(reinterpret_cast<const char*>(t));
            std::error_code ec;
            // Treat TTL-expired entries as not cached.
            bool expired = expires_at > 0 && now_s() >= expires_at;
            if (!expired && is_within_root(root_, p) && std::filesystem::exists(p, ec)) {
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
                                                 uint64_t expected_size,
                                                 int64_t ttl_seconds,
                                                 Kind kind,
                                                 const std::string& ext) {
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
    // Pick the kind-specific destination. Artwork lives under artwork/<sha>.<ext>;
    // audio under audio/<sha>.flac. The artwork extension comes from Content-Type/
    // magic-byte detection (allowlisted by artwork_path_for()).
    auto dest = (kind == Kind::Artwork) ? artwork_path_for(sha, ext.empty() ? ".jpg" : ext)
                                        : final_path_for(sha);
    if (dest.empty())
        return Result<std::string>::fail(RemoteErrorCode::CorruptMedia, "invalid artwork path");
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
    int64_t now = now_s();
    int64_t effective_ttl = ttl_seconds >= 0 ? ttl_seconds : ttl_seconds_.load();
    int64_t expires_at = effective_ttl > 0 ? now + effective_ttl : 0;
    const char* kind_sql = (kind == Kind::Artwork) ? "artwork" : "audio";
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!db_) return Result<std::string>::fail(RemoteErrorCode::Internal, "cache closed");
        sqlite3_stmt* stmt;
        const char* sql = "INSERT OR REPLACE INTO entries(sha256,size,path,state,created_at,last_used_at,expires_at,kind)"
                          " VALUES(?,?,?,?,?,?,?,?);";
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return Result<std::string>::fail(RemoteErrorCode::Internal, "cache index failed");
        sqlite3_bind_text(stmt, 1, sha.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(actual_size));
        sqlite3_bind_text(stmt, 3, dest.string().c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(stmt, 4, "complete", -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 5, now);
        sqlite3_bind_int64(stmt, 6, now);
        sqlite3_bind_int64(stmt, 7, expires_at);
        sqlite3_bind_text(stmt, 8, kind_sql, -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(stmt);
        sqlite3_finalize(stmt);
        if (rc != SQLITE_DONE)
            return Result<std::string>::fail(RemoteErrorCode::Internal, "cache index failed");
    }
    evict(kind);
    return Result<std::string>::ok(dest.string());
}
EvictResult RemoteMediaCache::evict() {
    EvictResult result;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return result;
    // 1. Evict TTL-expired entries first (spec 7.8).
    result = evict_expired_locked();
    // 2. Then evict LRU per kind, so audio can never starve artwork and vice
    // versa. Each kind is bounded by its own limit.
    evict_kind_locked(Kind::Audio, result);
    evict_kind_locked(Kind::Artwork, result);
    return result;
}

EvictResult RemoteMediaCache::evict(Kind kind) {
    EvictResult result;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return result;
    result = evict_expired_locked();
    evict_kind_locked(kind, result);
    return result;
}

void RemoteMediaCache::evict_kind_locked(Kind kind, EvictResult& result) {
    const char* kind_sql = (kind == Kind::Artwork) ? "artwork" : "audio";
    uint64_t kind_limit = (kind == Kind::Artwork) ? artwork_limit_.load() : limit_.load();
    while (usage_locked(kind) > kind_limit) {
        const char* sql =
            "SELECT e.sha256, e.size, e.path FROM entries e WHERE e.state='complete' "
            "AND e.kind=? AND e.sha256 NOT IN (SELECT sha256 FROM pins) "
            "ORDER BY e.last_used_at ASC LIMIT 1;";
        sqlite3_stmt* stmt;
        if (sqlite3_prepare_v2(db_, sql, -1, &stmt, nullptr) != SQLITE_OK) break;
        sqlite3_bind_text(stmt, 1, kind_sql, -1, SQLITE_TRANSIENT);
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
}

EvictResult RemoteMediaCache::evict_expired() {
    std::lock_guard<std::mutex> lock(mutex_);
    return evict_expired_locked();
}

EvictResult RemoteMediaCache::evict_expired_locked() {
    EvictResult result;
    if (!db_) return result;
    int64_t now = now_s();
    // Collect expired entries so we can remove their files after deleting rows.
    struct ExpiredEntry {
        std::string path;
        uint64_t size = 0;
    };
    std::vector<ExpiredEntry> expired;
    {
        const char* sel_sql =
            "SELECT path, size FROM entries WHERE state='complete' AND expires_at > 0 AND expires_at <= ?;";
        sqlite3_stmt* sel;
        if (sqlite3_prepare_v2(db_, sel_sql, -1, &sel, nullptr) != SQLITE_OK)
            return result;
        sqlite3_bind_int64(sel, 1, now);
        while (sqlite3_step(sel) == SQLITE_ROW) {
            ExpiredEntry e;
            if (const unsigned char* p = sqlite3_column_text(sel, 0))
                e.path = reinterpret_cast<const char*>(p);
            e.size = static_cast<uint64_t>(sqlite3_column_int64(sel, 1));
            expired.push_back(std::move(e));
        }
        sqlite3_finalize(sel);
    }
    result.entries_removed = static_cast<int>(expired.size());

    const char* del_sql =
        "DELETE FROM entries WHERE state='complete' AND expires_at > 0 AND expires_at <= ?;";
    sqlite3_stmt* del;
    if (sqlite3_prepare_v2(db_, del_sql, -1, &del, nullptr) != SQLITE_OK) return result;
    sqlite3_bind_int64(del, 1, now);
    if (sqlite3_step(del) != SQLITE_DONE) {
        sqlite3_finalize(del);
        return result;
    }
    sqlite3_finalize(del);

    // Remove the now-orphaned files and account the freed bytes.
    std::error_code ec;
    for (auto& e : expired) {
        std::filesystem::remove(e.path, ec);
        result.freed_bytes += e.size;
    }
    return result;
}

void RemoteMediaCache::set_ttl_seconds(int64_t ttl_seconds) { ttl_seconds_.store(ttl_seconds); }

void RemoteMediaCache::set_entry_ttl(const std::string& sha256, int64_t ttl_seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!db_) return;
    int64_t now = now_s();
    int64_t expires_at;
    if (ttl_seconds > 0) {
        expires_at = now + ttl_seconds;   // future expiry
    } else if (ttl_seconds < 0) {
        expires_at = now - 1;             // already expired
    } else {
        expires_at = 0;                   // no TTL
    }
    sqlite3_stmt* stmt;
    if (sqlite3_prepare_v2(db_, "UPDATE entries SET expires_at=? WHERE sha256=?;",
                           -1, &stmt, nullptr) != SQLITE_OK) return;
    sqlite3_bind_int64(stmt, 1, expires_at);
    sqlite3_bind_text(stmt, 2, lower_str(sha256).c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_step(stmt);
    sqlite3_finalize(stmt);
}
}  // namespace lollypop
