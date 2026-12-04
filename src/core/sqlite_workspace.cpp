// SPDX-License-Identifier: GPL-3.0-or-later
// Agent-Versioned-Workspace (proj62, BJTU ZHXZ Team)
// Third-party dependency: SQLite 3.54.1 Amalgamation (Public Domain),
// see ../../third_party/sqlite/THIRD_PARTY_NOTICE.md

#include "sqlite_workspace.hpp"

#include "../../third_party/sqlite/sqlite3.h"
#include "core_json.hpp"
#include "diff_engine.hpp"
#include "sha256.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <unordered_set>

namespace proj62 {

namespace {

constexpr std::uint64_t kSnapshotCadence = 64;

std::uint32_t current_pid() {
#ifdef _WIN32
    return static_cast<std::uint32_t>(GetCurrentProcessId());
#else
    return static_cast<std::uint32_t>(getpid());
#endif
}

std::string generate_instance_id() {
    static std::atomic<std::uint64_t> counter{0};
    return std::to_string(current_pid()) + "-" + std::to_string(core::current_utc_ns()) + "-" +
           std::to_string(++counter);
}

// Process-local registry preventing two writable SqliteWorkspace instances in the SAME process
// from opening the same (db, branch) simultaneously.
std::mutex& local_lock_registry_mutex() {
    static std::mutex m;
    return m;
}
std::unordered_set<std::string>& local_lock_registry() {
    static std::unordered_set<std::string> s;
    return s;
}

struct StmtGuard {
    sqlite3_stmt* stmt = nullptr;
    ~StmtGuard() {
        if (stmt) sqlite3_finalize(stmt);
    }
    StmtGuard() = default;
    explicit StmtGuard(sqlite3_stmt* s) : stmt(s) {}
    StmtGuard(const StmtGuard&) = delete;
    StmtGuard& operator=(const StmtGuard&) = delete;
};

struct TxGuard {
    sqlite3* db = nullptr;
    bool active = false;

    explicit TxGuard(sqlite3* database, const char* begin_sql = "BEGIN IMMEDIATE;") : db(database) {
        char* err = nullptr;
        const int rc = sqlite3_exec(db, begin_sql, nullptr, nullptr, &err);
        if (rc != SQLITE_OK) {
            std::string msg = err ? err : sqlite3_errmsg(db);
            sqlite3_free(err);
            throw std::runtime_error(std::string("SQLite ") + begin_sql + " failed: " + msg);
        }
        active = true;
    }

    void commit() {
        if (!active) return;
        char* err = nullptr;
        const int rc = sqlite3_exec(db, "COMMIT;", nullptr, nullptr, &err);
        if (rc != SQLITE_OK) {
            std::string msg = err ? err : sqlite3_errmsg(db);
            sqlite3_free(err);
            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
            active = false;
            throw std::runtime_error("SQLite COMMIT failed: " + msg);
        }
        active = false;
    }

    ~TxGuard() {
        if (active && db) {
            sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
        }
    }
};

sqlite3_stmt* prepare_stmt(sqlite3* db, const char* sql) {
    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK) {
        throw std::runtime_error(std::string("SQLite prepare failed: ") + sqlite3_errmsg(db) +
                                 " | SQL: " + sql);
    }
    return stmt;
}

void bind_text(sqlite3_stmt* stmt, int idx, const std::string& val) {
    if (sqlite3_bind_text(stmt, idx, val.data(), static_cast<int>(val.size()), SQLITE_TRANSIENT) !=
        SQLITE_OK) {
        throw std::runtime_error("SQLite bind_text failed");
    }
}

void bind_opt_text(sqlite3_stmt* stmt, int idx, const std::optional<std::string>& val) {
    if (val) bind_text(stmt, idx, *val);
    else sqlite3_bind_null(stmt, idx);
}

void bind_opt_u64(sqlite3_stmt* stmt, int idx, const std::optional<std::uint64_t>& val) {
    if (val) sqlite3_bind_int64(stmt, idx, static_cast<sqlite3_int64>(*val));
    else sqlite3_bind_null(stmt, idx);
}

void bind_opt_u32(sqlite3_stmt* stmt, int idx, const std::optional<std::uint32_t>& val) {
    if (val) sqlite3_bind_int64(stmt, idx, static_cast<sqlite3_int64>(*val));
    else sqlite3_bind_null(stmt, idx);
}

std::string col_text(sqlite3_stmt* stmt, int col) {
    const auto* ptr = sqlite3_column_text(stmt, col);
    const int len = sqlite3_column_bytes(stmt, col);
    if (!ptr || len <= 0) return {};
    return std::string(reinterpret_cast<const char*>(ptr), static_cast<std::size_t>(len));
}

std::optional<std::string> col_opt_text(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    return col_text(stmt, col);
}

std::optional<std::uint64_t> col_opt_u64(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    return static_cast<std::uint64_t>(sqlite3_column_int64(stmt, col));
}

std::optional<std::uint32_t> col_opt_u32(sqlite3_stmt* stmt, int col) {
    if (sqlite3_column_type(stmt, col) == SQLITE_NULL) return std::nullopt;
    return static_cast<std::uint32_t>(sqlite3_column_int64(stmt, col));
}

void step_done(sqlite3* db, sqlite3_stmt* stmt) {
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(std::string("SQLite step failed: ") + sqlite3_errmsg(db));
    }
}

void assert_scan_done(sqlite3* db, int rc, const char* context) {
    if (rc != SQLITE_DONE) {
        throw std::runtime_error(std::string("SQLite scan failed in ") + context + ": " +
                                 sqlite3_errmsg(db));
    }
}

void apply_time(std::uint64_t& current, std::uint64_t update) {
    if (update && update != UINT64_MAX) current = update;
}

WorkspaceBackend::Times initial_times() {
    const auto now = core::current_filetime();
    return {now, now, now, now};
}

std::uint64_t merged_interval_bytes(std::vector<std::pair<std::uint64_t, std::uint64_t>>& intervals) {
    if (intervals.empty()) return 0;
    std::sort(intervals.begin(), intervals.end());
    std::uint64_t total = 0;
    std::uint64_t cur_l = intervals[0].first;
    std::uint64_t cur_r = intervals[0].second;
    for (std::size_t i = 1; i < intervals.size(); ++i) {
        if (intervals[i].first <= cur_r) {
            cur_r = (std::max)(cur_r, intervals[i].second);
        } else {
            total += (cur_r - cur_l);
            cur_l = intervals[i].first;
            cur_r = intervals[i].second;
        }
    }
    total += (cur_r - cur_l);
    return total;
}

std::string build_request_params_json(const std::string& op,
                                      const std::string& branch,
                                      const std::string& target,
                                      const std::string& new_branch,
                                      const std::optional<std::string>& git_head) {
    auto o = json::Value::object();
    o.set("op", op);
    o.set("branch", branch);
    o.set("target", target);
    o.set("new_branch", new_branch);
    o.set("git_head", git_head ? json::Value(*git_head) : json::Value(nullptr));
    return o.dump();
}

constexpr const char* kSchemaSql = R"SQL(
CREATE TABLE IF NOT EXISTS meta (
    key TEXT PRIMARY KEY,
    value TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS content_objects (
    sha256 TEXT PRIMARY KEY,
    size INTEGER NOT NULL,
    data BLOB NOT NULL,
    created_utc_ns INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS revisions (
    revision_id INTEGER PRIMARY KEY AUTOINCREMENT,
    parent_revision INTEGER REFERENCES revisions(revision_id),
    branch TEXT NOT NULL,
    op TEXT NOT NULL,
    sequence INTEGER NOT NULL,
    utc_time_ns INTEGER NOT NULL,
    actor_session TEXT NOT NULL DEFAULT '',
    actor_tool TEXT NOT NULL DEFAULT '',
    actor_pid INTEGER,
    summary TEXT NOT NULL DEFAULT '',
    request_id TEXT
);

CREATE TABLE IF NOT EXISTS branches (
    name TEXT PRIMARY KEY,
    head_revision INTEGER NOT NULL REFERENCES revisions(revision_id),
    parent_branch TEXT,
    fork_revision INTEGER REFERENCES revisions(revision_id),
    revs_since_snapshot INTEGER NOT NULL DEFAULT 0,
    created_utc_ns INTEGER NOT NULL,
    git_head TEXT
);

CREATE TABLE IF NOT EXISTS branch_owners (
    branch TEXT PRIMARY KEY REFERENCES branches(name),
    owner_id TEXT NOT NULL,
    pid INTEGER NOT NULL,
    started_utc_ns INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS branch_entries (
    branch TEXT NOT NULL REFERENCES branches(name),
    path_key TEXT NOT NULL,
    path TEXT NOT NULL,
    parent_key TEXT NOT NULL,
    file_id INTEGER NOT NULL,
    is_directory INTEGER NOT NULL,
    file_revision INTEGER NOT NULL,
    content_sha256 TEXT REFERENCES content_objects(sha256),
    size INTEGER NOT NULL,
    allocated INTEGER NOT NULL,
    attributes INTEGER NOT NULL,
    created_ft INTEGER NOT NULL,
    accessed_ft INTEGER NOT NULL,
    written_ft INTEGER NOT NULL,
    changed_ft INTEGER NOT NULL,
    PRIMARY KEY (branch, path_key)
);
CREATE INDEX IF NOT EXISTS idx_branch_entries_parent ON branch_entries(branch, parent_key, path_key);
CREATE INDEX IF NOT EXISTS idx_branch_entries_file ON branch_entries(branch, file_id);

CREATE TABLE IF NOT EXISTS revision_changes (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    revision_id INTEGER NOT NULL REFERENCES revisions(revision_id),
    change_type TEXT NOT NULL,
    path_key TEXT NOT NULL,
    path TEXT NOT NULL,
    file_id INTEGER NOT NULL,
    is_directory INTEGER NOT NULL,
    file_revision INTEGER NOT NULL,
    content_sha256 TEXT REFERENCES content_objects(sha256),
    size INTEGER NOT NULL,
    allocated INTEGER NOT NULL,
    attributes INTEGER NOT NULL,
    created_ft INTEGER NOT NULL,
    accessed_ft INTEGER NOT NULL,
    written_ft INTEGER NOT NULL,
    changed_ft INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_rev_changes_rev ON revision_changes(revision_id, id);
CREATE INDEX IF NOT EXISTS idx_rev_changes_file ON revision_changes(file_id, revision_id);

CREATE TABLE IF NOT EXISTS snapshot_index (
    revision_id INTEGER PRIMARY KEY REFERENCES revisions(revision_id)
);

CREATE TABLE IF NOT EXISTS revision_snapshots (
    revision_id INTEGER NOT NULL REFERENCES revisions(revision_id),
    path_key TEXT NOT NULL,
    path TEXT NOT NULL,
    file_id INTEGER NOT NULL,
    is_directory INTEGER NOT NULL,
    file_revision INTEGER NOT NULL,
    content_sha256 TEXT REFERENCES content_objects(sha256),
    size INTEGER NOT NULL,
    allocated INTEGER NOT NULL,
    attributes INTEGER NOT NULL,
    created_ft INTEGER NOT NULL,
    accessed_ft INTEGER NOT NULL,
    written_ft INTEGER NOT NULL,
    changed_ft INTEGER NOT NULL,
    PRIMARY KEY (revision_id, path_key)
);

CREATE TABLE IF NOT EXISTS file_versions (
    branch TEXT NOT NULL REFERENCES branches(name),
    file_id INTEGER NOT NULL,
    file_revision INTEGER NOT NULL,
    workspace_revision INTEGER REFERENCES revisions(revision_id),
    path TEXT NOT NULL,
    is_directory INTEGER NOT NULL,
    content_sha256 TEXT REFERENCES content_objects(sha256),
    size INTEGER NOT NULL,
    utc_time_ns INTEGER NOT NULL,
    PRIMARY KEY (branch, file_id, file_revision)
);
CREATE INDEX IF NOT EXISTS idx_file_versions_file ON file_versions(file_id, file_revision);

CREATE TABLE IF NOT EXISTS checkpoints (
    name TEXT PRIMARY KEY,
    branch TEXT NOT NULL REFERENCES branches(name),
    target_revision INTEGER NOT NULL REFERENCES revisions(revision_id),
    sequence INTEGER NOT NULL,
    utc_time_ns INTEGER NOT NULL,
    durable INTEGER NOT NULL DEFAULT 0,
    durability_level TEXT NOT NULL DEFAULT 'non_durable_test',
    request_id TEXT,
    git_head TEXT
);

CREATE TABLE IF NOT EXISTS events (
    event_id INTEGER PRIMARY KEY AUTOINCREMENT,
    sequence INTEGER NOT NULL,
    utc_time_ns INTEGER NOT NULL,
    branch TEXT NOT NULL,
    revision_id INTEGER REFERENCES revisions(revision_id),
    op TEXT NOT NULL,
    file_id INTEGER NOT NULL,
    open_id INTEGER NOT NULL,
    path TEXT NOT NULL,
    path_key TEXT NOT NULL DEFAULT '',
    new_path TEXT NOT NULL DEFAULT '',
    new_path_key TEXT NOT NULL DEFAULT '',
    replaced_file_id INTEGER NOT NULL DEFAULT 0,
    offset INTEGER NOT NULL DEFAULT 0,
    length INTEGER NOT NULL DEFAULT 0,
    before_version TEXT NOT NULL DEFAULT '',
    after_version TEXT NOT NULL DEFAULT '',
    before_sha256 TEXT NOT NULL DEFAULT '',
    after_sha256 TEXT NOT NULL DEFAULT '',
    status TEXT NOT NULL,
    actor_session TEXT NOT NULL DEFAULT '',
    actor_pid INTEGER,
    actor_created_ft INTEGER,
    actor_tool TEXT NOT NULL DEFAULT '',
    actor_evidence TEXT NOT NULL DEFAULT 'unknown',
    observation_level TEXT NOT NULL DEFAULT 'backend_exact',
    mount_instance TEXT NOT NULL DEFAULT '',
    request_id TEXT
);
CREATE INDEX IF NOT EXISTS idx_events_branch_seq ON events(branch, sequence);
CREATE INDEX IF NOT EXISTS idx_events_file ON events(file_id, sequence);
CREATE INDEX IF NOT EXISTS idx_events_path_key ON events(path_key, sequence);
CREATE INDEX IF NOT EXISTS idx_events_session ON events(actor_session, sequence);

CREATE TABLE IF NOT EXISTS readset (
    read_id INTEGER PRIMARY KEY AUTOINCREMENT,
    session TEXT NOT NULL,
    task_id TEXT NOT NULL DEFAULT '',
    event_id INTEGER NOT NULL REFERENCES events(event_id),
    event_sequence INTEGER NOT NULL,
    branch TEXT NOT NULL,
    file_id INTEGER NOT NULL,
    path TEXT NOT NULL,
    file_version TEXT NOT NULL,
    content_sha256 TEXT NOT NULL REFERENCES content_objects(sha256),
    offset INTEGER NOT NULL,
    length INTEGER NOT NULL,
    file_size INTEGER NOT NULL,
    observation_level TEXT NOT NULL DEFAULT 'backend_exact',
    actor_tool TEXT NOT NULL DEFAULT '',
    actor_pid INTEGER,
    actor_evidence TEXT NOT NULL DEFAULT 'unknown',
    utc_time_ns INTEGER NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_readset_session ON readset(session, read_id);
CREATE INDEX IF NOT EXISTS idx_readset_file ON readset(file_id, read_id);

CREATE TABLE IF NOT EXISTS knowledge_entries (
    knowledge_id TEXT PRIMARY KEY,
    kind TEXT NOT NULL,
    session TEXT NOT NULL,
    task_id TEXT NOT NULL DEFAULT '',
    branch TEXT NOT NULL REFERENCES branches(name),
    created_revision INTEGER NOT NULL REFERENCES revisions(revision_id),
    watermark_event_id INTEGER NOT NULL DEFAULT 0,
    command TEXT NOT NULL DEFAULT '',
    tool_version TEXT NOT NULL DEFAULT '',
    exit_code INTEGER NOT NULL DEFAULT 0,
    summary TEXT NOT NULL DEFAULT '',
    coverage_complete INTEGER NOT NULL DEFAULT 1,
    coverage_note TEXT NOT NULL DEFAULT '',
    utc_time_ns INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS knowledge_dependencies (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    knowledge_id TEXT NOT NULL REFERENCES knowledge_entries(knowledge_id),
    file_id INTEGER NOT NULL,
    path TEXT NOT NULL,
    file_version TEXT NOT NULL,
    content_sha256 TEXT NOT NULL REFERENCES content_objects(sha256),
    observed_bytes INTEGER NOT NULL,
    file_size INTEGER NOT NULL,
    observation_level TEXT NOT NULL DEFAULT 'backend_exact',
    mixed_versions INTEGER NOT NULL DEFAULT 0,
    observed_versions_json TEXT NOT NULL DEFAULT '[]',
    version_byte_traces_json TEXT NOT NULL DEFAULT '[]'
);
CREATE INDEX IF NOT EXISTS idx_knowledge_deps_kid ON knowledge_dependencies(knowledge_id);

CREATE TABLE IF NOT EXISTS management_requests (
    request_id TEXT PRIMARY KEY,
    op TEXT NOT NULL,
    branch TEXT NOT NULL,
    params_json TEXT NOT NULL,
    status TEXT NOT NULL,
    result_json TEXT NOT NULL,
    event_id INTEGER REFERENCES events(event_id),
    utc_time_ns INTEGER NOT NULL
);

CREATE TABLE IF NOT EXISTS pending_operations (
    branch TEXT NOT NULL,
    op_id TEXT NOT NULL,
    op TEXT NOT NULL,
    owner_id TEXT NOT NULL,
    state TEXT NOT NULL,
    started_utc_ns INTEGER NOT NULL,
    finished_utc_ns INTEGER,
    detail TEXT NOT NULL DEFAULT '',
    PRIMARY KEY (branch, op_id)
);
)SQL";

const char* current_path_fold_scheme() {
#ifdef _WIN32
    return "win32_ordinal_upper_v1";
#else
    return "posix_upper_v1";
#endif
}

bool is_valid_observation_level(std::string_view lvl) {
    return lvl == "backend_exact" || lvl == "winfsp_callback" ||
           lvl == "explicit_adapter" || lvl == "mapped_partial" ||
           lvl == "cache_unknown";
}

} // namespace

// ============================================================================
// OS-level + process-local per-branch exclusive writer lock (fixes P0-1 & P1-4)
// ============================================================================

struct SqliteWorkspace::BranchLockGuard {
    std::string registry_key;
#ifdef _WIN32
    HANDLE handle = INVALID_HANDLE_VALUE;
#else
    int fd = -1;
#endif
    ~BranchLockGuard() { release(); }

    void release() {
#ifdef _WIN32
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
#else
        if (fd >= 0) {
            ::flock(fd, LOCK_UN);
            ::close(fd);
            fd = -1;
        }
#endif
        if (!registry_key.empty()) {
            std::lock_guard g(local_lock_registry_mutex());
            local_lock_registry().erase(registry_key);
            registry_key.clear();
        }
    }
};

// ============================================================================
// Bounded immutable object cache (fixes P1-13)
// ============================================================================

std::optional<Bytes> SqliteWorkspace::ObjectCache::get(const std::string& sha256) {
    const auto it = index_.find(sha256);
    if (it == index_.end()) return std::nullopt;
    lru_.splice(lru_.begin(), lru_, it->second);
    return it->second->second;
}

void SqliteWorkspace::ObjectCache::put(const std::string& sha256, const Bytes& data) {
    if (data.size() > kMaxBytes / 2) return;
    const auto it = index_.find(sha256);
    if (it != index_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second);
        return;
    }
    while ((total_bytes_ + data.size() > kMaxBytes || lru_.size() >= kMaxEntries) && !lru_.empty()) {
        const auto& victim = lru_.back();
        total_bytes_ -= victim.second.size();
        index_.erase(victim.first);
        lru_.pop_back();
    }
    lru_.emplace_front(sha256, data);
    index_[sha256] = lru_.begin();
    total_bytes_ += data.size();
}

// ============================================================================
// Lifecycle, Canonical Path & Locking, Startup Recovery
// ============================================================================

void SqliteWorkspace::resolve_canonical_db_path() {
    if (options_.db_path == ":memory:") {
        canonical_db_path_ = ":memory:";
        return;
    }
    const auto raw_fs = core::host_fs_path(options_.db_path);

#ifdef _WIN32
    // Reject extended/device/UNC namespaces and ambiguous trailing dots/spaces so SQLite's
    // Win32 VFS and our companion .lock/.wal/.shm files ALWAYS refer to the exact same local file.
    auto validate_win32_local_path = [](const std::wstring& path_w, const std::string& label) {
        if (path_w.empty()) {
            throw std::runtime_error(label + " must not be empty");
        }
        if (path_w.rfind(L"\\\\?\\", 0) == 0 || path_w.rfind(L"\\\\.\\", 0) == 0 ||
            path_w.rfind(L"\\\\", 0) == 0 || path_w.rfind(L"//", 0) == 0) {
            throw std::runtime_error(
                "refusing extended, device, or UNC database path (SQLite WAL requires a standard local drive path): " +
                label);
        }
        const std::filesystem::path fp(path_w);
        const auto root_name = fp.root_name().wstring();
        const auto root_dir = fp.root_directory().wstring();
        bool first = true;
        for (const auto& part : fp) {
            const std::wstring comp = part.wstring();
            if (first && !root_name.empty() && comp == root_name) {
                first = false;
                continue;
            }
            first = false;
            if (comp.empty() || comp == root_dir || comp == L"\\" || comp == L"/" ||
                comp == L"." || comp == L"..") {
                continue;
            }
            const wchar_t last = comp.back();
            if (last == L'.' || last == L' ') {
                throw std::runtime_error(
                    "refusing database path with trailing dot or space component (Win32 trims trailing characters): " +
                    label);
            }
            for (wchar_t ch : comp) {
                if (ch < 0x20 || ch == L'<' || ch == L'>' || ch == L'"' || ch == L'|' ||
                    ch == L'?' || ch == L'*' || ch == L':') {
                    throw std::runtime_error("refusing database path with invalid Win32 filename character: " + label);
                }
            }
            std::wstring stem = comp;
            if (const auto dot = stem.find(L'.'); dot != std::wstring::npos) {
                stem.resize(dot);
            }
            std::wstring upper;
            upper.reserve(stem.size());
            for (wchar_t ch : stem) {
                upper.push_back((ch >= L'a' && ch <= L'z') ? static_cast<wchar_t>(ch - 32) : ch);
            }
            if (upper == L"CON" || upper == L"PRN" || upper == L"AUX" || upper == L"NUL" ||
                (upper.size() == 4 && (upper.rfind(L"COM", 0) == 0 || upper.rfind(L"LPT", 0) == 0) &&
                 upper[3] >= L'1' && upper[3] <= L'9')) {
                throw std::runtime_error("refusing reserved Windows device name in database path: " + label);
            }
        }
    };

    // Standard Win32 MAX_PATH is 260 UTF-16 code units (259 + NUL); reserve 26 chars for
    // ".<16-hex-branch-hash>.lock" (22 chars) plus NUL/margin so DB, WAL, SHM and lock all fit.
    constexpr std::size_t kMaxWin32CanonicalDbChars = 232;

    const std::wstring raw_wide = raw_fs.wstring();
    validate_win32_local_path(raw_wide, options_.db_path);

    std::error_code abs_ec;
    const auto abs_raw = std::filesystem::absolute(raw_fs, abs_ec);
    if (abs_ec) {
        throw std::runtime_error("could not absolutize database path '" + options_.db_path +
                                 "': " + abs_ec.message());
    }
    const auto abs_norm = abs_raw.lexically_normal();
    const std::wstring abs_norm_w = abs_norm.wstring();
    validate_win32_local_path(abs_norm_w, options_.db_path);

    // Reject remote/unavailable drive roots BEFORE creating any parent directories.
    if (abs_norm_w.size() >= 3 &&
        ((abs_norm_w[0] >= L'A' && abs_norm_w[0] <= L'Z') ||
         (abs_norm_w[0] >= L'a' && abs_norm_w[0] <= L'z')) &&
        abs_norm_w[1] == L':' && (abs_norm_w[2] == L'\\' || abs_norm_w[2] == L'/')) {
        const std::wstring pre_root = std::wstring(1, abs_norm_w[0]) + L":\\";
        const UINT pre_dtype = GetDriveTypeW(pre_root.c_str());
        if (pre_dtype == DRIVE_REMOTE || pre_dtype == DRIVE_UNKNOWN || pre_dtype == DRIVE_NO_ROOT_DIR) {
            throw std::runtime_error(
                "refusing database path on remote or unavailable drive: " + options_.db_path);
        }
    }

    if (!options_.read_only && raw_fs.has_parent_path() && !raw_fs.parent_path().empty()) {
        std::filesystem::create_directories(raw_fs.parent_path());
    }

    // Use Win32 kernel GetFinalPathNameByHandleW + GetFileInformationByHandle directly so
    // symlinks, NTFS junctions, SUBST drives, 8.3 short names, and hard links are resolved
    // identically across MSVC STL and MinGW-w64 libstdc++ (where weakly_canonical does not
    // follow Windows symlinks).
    auto normalize_and_verify_final_win32_path = [&](std::wstring p) -> std::wstring {
        if (p.rfind(L"\\\\?\\UNC\\", 0) == 0) {
            throw std::runtime_error(
                "refusing UNC/network database path (SQLite WAL is unsupported on SMB/UNC shares): " +
                options_.db_path);
        }
        if (p.rfind(L"\\\\?\\", 0) != 0 || p.size() < 7 ||
            !((p[4] >= L'A' && p[4] <= L'Z') || (p[4] >= L'a' && p[4] <= L'z')) ||
            p[5] != L':' || p[6] != L'\\') {
            throw std::runtime_error(
                "refusing non-local or volume-GUID final database path: " + options_.db_path);
        }
        std::wstring local = p.substr(4);
        const std::wstring drive_root = local.substr(0, 3);
        const UINT dtype = GetDriveTypeW(drive_root.c_str());
        if (dtype == DRIVE_REMOTE || dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) {
            throw std::runtime_error(
                "refusing database path on remote or unavailable drive: " + options_.db_path);
        }
        validate_win32_local_path(local, options_.db_path);
        if (local.size() > kMaxWin32CanonicalDbChars) {
            throw std::runtime_error(
                "canonical database path exceeds standard Win32 MAX_PATH budget when including branch lock suffix: " +
                options_.db_path);
        }
        return local;
    };

    auto query_final_existing = [&](const std::filesystem::path& target,
                                    bool* exists_out,
                                    bool* is_dir_out,
                                    std::uint32_t* hard_links_out) -> std::wstring {
        *exists_out = false;
        if (is_dir_out) *is_dir_out = false;
        if (hard_links_out) *hard_links_out = 0;

        HANDLE h = CreateFileW(target.c_str(), 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) {
                const DWORD attrs = GetFileAttributesW(target.c_str());
                if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
                    throw std::runtime_error(
                        "refusing to open dangling symlink or reparse point as database: " +
                        options_.db_path);
                }
                return {};
            }
            throw std::runtime_error("could not inspect database path '" + options_.db_path +
                                     "' (Win32 error " + std::to_string(err) + ")");
        }
        struct HandleCloser {
            HANDLE h;
            ~HandleCloser() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
        } closer{h};

        BY_HANDLE_FILE_INFORMATION bhfi{};
        if (!GetFileInformationByHandle(h, &bhfi)) {
            throw std::runtime_error("GetFileInformationByHandle failed for database path (Win32 error " +
                                     std::to_string(GetLastError()) + ")");
        }
        const DWORD needed = GetFinalPathNameByHandleW(h, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (needed == 0) {
            throw std::runtime_error("GetFinalPathNameByHandleW failed for database path (Win32 error " +
                                     std::to_string(GetLastError()) + ")");
        }
        std::wstring buf(needed, L'\0');
        const DWORD written = GetFinalPathNameByHandleW(h, buf.data(), needed, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (written == 0 || written >= needed) {
            throw std::runtime_error("GetFinalPathNameByHandleW returned unexpected length (Win32 error " +
                                     std::to_string(GetLastError()) + ")");
        }
        buf.resize(written);
        *exists_out = true;
        if (is_dir_out) *is_dir_out = (bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (hard_links_out) *hard_links_out = static_cast<std::uint32_t>(bhfi.nNumberOfLinks);
        return normalize_and_verify_final_win32_path(std::move(buf));
    };

    bool target_exists = false;
    bool target_is_dir = false;
    std::uint32_t target_links = 0;
    std::wstring resolved_wide = query_final_existing(abs_raw, &target_exists, &target_is_dir, &target_links);

    if (target_exists) {
        if (target_is_dir) {
            throw std::runtime_error("database path points to a directory: " + options_.db_path);
        }
        // Reject multi-hard-link SQLite DBs on BOTH writable and read-only opens (SQLite WAL/SHM safety).
        if (target_links > 1) {
            throw std::runtime_error(
                "refusing database open: database file has multiple hard links (" +
                std::to_string(target_links) + ")");
        }
    } else {
        // Walk up to the deepest existing ancestor (must be a directory!), resolve it via
        // kernel GetFinalPathNameByHandleW, then append the remaining non-existent leaf components.
        std::vector<std::filesystem::path> tail;
        std::filesystem::path probe = abs_norm;
        std::wstring base_wide;
        bool anc_is_dir = false;
        while (true) {
            if (!probe.has_filename() || probe == probe.parent_path()) {
                throw std::runtime_error("could not resolve existing ancestor for database path: " +
                                         options_.db_path);
            }
            tail.push_back(probe.filename());
            probe = probe.parent_path();
            bool anc_exists = false;
            base_wide = query_final_existing(probe, &anc_exists, &anc_is_dir, nullptr);
            if (anc_exists) break;
        }
        if (!anc_is_dir) {
            throw std::runtime_error("database path parent is not a directory: " + options_.db_path);
        }
        std::filesystem::path rebuilt(base_wide);
        for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
            rebuilt /= *it;
        }
        resolved_wide = rebuilt.lexically_normal().wstring();
        validate_win32_local_path(resolved_wide, options_.db_path);
        if (resolved_wide.size() > kMaxWin32CanonicalDbChars) {
            throw std::runtime_error(
                "canonical database path exceeds standard Win32 MAX_PATH budget when including branch lock suffix: " +
                options_.db_path);
        }
    }

    const auto u8 = core::wide_to_utf8_checked(resolved_wide);
    if (!u8 || u8->empty()) {
        throw std::runtime_error("could not convert canonical database path to UTF-8");
    }
    canonical_db_path_ = *u8;
#else
    if (!options_.read_only && raw_fs.has_parent_path() && !raw_fs.parent_path().empty()) {
        std::filesystem::create_directories(raw_fs.parent_path());
    }
    // Resolve symlinks and relative segments into a single canonical host path used by BOTH
    // SQLite and OS/process branch locking (fixes P0-1 symlink alias bypass; fail-closed on errors).
    std::error_code ec;
    const auto resolved = std::filesystem::weakly_canonical(raw_fs, ec);
    if (ec) {
        throw std::runtime_error("could not canonicalize database path '" + options_.db_path +
                                 "': " + ec.message());
    }

    // Refuse database open (both writable and read-only) when multiple hard links alias the same SQLite DB.
    {
        std::error_code ex_ec;
        const bool exists = std::filesystem::exists(resolved, ex_ec);
        if (ex_ec) {
            throw std::runtime_error("could not probe database path existence: " + ex_ec.message());
        }
        if (exists) {
            std::error_code hlec;
            const auto links = std::filesystem::hard_link_count(resolved, hlec);
            if (hlec) {
                throw std::runtime_error("could not verify hard-link count for database: " +
                                         hlec.message());
            }
            if (links > 1) {
                throw std::runtime_error(
                    "refusing database open: database file has multiple hard links (" +
                    std::to_string(links) + ")");
            }
        }
    }

    const auto u8 = core::wide_to_utf8_checked(resolved.wstring());
    if (!u8 || u8->empty()) {
        throw std::runtime_error("could not convert canonical database path to UTF-8");
    }
    canonical_db_path_ = *u8;
#endif
}

bool SqliteWorkspace::probe_branch_lock_held() const {
    if (canonical_db_path_ == ":memory:") return false;
#ifdef _WIN32
    const std::string reg_key = core::make_path_key_utf8(canonical_db_path_) + "|" + options_.branch;
#else
    const std::string reg_key = canonical_db_path_ + "|" + options_.branch;
#endif
    {
        std::lock_guard g(local_lock_registry_mutex());
        if (local_lock_registry().contains(reg_key)) return true;
    }

    const auto branch_hash = Sha256::hash_hex(options_.branch).substr(0, 16);
    const auto lock_path_utf8 = canonical_db_path_ + "." + branch_hash + ".lock";
    const auto lock_fs = core::host_fs_path(lock_path_utf8);
    std::error_code ec;
    if (!std::filesystem::exists(lock_fs, ec) || ec) return false;

#ifdef _WIN32
    HANDLE h = CreateFileW(lock_fs.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        return err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION;
    }
    CloseHandle(h);
    return false;
#else
    const int fd = ::open(lock_fs.c_str(), O_RDWR);
    if (fd < 0) return false;
    const bool held = (::flock(fd, LOCK_EX | LOCK_NB) != 0 && (errno == EWOULDBLOCK || errno == EAGAIN));
    if (!held) ::flock(fd, LOCK_UN);
    ::close(fd);
    return held;
#endif
}

void SqliteWorkspace::acquire_branch_lock() {
    if (options_.read_only || canonical_db_path_ == ":memory:") return;

#ifdef _WIN32
    const std::string canonical_key = core::make_path_key_utf8(canonical_db_path_) + "|" + options_.branch;
#else
    const std::string canonical_key = canonical_db_path_ + "|" + options_.branch;
#endif

    auto guard = std::make_unique<BranchLockGuard>();
    {
        std::lock_guard g(local_lock_registry_mutex());
        if (!local_lock_registry().insert(canonical_key).second) {
            throw std::runtime_error("branch '" + options_.branch +
                                     "' is already open for writing in this process");
        }
        guard->registry_key = canonical_key;
    }

    const auto branch_hash = Sha256::hash_hex(options_.branch).substr(0, 16);
    const auto lock_path_utf8 = canonical_db_path_ + "." + branch_hash + ".lock";
    const auto lock_fs = core::host_fs_path(lock_path_utf8);

#ifdef _WIN32
    HANDLE h = CreateFileW(lock_fs.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        throw std::runtime_error("branch '" + options_.branch +
                                 "' is locked by another active writer process (win32=" +
                                 std::to_string(err) + ")");
    }
    guard->handle = h;
#else
    const int fd = ::open(lock_fs.c_str(), O_CREAT | O_RDWR, 0600);
    if (fd < 0) {
        throw std::runtime_error("could not open branch lock file: " + lock_path_utf8);
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int err = errno;
        ::close(fd);
        throw std::runtime_error("branch '" + options_.branch +
                                 "' is locked by another active writer process (errno=" +
                                 std::to_string(err) + ")");
    }
    guard->fd = fd;
#endif
    branch_lock_ = std::move(guard);
}

void SqliteWorkspace::release_branch_lock() {
    if (branch_lock_) {
        branch_lock_->release();
        branch_lock_.reset();
    }
}

SqliteWorkspace::SqliteWorkspace(CoreOptions options)
    : options_(std::move(options)),
      empty_sha256_(Sha256::hash_hex(Bytes{})),
      instance_id_(options_.instance_id.empty() ? generate_instance_id() : options_.instance_id) {
    if (options_.db_path.empty()) options_.db_path = ":memory:";
    if (options_.branch.empty()) options_.branch = "main";
    if (options_.default_read_observation_level.empty()) {
        options_.default_read_observation_level = "backend_exact";
    }

    resolve_canonical_db_path();
    acquire_branch_lock();

    // Capture pre-open file identity under the branch lock, then after sqlite3_open_v2 inspect
    // SQLite's ACTUAL live OS file handle (SQLITE_FCNTL_WIN32_GET_HANDLE + SQLITE_FCNTL_HAS_MOVED)
    // to prove the open DB handle matches canonical_db_path_, single hard-link, and file ID.
#ifdef _WIN32
    struct WinFileIdentity {
        bool valid = false;
        DWORD vol_serial = 0;
        DWORD idx_high = 0;
        DWORD idx_low = 0;
    };
    auto inspect_win32_handle_identity = [&](HANDLE h, const char* stage) -> WinFileIdentity {
        BY_HANDLE_FILE_INFORMATION bhfi{};
        if (!GetFileInformationByHandle(h, &bhfi)) {
            throw std::runtime_error(std::string(stage) + ": GetFileInformationByHandle failed (Win32 error " +
                                     std::to_string(GetLastError()) + ")");
        }
        if (bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            throw std::runtime_error(std::string(stage) + ": database handle points to a directory");
        }
        if (bhfi.nNumberOfLinks > 1) {
            throw std::runtime_error(std::string(stage) + ": database file has multiple hard links (" +
                                     std::to_string(bhfi.nNumberOfLinks) + ")");
        }
        const DWORD needed = GetFinalPathNameByHandleW(h, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (needed == 0) {
            throw std::runtime_error(std::string(stage) + ": GetFinalPathNameByHandleW failed (Win32 error " +
                                     std::to_string(GetLastError()) + ")");
        }
        std::wstring buf(needed, L'\0');
        const DWORD written = GetFinalPathNameByHandleW(h, buf.data(), needed, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (written == 0 || written >= needed) {
            throw std::runtime_error(std::string(stage) + ": GetFinalPathNameByHandleW length mismatch");
        }
        buf.resize(written);
        if (buf.rfind(L"\\\\?\\UNC\\", 0) == 0 || buf.rfind(L"\\\\?\\", 0) != 0 || buf.size() < 7) {
            throw std::runtime_error(std::string(stage) + ": database handle resolved outside local Win32 namespace");
        }
        const std::wstring local = buf.substr(4);
        const UINT dtype = GetDriveTypeW(local.substr(0, 3).c_str());
        if (dtype == DRIVE_REMOTE || dtype == DRIVE_UNKNOWN || dtype == DRIVE_NO_ROOT_DIR) {
            throw std::runtime_error(std::string(stage) + ": database handle points to remote/unavailable drive");
        }
        const auto cur_u8 = core::wide_to_utf8_checked(local);
        if (!cur_u8 || core::make_path_key_utf8(*cur_u8) != core::make_path_key_utf8(canonical_db_path_)) {
            throw std::runtime_error(std::string(stage) + ": open database handle path differs from canonical lock target");
        }
        return WinFileIdentity{true, bhfi.dwVolumeSerialNumber, bhfi.nFileIndexHigh, bhfi.nFileIndexLow};
    };

    WinFileIdentity pre_open_id;
    if (canonical_db_path_ != ":memory:") {
        try {
            const auto canon_fs = core::host_fs_path(canonical_db_path_);
            HANDLE h = CreateFileW(canon_fs.c_str(), 0,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
            if (h == INVALID_HANDLE_VALUE) {
                const DWORD err = GetLastError();
                if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) {
                    throw std::runtime_error("pre-open database identity check failed (Win32 error " +
                                             std::to_string(err) + ")");
                }
                const DWORD attrs = GetFileAttributesW(canon_fs.c_str());
                if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
                    throw std::runtime_error("database path became a dangling reparse point after lock");
                }
            } else {
                struct Closer {
                    HANDLE h;
                    ~Closer() { CloseHandle(h); }
                } closer{h};
                pre_open_id = inspect_win32_handle_identity(h, "pre-open check");
            }
        } catch (...) {
            release_branch_lock();
            throw;
        }
    }
#else
    auto verify_posix_db_path = [&](bool must_exist) {
        if (canonical_db_path_ == ":memory:") return;
        const auto canon_fs = core::host_fs_path(canonical_db_path_);
        std::error_code ec;
        if (!std::filesystem::exists(canon_fs, ec) || ec) {
            if (!must_exist && !ec) return;
            throw std::runtime_error("post-lock database identity check failed");
        }
        const auto cur = std::filesystem::canonical(canon_fs, ec);
        if (ec) throw std::runtime_error("post-lock canonicalization failed");
        const auto cur_u8 = core::wide_to_utf8_checked(cur.wstring());
        if (!cur_u8 || *cur_u8 != canonical_db_path_) {
            throw std::runtime_error("post-lock check: database target changed after canonicalization");
        }
        const auto links = std::filesystem::hard_link_count(cur, ec);
        if (ec || links > 1) {
            throw std::runtime_error("post-lock check: database file has multiple hard links");
        }
    };
    try {
        verify_posix_db_path(false);
    } catch (...) {
        release_branch_lock();
        throw;
    }
#endif

    const int flags = options_.read_only
                          ? (SQLITE_OPEN_READONLY | SQLITE_OPEN_FULLMUTEX)
                          : (SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX);
    if (sqlite3_open_v2(canonical_db_path_.c_str(), &db_, flags, nullptr) != SQLITE_OK) {
        std::string msg = db_ ? sqlite3_errmsg(db_) : "out of memory";
        if (db_) sqlite3_close(db_);
        db_ = nullptr;
        release_branch_lock();
        throw std::runtime_error("Could not open SQLite database: " + msg);
    }

    try {
        if (canonical_db_path_ != ":memory:") {
#ifdef _WIN32
            HANDLE sqlite_h = INVALID_HANDLE_VALUE;
            const int fc_rc = sqlite3_file_control(db_, "main", SQLITE_FCNTL_WIN32_GET_HANDLE, &sqlite_h);
            if (fc_rc != SQLITE_OK || sqlite_h == nullptr || sqlite_h == INVALID_HANDLE_VALUE) {
                throw std::runtime_error(
                    "could not obtain live SQLite Win32 handle for post-open identity verification");
            }
            const auto open_id = inspect_win32_handle_identity(sqlite_h, "post-open SQLite handle check");
            if (pre_open_id.valid &&
                (open_id.vol_serial != pre_open_id.vol_serial ||
                 open_id.idx_high != pre_open_id.idx_high ||
                 open_id.idx_low != pre_open_id.idx_low)) {
                throw std::runtime_error(
                    "post-open SQLite handle check: underlying file identity changed during sqlite3_open_v2");
            }
#else
            verify_posix_db_path(true);
#endif
            int has_moved = 0;
            if (sqlite3_file_control(db_, "main", SQLITE_FCNTL_HAS_MOVED, &has_moved) == SQLITE_OK &&
                has_moved != 0) {
                throw std::runtime_error(
                    "post-open SQLite check: database file was moved, renamed, or replaced");
            }
        }
        exec_sql("PRAGMA foreign_keys = ON;");
        exec_sql("PRAGMA busy_timeout = 5000;");
        if (!options_.read_only && canonical_db_path_ != ":memory:") {
            exec_sql(options_.wal_mode ? "PRAGMA journal_mode = WAL;" : "PRAGMA journal_mode = DELETE;");
            exec_sql(options_.sync_full ? "PRAGMA synchronous = FULL;" : "PRAGMA synchronous = NORMAL;");
        }
        // Query and verify actual active journal_mode and synchronous settings (fixes P1-7).
        {
            StmtGuard jm(prepare_stmt(db_, "PRAGMA journal_mode;"));
            if (sqlite3_step(jm.stmt) == SQLITE_ROW) actual_journal_mode_ = col_text(jm.stmt, 0);
        }
        {
            StmtGuard sy(prepare_stmt(db_, "PRAGMA synchronous;"));
            if (sqlite3_step(sy.stmt) == SQLITE_ROW) actual_synchronous_ = sqlite3_column_int(sy.stmt, 0);
        }
        durable_storage_ = (canonical_db_path_ != ":memory:" && actual_synchronous_ >= 2);

        init_schema_and_recover();
        load_branch_state_locked();
    } catch (...) {
        if (db_) sqlite3_close_v2(db_);
        db_ = nullptr;
        release_branch_lock();
        throw;
    }
}

SqliteWorkspace::~SqliteWorkspace() {
    std::lock_guard lock(mutex_);
    if (db_) {
        try {
            handles_.clear();
            if (!options_.read_only) {
                TxGuard tx(db_);
                StmtGuard del(prepare_stmt(
                    db_, "DELETE FROM branch_owners WHERE branch = ? AND owner_id = ?;"));
                bind_text(del.stmt, 1, options_.branch);
                bind_text(del.stmt, 2, instance_id_);
                step_done(db_, del.stmt);
                tx.commit();
                if (options_.db_path != ":memory:" && actual_journal_mode_ == "wal") {
                    sqlite3_wal_checkpoint_v2(db_, nullptr, SQLITE_CHECKPOINT_PASSIVE, nullptr, nullptr);
                }
            }
        } catch (...) {
            // Destructor must not throw.
        }
        sqlite3_close_v2(db_);
        db_ = nullptr;
    }
    release_branch_lock();
}

void SqliteWorkspace::exec_sql(const char* sql) {
    char* err = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err);
    if (rc != SQLITE_OK) {
        std::string msg = err ? err : sqlite3_errmsg(db_);
        sqlite3_free(err);
        throw std::runtime_error("SQLite exec failed: " + msg);
    }
}

void SqliteWorkspace::init_schema_and_recover() {
    const auto start = std::chrono::steady_clock::now();
    startup_report_.actual_journal_mode = actual_journal_mode_;
    startup_report_.actual_synchronous = actual_synchronous_;
    startup_report_.durable_storage = durable_storage_;
    startup_report_.instance_id = instance_id_;

    if (options_.read_only) {
        const auto stored_scheme = read_meta_locked("path_fold_scheme", "");
        startup_report_.path_fold_scheme = stored_scheme.empty() ? current_path_fold_scheme() : stored_scheme;
        if (!stored_scheme.empty() && stored_scheme != current_path_fold_scheme()) {
            startup_report_.notes.push_back(
                "database path_fold_scheme=" + stored_scheme +
                " differs from host scheme=" + current_path_fold_scheme() + " (read-only allowed)");
        }
        bool has_owner_row = false;
        {
            StmtGuard q(prepare_stmt(db_, "SELECT 1 FROM branch_owners WHERE branch = ?;"));
            bind_text(q.stmt, 1, options_.branch);
            has_owner_row = (sqlite3_step(q.stmt) == SQLITE_ROW);
        }
        if (!has_owner_row) {
            startup_report_.owner_state = "clean";
            startup_report_.clean_previous_shutdown = true;
        } else if (probe_branch_lock_held()) {
            startup_report_.owner_state = "active_owner";
            startup_report_.clean_previous_shutdown = true;
        } else {
            startup_report_.owner_state = "unclean_needs_recovery";
            startup_report_.clean_previous_shutdown = false;
        }
        {
            StmtGuard q(prepare_stmt(
                db_, "SELECT COUNT(*) FROM pending_operations WHERE branch = ? AND state = 'quarantined';"));
            bind_text(q.stmt, 1, options_.branch);
            if (sqlite3_step(q.stmt) == SQLITE_ROW) {
                startup_report_.quarantined_ops =
                    static_cast<std::uint64_t>(sqlite3_column_int64(q.stmt, 0));
            }
        }
        {
            StmtGuard q(prepare_stmt(
                db_, "SELECT COUNT(*) FROM pending_operations "
                     "WHERE branch = ? AND op IN ('pending_delete', 'uncompleted_delete') "
                     "AND state IN ('in_progress', 'quarantined');"));
            bind_text(q.stmt, 1, options_.branch);
            if (sqlite3_step(q.stmt) == SQLITE_ROW) {
                startup_report_.unresolved_delete_faults =
                    static_cast<std::uint64_t>(sqlite3_column_int64(q.stmt, 0));
            }
        }
        bool quick_ok = false;
        {
            StmtGuard chk(prepare_stmt(db_, "PRAGMA quick_check;"));
            if (sqlite3_step(chk.stmt) == SQLITE_ROW && col_text(chk.stmt, 0) == "ok") {
                quick_ok = true;
            }
        }
        startup_report_.integrity_ok = quick_ok;
        if (!branch_exists_locked(options_.branch)) {
            throw std::runtime_error("Requested branch does not exist: " + options_.branch);
        }
        startup_report_.startup_verify_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start)
                .count());
        return;
    }

    // Refuse writable startup if SQLite structural quick_check fails (fixes P1-9).
    {
        StmtGuard chk(prepare_stmt(db_, "PRAGMA quick_check;"));
        const bool ok = (sqlite3_step(chk.stmt) == SQLITE_ROW && col_text(chk.stmt, 0) == "ok");
        startup_report_.integrity_ok = ok;
        if (!ok) {
            throw std::runtime_error("Refusing writable open: PRAGMA quick_check failed");
        }
    }

    exec_sql(kSchemaSql);

    // Check empty DB, initialize, and perform branch-scoped crash recovery INSIDE one write tx (fixes P1-4).
    {
        TxGuard tx(db_);
        bool is_fresh = false;
        {
            StmtGuard stmt(prepare_stmt(db_, "SELECT COUNT(*) FROM branches;"));
            if (sqlite3_step(stmt.stmt) == SQLITE_ROW) {
                is_fresh = sqlite3_column_int64(stmt.stmt, 0) == 0;
            }
        }
        const auto utc = core::current_utc_ns();

        if (is_fresh) {
            const auto times = initial_times();
            ensure_content_object_locked(empty_sha256_, Bytes{}, utc);

            Actor system_actor{"system", current_pid(), {}, "proj62-core", Evidence::unknown};
            const auto rev1 = insert_revision_locked(
                std::nullopt, "main", "init", 0, utc, system_actor,
                options_.seed_sample ? "init workspace with sample.bin" : "init empty workspace",
                std::nullopt);
            {
                StmtGuard stmt(prepare_stmt(
                    db_, "INSERT INTO branches(name, head_revision, parent_branch, fork_revision, "
                         "revs_since_snapshot, created_utc_ns) VALUES('main', ?, NULL, NULL, 0, ?);"));
                sqlite3_bind_int64(stmt.stmt, 1, static_cast<sqlite3_int64>(rev1));
                sqlite3_bind_int64(stmt.stmt, 2, utc);
                step_done(db_, stmt.stmt);
            }

            std::map<std::string, FileSnapshotEntry> init_entries;
            FileSnapshotEntry root;
            root.file_id = 2;
            root.path = "";
            root.is_directory = true;
            root.file_revision = 1;
            root.version = "v1";
            root.size = 0;
            root.allocated = 0;
            root.attributes = core::attr::kDirectory;
            root.times = times;
            upsert_branch_entry_locked("main", root);
            insert_file_version_locked("main", rev1, root, utc);
            init_entries.emplace("", root);

            if (options_.seed_sample) {
                const Bytes sample_bytes{'A', 'B', 'C', 'D'};
                const auto sample_sha = Sha256::hash_hex(sample_bytes);
                ensure_content_object_locked(sample_sha, sample_bytes, utc);
                FileSnapshotEntry sample;
                sample.file_id = 1;
                sample.path = "sample.bin";
                sample.is_directory = false;
                sample.file_revision = 1;
                sample.version = "v1";
                sample.content_sha256 = sample_sha;
                sample.size = sample_bytes.size();
                sample.allocated = allocation_size(sample_bytes.size());
                sample.attributes = core::attr::kNormal;
                sample.times = times;
                upsert_branch_entry_locked("main", sample);
                insert_file_version_locked("main", rev1, sample, utc);
                init_entries.emplace(core::make_path_key_utf8(sample.path), sample);
            }

            save_snapshot_entries_locked(rev1, init_entries);
            write_meta_locked("schema_version", "3");
            write_meta_locked("path_fold_scheme", current_path_fold_scheme());
            write_meta_locked("next_file_id", "3");
            write_meta_locked("next_sequence", "0");
            write_meta_locked("unclean_recovery_count", "0");
            write_meta_locked("last_startup_utc_ns", std::to_string(utc));
            startup_report_.path_fold_scheme = current_path_fold_scheme();
            startup_report_.owner_state = "clean";

            if (!branch_exists_locked(options_.branch)) {
                throw std::runtime_error("Requested branch does not exist: " + options_.branch);
            }
            {
                StmtGuard own(prepare_stmt(
                    db_, "INSERT INTO branch_owners(branch, owner_id, pid, started_utc_ns) "
                         "VALUES(?, ?, ?, ?);"));
                bind_text(own.stmt, 1, options_.branch);
                bind_text(own.stmt, 2, instance_id_);
                sqlite3_bind_int64(own.stmt, 3, static_cast<sqlite3_int64>(current_pid()));
                sqlite3_bind_int64(own.stmt, 4, utc);
                step_done(db_, own.stmt);
            }
            tx.commit();
            startup_report_.clean_previous_shutdown = true;
            startup_report_.notes.push_back("initialized new workspace database");
        } else {
            const auto stored_scheme = read_meta_locked("path_fold_scheme", "");
            if (!stored_scheme.empty() && stored_scheme != current_path_fold_scheme()) {
                throw std::runtime_error(
                    "refusing writable open: database path_fold_scheme='" + stored_scheme +
                    "' is incompatible with host scheme '" + current_path_fold_scheme() + "'");
            }
            if (stored_scheme.empty()) {
                write_meta_locked("path_fold_scheme", current_path_fold_scheme());
            }
            startup_report_.path_fold_scheme = current_path_fold_scheme();

            if (!branch_exists_locked(options_.branch)) {
                throw std::runtime_error("Requested branch does not exist: " + options_.branch);
            }

            // Because we hold the exclusive OS lock for `options_.branch`, any pre-existing row in
            // `branch_owners` for this exact branch is guaranteed to belong to a dead/crashed owner!
            std::optional<std::string> stale_owner;
            {
                StmtGuard q(prepare_stmt(
                    db_, "SELECT owner_id FROM branch_owners WHERE branch = ?;"));
                bind_text(q.stmt, 1, options_.branch);
                if (sqlite3_step(q.stmt) == SQLITE_ROW) {
                    stale_owner = col_text(q.stmt, 0);
                }
            }
            startup_report_.clean_previous_shutdown = !stale_owner.has_value();
            startup_report_.owner_state = stale_owner ? "recovered_from_unclean" : "clean";

            // Quarantine ONLY in_progress operations belonging to this branch's dead owner(s).
            std::uint64_t quarantined = 0;
            {
                StmtGuard q(prepare_stmt(
                    db_, "SELECT COUNT(*) FROM pending_operations "
                         "WHERE branch = ? AND state = 'in_progress' AND owner_id != ?;"));
                bind_text(q.stmt, 1, options_.branch);
                bind_text(q.stmt, 2, instance_id_);
                if (sqlite3_step(q.stmt) == SQLITE_ROW) {
                    quarantined = static_cast<std::uint64_t>(sqlite3_column_int64(q.stmt, 0));
                }
            }
            if (quarantined > 0) {
                StmtGuard upd(prepare_stmt(
                    db_, "UPDATE pending_operations SET state = 'quarantined', finished_utc_ns = ?, "
                         "detail = detail || ' [quarantined on recovery startup]' "
                         "WHERE branch = ? AND state = 'in_progress' AND owner_id != ?;"));
                sqlite3_bind_int64(upd.stmt, 1, utc);
                bind_text(upd.stmt, 2, options_.branch);
                bind_text(upd.stmt, 3, instance_id_);
                step_done(db_, upd.stmt);
                startup_report_.quarantined_ops = quarantined;
                startup_report_.notes.push_back(
                    "quarantined " + std::to_string(quarantined) +
                    " incomplete pending operation(s) for branch '" + options_.branch + "'");
            }
            {
                StmtGuard dq(prepare_stmt(
                    db_, "SELECT COUNT(*) FROM pending_operations "
                         "WHERE branch = ? AND op IN ('pending_delete', 'uncompleted_delete') "
                         "AND state = 'quarantined';"));
                bind_text(dq.stmt, 1, options_.branch);
                if (sqlite3_step(dq.stmt) == SQLITE_ROW) {
                    startup_report_.unresolved_delete_faults =
                        static_cast<std::uint64_t>(sqlite3_column_int64(dq.stmt, 0));
                }
                if (startup_report_.unresolved_delete_faults > 0) {
                    startup_report_.notes.push_back(
                        "branch has " + std::to_string(startup_report_.unresolved_delete_faults) +
                        " unresolved quarantined delete fault(s); mount must start faulted until acknowledged");
                }
            }
            if (stale_owner) {
                const auto prev_count = std::stoull(read_meta_locked("unclean_recovery_count", "0"));
                write_meta_locked("unclean_recovery_count", std::to_string(prev_count + 1));
                const auto seq = next_sequence_locked();
                Actor system_actor{"system", current_pid(), {}, "proj62-core", Evidence::unknown};
                insert_event_locked(seq, utc, options_.branch, std::nullopt, "recovery_startup",
                                    0, 0, *stale_owner, instance_id_, 0, 0, quarantined,
                                    "", "", "", "", "RECOVERED_UNCLEAN_SHUTDOWN",
                                    system_actor, "backend_exact", std::nullopt);
                startup_report_.notes.push_back(
                    "detected unclean shutdown of previous branch owner " + *stale_owner);
            }

            {
                StmtGuard own(prepare_stmt(
                    db_, "INSERT INTO branch_owners(branch, owner_id, pid, started_utc_ns) "
                         "VALUES(?, ?, ?, ?) "
                         "ON CONFLICT(branch) DO UPDATE SET owner_id=excluded.owner_id, "
                         "pid=excluded.pid, started_utc_ns=excluded.started_utc_ns;"));
                bind_text(own.stmt, 1, options_.branch);
                bind_text(own.stmt, 2, instance_id_);
                sqlite3_bind_int64(own.stmt, 3, static_cast<sqlite3_int64>(current_pid()));
                sqlite3_bind_int64(own.stmt, 4, utc);
                step_done(db_, own.stmt);
            }
            write_meta_locked("last_startup_utc_ns", std::to_string(utc));
            tx.commit();
        }
    }

    startup_report_.startup_verify_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start)
            .count());
}

void SqliteWorkspace::load_branch_state_locked() {
    files_.clear();
    allocated_ = 0;
    expected_head_revision_ = branch_head_locked(options_.branch);

    StmtGuard stmt(prepare_stmt(
        db_, "SELECT path, file_id, is_directory, file_revision, content_sha256, size, allocated, "
             "attributes, created_ft, accessed_ft, written_ft, changed_ft "
             "FROM branch_entries WHERE branch = ?;"));
    bind_text(stmt.stmt, 1, options_.branch);
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
        auto node = std::make_shared<LiveNode>();
        node->utf8_path = col_text(stmt.stmt, 0);
        auto wide = core::utf8_to_wide(node->utf8_path);
        if (!wide || !core::validate_relative_wide_path(*wide, true)) {
            throw std::runtime_error("Unmountable/corrupt path in branch_entries: " + node->utf8_path);
        }
        node->wide_path = std::move(*wide);
        node->id = static_cast<FileId>(sqlite3_column_int64(stmt.stmt, 1));
        node->directory = sqlite3_column_int(stmt.stmt, 2) != 0;
        node->file_revision = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 3));
        node->content_sha256 = col_text(stmt.stmt, 4);
        node->size = static_cast<std::size_t>(sqlite3_column_int64(stmt.stmt, 5));
        node->allocation = static_cast<std::size_t>(sqlite3_column_int64(stmt.stmt, 6));
        node->attributes = static_cast<std::uint32_t>(sqlite3_column_int64(stmt.stmt, 7));
        node->times.created = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 8));
        node->times.accessed = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 9));
        node->times.written = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 10));
        node->times.changed = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 11));
        allocated_ += node->allocation;
        if (!files_.emplace(node->wide_path, std::move(node)).second) {
            throw std::runtime_error("Case-insensitive path collision while loading branch: " +
                                     options_.branch);
        }
    }
    assert_scan_done(db_, rc, "load_branch_state_locked");
}

bool SqliteWorkspace::checkpoint_wal_full_locked() {
    if (canonical_db_path_ == ":memory:" || actual_journal_mode_ != "wal") {
        return durable_storage_;
    }
    // Enforce a strict wall-clock total deadline (<= 1.5s) by temporarily lowering busy_timeout,
    // so an active reader cannot stall a checkpoint/flush for 2 minutes.
    struct BusyTimeoutRestore {
        sqlite3* db;
        ~BusyTimeoutRestore() { sqlite3_busy_timeout(db, 5000); }
    } restore_guard{db_};
    sqlite3_busy_timeout(db_, 50);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    while (true) {
        int log_frames = -1;
        int checkpointed = -1;
        const int rc = sqlite3_wal_checkpoint_v2(db_, nullptr, SQLITE_CHECKPOINT_FULL,
                                                 &log_frames, &checkpointed);
        if (rc == SQLITE_OK && (log_frames <= 0 || checkpointed >= log_frames)) {
            return true;
        }
        if (rc != SQLITE_BUSY && rc != SQLITE_LOCKED && rc != SQLITE_OK) {
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

bool SqliteWorkspace::validate_tree_for_commit_locked(
    const std::map<std::string, FileSnapshotEntry>& tree, std::string* error_out) {
    const auto root_it = tree.find("");
    if (root_it == tree.end() || !root_it->second.is_directory) {
        if (error_out) *error_out = "corrupt target tree: missing required root directory entry";
        return false;
    }
    std::unordered_set<FileId> seen_ids;
    for (const auto& [k, e] : tree) {
        if (!seen_ids.insert(e.file_id).second) {
            if (error_out) *error_out = "corrupt target tree: duplicate file_id " + std::to_string(e.file_id);
            return false;
        }
        const auto wide = core::utf8_to_wide(e.path);
        if (!wide || !core::validate_relative_wide_path(*wide, true)) {
            if (error_out) *error_out = "corrupt target tree: unmountable path '" + e.path + "'";
            return false;
        }
        if (core::make_path_key_utf8(e.path) != k) {
            if (error_out) *error_out = "corrupt target tree: path_key mismatch for '" + e.path + "'";
            return false;
        }
        if (!k.empty()) {
            const auto pk = core::parent_key_of(k);
            const auto pit = tree.find(pk);
            if (pit == tree.end() || !pit->second.is_directory) {
                if (error_out) *error_out = "corrupt target tree: missing parent dir for '" + e.path + "'";
                return false;
            }
        }
        if (!e.is_directory) {
            if (e.content_sha256.empty()) {
                if (error_out) *error_out = "corrupt target tree: empty content_sha256 for '" + e.path + "'";
                return false;
            }
            StmtGuard q(prepare_stmt(db_, "SELECT size FROM content_objects WHERE sha256 = ?;"));
            bind_text(q.stmt, 1, e.content_sha256);
            if (sqlite3_step(q.stmt) != SQLITE_ROW) {
                if (error_out) *error_out = "corrupt target tree: missing content object " + e.content_sha256;
                return false;
            }
            const auto obj_sz = static_cast<std::uint64_t>(sqlite3_column_int64(q.stmt, 0));
            if (obj_sz != e.size) {
                if (error_out) *error_out = "corrupt target tree: content size mismatch for '" + e.path + "'";
                return false;
            }
        }
    }
    return true;
}

std::string SqliteWorkspace::durability_label(bool wal_checkpointed) const {
    if (!durable_storage_) return "non_durable_test";
    if (actual_journal_mode_ == "wal") {
        return wal_checkpointed ? "wal_full_checkpointed" : "wal_full_committed";
    }
    return "non_wal_full_committed";
}

void SqliteWorkspace::trigger_fault(FaultPoint point, const std::string& op) {
    if (fault_hook_) fault_hook_(point, op);
}

std::string SqliteWorkspace::read_meta_locked(const std::string& key, const std::string& def) {
    StmtGuard stmt(prepare_stmt(db_, "SELECT value FROM meta WHERE key = ?;"));
    bind_text(stmt.stmt, 1, key);
    if (sqlite3_step(stmt.stmt) == SQLITE_ROW) return col_text(stmt.stmt, 0);
    return def;
}

void SqliteWorkspace::write_meta_locked(const std::string& key, const std::string& value) {
    StmtGuard stmt(prepare_stmt(
        db_, "INSERT INTO meta(key, value) VALUES(?, ?) "
             "ON CONFLICT(key) DO UPDATE SET value = excluded.value;"));
    bind_text(stmt.stmt, 1, key);
    bind_text(stmt.stmt, 2, value);
    step_done(db_, stmt.stmt);
}

std::uint64_t SqliteWorkspace::next_sequence_locked() {
    const auto cur = std::stoull(read_meta_locked("next_sequence", "0"));
    const auto next = cur + 1;
    write_meta_locked("next_sequence", std::to_string(next));
    return next;
}

FileId SqliteWorkspace::allocate_file_id_locked() {
    const auto id = static_cast<FileId>(std::stoull(read_meta_locked("next_file_id", "3")));
    write_meta_locked("next_file_id", std::to_string(id + 1));
    return id;
}

std::uint64_t SqliteWorkspace::branch_head_locked(const std::string& branch) {
    StmtGuard stmt(prepare_stmt(db_, "SELECT head_revision FROM branches WHERE name = ?;"));
    bind_text(stmt.stmt, 1, branch);
    if (sqlite3_step(stmt.stmt) == SQLITE_ROW) {
        return static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 0));
    }
    throw std::runtime_error("Branch not found: " + branch);
}

void SqliteWorkspace::assert_expected_head_locked(std::uint64_t actual_head) const {
    if (actual_head != expected_head_revision_) {
        throw std::runtime_error("branch head diverged from owner cache (expected r" +
                                 std::to_string(expected_head_revision_) + ", actual r" +
                                 std::to_string(actual_head) + ")");
    }
}

void SqliteWorkspace::advance_branch_head_locked(const std::string& branch,
                                                 std::uint64_t new_rev,
                                                 bool force_snapshot) {
    std::uint64_t since = 0;
    {
        StmtGuard q(prepare_stmt(db_, "SELECT revs_since_snapshot FROM branches WHERE name = ?;"));
        bind_text(q.stmt, 1, branch);
        if (sqlite3_step(q.stmt) == SQLITE_ROW) {
            since = static_cast<std::uint64_t>(sqlite3_column_int64(q.stmt, 0));
        }
    }
    const bool take_snap = force_snapshot || (since + 1 >= kSnapshotCadence);
    {
        StmtGuard upd(prepare_stmt(
            db_, "UPDATE branches SET head_revision = ?, revs_since_snapshot = ? WHERE name = ?;"));
        sqlite3_bind_int64(upd.stmt, 1, static_cast<sqlite3_int64>(new_rev));
        sqlite3_bind_int64(upd.stmt, 2, take_snap ? 0 : static_cast<sqlite3_int64>(since + 1));
        bind_text(upd.stmt, 3, branch);
        step_done(db_, upd.stmt);
    }
    if (take_snap) {
        save_snapshot_for_revision_locked(new_rev);
    }
}

bool SqliteWorkspace::branch_exists_locked(const std::string& branch) {
    StmtGuard stmt(prepare_stmt(db_, "SELECT 1 FROM branches WHERE name = ?;"));
    bind_text(stmt.stmt, 1, branch);
    return sqlite3_step(stmt.stmt) == SQLITE_ROW;
}

bool SqliteWorkspace::is_reserved_checkpoint_name(const std::string& name) {
    if (name.empty() || name == "HEAD" || name == "head") return true;
    std::string_view sv(name);
    if (sv.front() == 'r' || sv.front() == 'R') {
        sv.remove_prefix(1);
        if (!sv.empty() && std::all_of(sv.begin(), sv.end(),
                                       [](unsigned char c) { return c >= '0' && c <= '9'; })) {
            return true;
        }
    }
    if (std::all_of(name.begin(), name.end(),
                    [](unsigned char c) { return c >= '0' && c <= '9'; })) {
        return true;
    }
    return false;
}

void SqliteWorkspace::ensure_content_object_locked(const std::string& sha256,
                                                   const Bytes& data,
                                                   std::int64_t utc_ns) {
    StmtGuard stmt(prepare_stmt(
        db_, "INSERT OR IGNORE INTO content_objects(sha256, size, data, created_utc_ns) "
             "VALUES(?, ?, ?, ?);"));
    bind_text(stmt.stmt, 1, sha256);
    sqlite3_bind_int64(stmt.stmt, 2, static_cast<sqlite3_int64>(data.size()));
    if (data.empty()) {
        sqlite3_bind_blob(stmt.stmt, 3, "", 0, SQLITE_STATIC);
    } else {
        sqlite3_bind_blob(stmt.stmt, 3, data.data(), static_cast<int>(data.size()), SQLITE_TRANSIENT);
    }
    sqlite3_bind_int64(stmt.stmt, 4, utc_ns);
    step_done(db_, stmt.stmt);
    object_cache_.put(sha256, data);
}

std::optional<Bytes> SqliteWorkspace::load_content_object_locked(const std::string& sha256) {
    if (auto cached = object_cache_.get(sha256)) return cached;
    StmtGuard stmt(prepare_stmt(db_, "SELECT size, data FROM content_objects WHERE sha256 = ?;"));
    bind_text(stmt.stmt, 1, sha256);
    if (sqlite3_step(stmt.stmt) != SQLITE_ROW) return std::nullopt;
    const auto expected_size = static_cast<std::size_t>(sqlite3_column_int64(stmt.stmt, 0));
    const auto* ptr = static_cast<const std::uint8_t*>(sqlite3_column_blob(stmt.stmt, 1));
    const auto actual_size = static_cast<std::size_t>(sqlite3_column_bytes(stmt.stmt, 1));
    if (actual_size != expected_size) return std::nullopt;
    Bytes out;
    if (actual_size > 0) out.assign(ptr, ptr + actual_size);
    object_cache_.put(sha256, out);
    return out;
}

std::uint64_t SqliteWorkspace::insert_revision_locked(std::optional<std::uint64_t> parent_rev,
                                                      const std::string& branch,
                                                      const std::string& op,
                                                      std::uint64_t sequence,
                                                      std::int64_t utc_ns,
                                                      const Actor& actor,
                                                      const std::string& summary,
                                                      const std::optional<std::string>& request_id) {
    StmtGuard stmt(prepare_stmt(
        db_, "INSERT INTO revisions(parent_revision, branch, op, sequence, utc_time_ns, "
             "actor_session, actor_tool, actor_pid, summary, request_id) "
             "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?);"));
    bind_opt_u64(stmt.stmt, 1, parent_rev);
    bind_text(stmt.stmt, 2, branch);
    bind_text(stmt.stmt, 3, op);
    sqlite3_bind_int64(stmt.stmt, 4, static_cast<sqlite3_int64>(sequence));
    sqlite3_bind_int64(stmt.stmt, 5, utc_ns);
    bind_text(stmt.stmt, 6, actor.session);
    bind_text(stmt.stmt, 7, actor.tool);
    bind_opt_u32(stmt.stmt, 8, actor.pid);
    bind_text(stmt.stmt, 9, summary);
    bind_opt_text(stmt.stmt, 10, request_id);
    step_done(db_, stmt.stmt);
    return static_cast<std::uint64_t>(sqlite3_last_insert_rowid(db_));
}

void SqliteWorkspace::insert_revision_change_locked(std::uint64_t rev_id,
                                                    const std::string& change_type,
                                                    const FileSnapshotEntry& entry) {
    const auto key = core::make_path_key_utf8(entry.path);
    StmtGuard stmt(prepare_stmt(
        db_, "INSERT INTO revision_changes(revision_id, change_type, path_key, path, file_id, "
             "is_directory, file_revision, content_sha256, size, allocated, attributes, "
             "created_ft, accessed_ft, written_ft, changed_ft) "
             "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);"));
    sqlite3_bind_int64(stmt.stmt, 1, static_cast<sqlite3_int64>(rev_id));
    bind_text(stmt.stmt, 2, change_type);
    bind_text(stmt.stmt, 3, key);
    bind_text(stmt.stmt, 4, entry.path);
    sqlite3_bind_int64(stmt.stmt, 5, static_cast<sqlite3_int64>(entry.file_id));
    sqlite3_bind_int(stmt.stmt, 6, entry.is_directory ? 1 : 0);
    sqlite3_bind_int64(stmt.stmt, 7, static_cast<sqlite3_int64>(entry.file_revision));
    if (entry.is_directory) sqlite3_bind_null(stmt.stmt, 8);
    else bind_text(stmt.stmt, 8, entry.content_sha256);
    sqlite3_bind_int64(stmt.stmt, 9, static_cast<sqlite3_int64>(entry.size));
    sqlite3_bind_int64(stmt.stmt, 10, static_cast<sqlite3_int64>(entry.allocated));
    sqlite3_bind_int64(stmt.stmt, 11, static_cast<sqlite3_int64>(entry.attributes));
    sqlite3_bind_int64(stmt.stmt, 12, static_cast<sqlite3_int64>(entry.times.created));
    sqlite3_bind_int64(stmt.stmt, 13, static_cast<sqlite3_int64>(entry.times.accessed));
    sqlite3_bind_int64(stmt.stmt, 14, static_cast<sqlite3_int64>(entry.times.written));
    sqlite3_bind_int64(stmt.stmt, 15, static_cast<sqlite3_int64>(entry.times.changed));
    step_done(db_, stmt.stmt);
}

bool SqliteWorkspace::snapshot_exists_locked(std::uint64_t rev_id) {
    StmtGuard stmt(prepare_stmt(db_, "SELECT 1 FROM snapshot_index WHERE revision_id = ?;"));
    sqlite3_bind_int64(stmt.stmt, 1, static_cast<sqlite3_int64>(rev_id));
    return sqlite3_step(stmt.stmt) == SQLITE_ROW;
}

void SqliteWorkspace::save_snapshot_entries_locked(
    std::uint64_t rev_id, const std::map<std::string, FileSnapshotEntry>& entries) {
    if (snapshot_exists_locked(rev_id)) return;
    {
        StmtGuard idx(prepare_stmt(db_, "INSERT INTO snapshot_index(revision_id) VALUES(?);"));
        sqlite3_bind_int64(idx.stmt, 1, static_cast<sqlite3_int64>(rev_id));
        step_done(db_, idx.stmt);
    }
    StmtGuard stmt(prepare_stmt(
        db_, "INSERT INTO revision_snapshots(revision_id, path_key, path, file_id, "
             "is_directory, file_revision, content_sha256, size, allocated, attributes, "
             "created_ft, accessed_ft, written_ft, changed_ft) "
             "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);"));
    for (const auto& [key, entry] : entries) {
        sqlite3_reset(stmt.stmt);
        sqlite3_clear_bindings(stmt.stmt);
        sqlite3_bind_int64(stmt.stmt, 1, static_cast<sqlite3_int64>(rev_id));
        bind_text(stmt.stmt, 2, key);
        bind_text(stmt.stmt, 3, entry.path);
        sqlite3_bind_int64(stmt.stmt, 4, static_cast<sqlite3_int64>(entry.file_id));
        sqlite3_bind_int(stmt.stmt, 5, entry.is_directory ? 1 : 0);
        sqlite3_bind_int64(stmt.stmt, 6, static_cast<sqlite3_int64>(entry.file_revision));
        if (entry.is_directory) sqlite3_bind_null(stmt.stmt, 7);
        else bind_text(stmt.stmt, 7, entry.content_sha256);
        sqlite3_bind_int64(stmt.stmt, 8, static_cast<sqlite3_int64>(entry.size));
        sqlite3_bind_int64(stmt.stmt, 9, static_cast<sqlite3_int64>(entry.allocated));
        sqlite3_bind_int64(stmt.stmt, 10, static_cast<sqlite3_int64>(entry.attributes));
        sqlite3_bind_int64(stmt.stmt, 11, static_cast<sqlite3_int64>(entry.times.created));
        sqlite3_bind_int64(stmt.stmt, 12, static_cast<sqlite3_int64>(entry.times.accessed));
        sqlite3_bind_int64(stmt.stmt, 13, static_cast<sqlite3_int64>(entry.times.written));
        sqlite3_bind_int64(stmt.stmt, 14, static_cast<sqlite3_int64>(entry.times.changed));
        step_done(db_, stmt.stmt);
    }
}

void SqliteWorkspace::save_snapshot_for_revision_locked(std::uint64_t rev_id) {
    if (snapshot_exists_locked(rev_id)) return;
    // Always snapshot the IMMUTABLE reconstructed state of rev_id (fixes P1-5).
    const auto tree = reconstruct_tree_locked(rev_id);
    if (!tree) throw std::runtime_error("cannot snapshot missing revision r" + std::to_string(rev_id));
    save_snapshot_entries_locked(rev_id, *tree);
}

void SqliteWorkspace::upsert_branch_entry_locked(const std::string& branch,
                                                 const FileSnapshotEntry& entry) {
    const auto key = core::make_path_key_utf8(entry.path);
    const auto parent_key = core::parent_key_of(key);
    StmtGuard stmt(prepare_stmt(
        db_, "INSERT INTO branch_entries(branch, path_key, path, parent_key, file_id, "
             "is_directory, file_revision, content_sha256, size, allocated, attributes, "
             "created_ft, accessed_ft, written_ft, changed_ft) "
             "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
             "ON CONFLICT(branch, path_key) DO UPDATE SET "
             "path=excluded.path, parent_key=excluded.parent_key, file_id=excluded.file_id, "
             "is_directory=excluded.is_directory, file_revision=excluded.file_revision, "
             "content_sha256=excluded.content_sha256, size=excluded.size, allocated=excluded.allocated, "
             "attributes=excluded.attributes, created_ft=excluded.created_ft, "
             "accessed_ft=excluded.accessed_ft, written_ft=excluded.written_ft, changed_ft=excluded.changed_ft;"));
    bind_text(stmt.stmt, 1, branch);
    bind_text(stmt.stmt, 2, key);
    bind_text(stmt.stmt, 3, entry.path);
    bind_text(stmt.stmt, 4, parent_key);
    sqlite3_bind_int64(stmt.stmt, 5, static_cast<sqlite3_int64>(entry.file_id));
    sqlite3_bind_int(stmt.stmt, 6, entry.is_directory ? 1 : 0);
    sqlite3_bind_int64(stmt.stmt, 7, static_cast<sqlite3_int64>(entry.file_revision));
    if (entry.is_directory) sqlite3_bind_null(stmt.stmt, 8);
    else bind_text(stmt.stmt, 8, entry.content_sha256);
    sqlite3_bind_int64(stmt.stmt, 9, static_cast<sqlite3_int64>(entry.size));
    sqlite3_bind_int64(stmt.stmt, 10, static_cast<sqlite3_int64>(entry.allocated));
    sqlite3_bind_int64(stmt.stmt, 11, static_cast<sqlite3_int64>(entry.attributes));
    sqlite3_bind_int64(stmt.stmt, 12, static_cast<sqlite3_int64>(entry.times.created));
    sqlite3_bind_int64(stmt.stmt, 13, static_cast<sqlite3_int64>(entry.times.accessed));
    sqlite3_bind_int64(stmt.stmt, 14, static_cast<sqlite3_int64>(entry.times.written));
    sqlite3_bind_int64(stmt.stmt, 15, static_cast<sqlite3_int64>(entry.times.changed));
    step_done(db_, stmt.stmt);
}

void SqliteWorkspace::delete_branch_entry_locked(const std::string& branch, const std::string& path_key) {
    StmtGuard stmt(prepare_stmt(
        db_, "DELETE FROM branch_entries WHERE branch = ? AND path_key = ?;"));
    bind_text(stmt.stmt, 1, branch);
    bind_text(stmt.stmt, 2, path_key);
    step_done(db_, stmt.stmt);
}

void SqliteWorkspace::insert_file_version_locked(const std::string& branch,
                                                 std::optional<std::uint64_t> workspace_rev,
                                                 const FileSnapshotEntry& entry,
                                                 std::int64_t utc_ns) {
    // Strict INSERT (NO OR REPLACE) so version collisions fail loudly (fixes P0-1).
    StmtGuard stmt(prepare_stmt(
        db_, "INSERT INTO file_versions(branch, file_id, file_revision, workspace_revision, "
             "path, is_directory, content_sha256, size, utc_time_ns) "
             "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?);"));
    bind_text(stmt.stmt, 1, branch);
    sqlite3_bind_int64(stmt.stmt, 2, static_cast<sqlite3_int64>(entry.file_id));
    sqlite3_bind_int64(stmt.stmt, 3, static_cast<sqlite3_int64>(entry.file_revision));
    bind_opt_u64(stmt.stmt, 4, workspace_rev);
    bind_text(stmt.stmt, 5, entry.path);
    sqlite3_bind_int(stmt.stmt, 6, entry.is_directory ? 1 : 0);
    if (entry.is_directory) sqlite3_bind_null(stmt.stmt, 7);
    else bind_text(stmt.stmt, 7, entry.content_sha256);
    sqlite3_bind_int64(stmt.stmt, 8, static_cast<sqlite3_int64>(entry.size));
    sqlite3_bind_int64(stmt.stmt, 9, utc_ns);
    step_done(db_, stmt.stmt);
}

std::uint64_t SqliteWorkspace::max_file_revision_locked(const std::string& branch, FileId file_id) {
    StmtGuard stmt(prepare_stmt(
        db_, "SELECT COALESCE(MAX(file_revision), 0) FROM file_versions WHERE branch = ? AND file_id = ?;"));
    bind_text(stmt.stmt, 1, branch);
    sqlite3_bind_int64(stmt.stmt, 2, static_cast<sqlite3_int64>(file_id));
    if (sqlite3_step(stmt.stmt) == SQLITE_ROW) {
        return static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 0));
    }
    return 0;
}

std::uint64_t SqliteWorkspace::insert_event_locked(std::uint64_t sequence,
                                                   std::int64_t utc_ns,
                                                   const std::string& branch,
                                                   std::optional<std::uint64_t> revision_id,
                                                   const std::string& op,
                                                   FileId file_id,
                                                   OpenId open_id,
                                                   const std::string& path,
                                                   const std::string& new_path,
                                                   FileId replaced_file_id,
                                                   std::uint64_t offset,
                                                   std::uint64_t length,
                                                   const std::string& before_version,
                                                   const std::string& after_version,
                                                   const std::string& before_sha256,
                                                   const std::string& after_sha256,
                                                   const std::string& status_str,
                                                   const Actor& actor,
                                                   const std::string& observation_level,
                                                   const std::optional<std::string>& request_id) {
    const auto pkey = core::make_path_key_utf8(path);
    const auto npkey = core::make_path_key_utf8(new_path);
    StmtGuard stmt(prepare_stmt(
        db_, "INSERT INTO events(sequence, utc_time_ns, branch, revision_id, op, file_id, open_id, "
             "path, path_key, new_path, new_path_key, replaced_file_id, offset, length, "
             "before_version, after_version, before_sha256, after_sha256, status, actor_session, "
             "actor_pid, actor_created_ft, actor_tool, actor_evidence, observation_level, "
             "mount_instance, request_id) "
             "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);"));
    sqlite3_bind_int64(stmt.stmt, 1, static_cast<sqlite3_int64>(sequence));
    sqlite3_bind_int64(stmt.stmt, 2, utc_ns);
    bind_text(stmt.stmt, 3, branch);
    bind_opt_u64(stmt.stmt, 4, revision_id);
    bind_text(stmt.stmt, 5, op);
    sqlite3_bind_int64(stmt.stmt, 6, static_cast<sqlite3_int64>(file_id));
    sqlite3_bind_int64(stmt.stmt, 7, static_cast<sqlite3_int64>(open_id));
    bind_text(stmt.stmt, 8, path);
    bind_text(stmt.stmt, 9, pkey);
    bind_text(stmt.stmt, 10, new_path);
    bind_text(stmt.stmt, 11, npkey);
    sqlite3_bind_int64(stmt.stmt, 12, static_cast<sqlite3_int64>(replaced_file_id));
    sqlite3_bind_int64(stmt.stmt, 13, static_cast<sqlite3_int64>(offset));
    sqlite3_bind_int64(stmt.stmt, 14, static_cast<sqlite3_int64>(length));
    bind_text(stmt.stmt, 15, before_version);
    bind_text(stmt.stmt, 16, after_version);
    bind_text(stmt.stmt, 17, before_sha256);
    bind_text(stmt.stmt, 18, after_sha256);
    bind_text(stmt.stmt, 19, status_str);
    bind_text(stmt.stmt, 20, actor.session);
    bind_opt_u32(stmt.stmt, 21, actor.pid);
    bind_opt_u64(stmt.stmt, 22, actor.process_created_filetime);
    bind_text(stmt.stmt, 23, actor.tool);
    bind_text(stmt.stmt, 24, core::evidence_to_string(actor.evidence));
    bind_text(stmt.stmt, 25, observation_level);
    bind_text(stmt.stmt, 26, instance_id_);
    bind_opt_text(stmt.stmt, 27, request_id);
    step_done(db_, stmt.stmt);
    return static_cast<std::uint64_t>(sqlite3_last_insert_rowid(db_));
}

void SqliteWorkspace::insert_readset_locked(const std::string& session,
                                            const std::string& task_id,
                                            std::uint64_t event_id,
                                            std::uint64_t sequence,
                                            const std::string& branch,
                                            FileId file_id,
                                            const std::string& path,
                                            const std::string& file_version,
                                            const std::string& content_sha256,
                                            std::uint64_t offset,
                                            std::uint64_t length,
                                            std::uint64_t file_size,
                                            const std::string& observation_level,
                                            const Actor& actor,
                                            std::int64_t utc_ns) {
    StmtGuard stmt(prepare_stmt(
        db_, "INSERT INTO readset(session, task_id, event_id, event_sequence, branch, file_id, "
             "path, file_version, content_sha256, offset, length, file_size, observation_level, "
             "actor_tool, actor_pid, actor_evidence, utc_time_ns) "
             "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);"));
    bind_text(stmt.stmt, 1, session);
    bind_text(stmt.stmt, 2, task_id);
    sqlite3_bind_int64(stmt.stmt, 3, static_cast<sqlite3_int64>(event_id));
    sqlite3_bind_int64(stmt.stmt, 4, static_cast<sqlite3_int64>(sequence));
    bind_text(stmt.stmt, 5, branch);
    sqlite3_bind_int64(stmt.stmt, 6, static_cast<sqlite3_int64>(file_id));
    bind_text(stmt.stmt, 7, path);
    bind_text(stmt.stmt, 8, file_version);
    bind_text(stmt.stmt, 9, content_sha256);
    sqlite3_bind_int64(stmt.stmt, 10, static_cast<sqlite3_int64>(offset));
    sqlite3_bind_int64(stmt.stmt, 11, static_cast<sqlite3_int64>(length));
    sqlite3_bind_int64(stmt.stmt, 12, static_cast<sqlite3_int64>(file_size));
    bind_text(stmt.stmt, 13, observation_level);
    bind_text(stmt.stmt, 14, actor.tool);
    bind_opt_u32(stmt.stmt, 15, actor.pid);
    bind_text(stmt.stmt, 16, core::evidence_to_string(actor.evidence));
    sqlite3_bind_int64(stmt.stmt, 17, utc_ns);
    step_done(db_, stmt.stmt);
}

std::optional<std::tuple<std::string, std::string, std::string, std::string>>
SqliteWorkspace::find_management_request_locked(const std::string& request_id) {
    StmtGuard stmt(prepare_stmt(
        db_, "SELECT op, branch, params_json, result_json FROM management_requests WHERE request_id = ?;"));
    bind_text(stmt.stmt, 1, request_id);
    if (sqlite3_step(stmt.stmt) == SQLITE_ROW) {
        return std::make_tuple(col_text(stmt.stmt, 0), col_text(stmt.stmt, 1),
                               col_text(stmt.stmt, 2), col_text(stmt.stmt, 3));
    }
    return std::nullopt;
}

void SqliteWorkspace::save_management_request_locked(const std::string& request_id,
                                                     const std::string& op,
                                                     const std::string& branch,
                                                     const std::string& params_json,
                                                     const std::string& status_str,
                                                     const std::string& result_json,
                                                     std::uint64_t event_id,
                                                     std::int64_t utc_ns) {
    StmtGuard stmt(prepare_stmt(
        db_, "INSERT INTO management_requests(request_id, op, branch, params_json, status, "
             "result_json, event_id, utc_time_ns) VALUES(?, ?, ?, ?, ?, ?, ?, ?);"));
    bind_text(stmt.stmt, 1, request_id);
    bind_text(stmt.stmt, 2, op);
    bind_text(stmt.stmt, 3, branch);
    bind_text(stmt.stmt, 4, params_json);
    bind_text(stmt.stmt, 5, status_str);
    bind_text(stmt.stmt, 6, result_json);
    sqlite3_bind_int64(stmt.stmt, 7, static_cast<sqlite3_int64>(event_id));
    sqlite3_bind_int64(stmt.stmt, 8, utc_ns);
    step_done(db_, stmt.stmt);
}

WorkspaceBackend::FileInfo SqliteWorkspace::to_file_info(const LiveNode& node) {
    return {node.id, node.size, node.directory, node.attributes, node.times, node.allocation};
}

FileSnapshotEntry SqliteWorkspace::to_snapshot_entry(const LiveNode& node) {
    FileSnapshotEntry e;
    e.file_id = node.id;
    e.path = node.utf8_path;
    e.is_directory = node.directory;
    e.file_revision = node.file_revision;
    e.version = version_string(node.file_revision);
    e.content_sha256 = node.directory ? "" : node.content_sha256;
    e.size = node.size;
    e.allocated = node.allocation;
    e.attributes = node.attributes;
    e.times = node.times;
    return e;
}

Actor SqliteWorkspace::merge_actor(const Actor& call_actor, const Actor& opener) {
    Actor merged = opener;
    if (!call_actor.session.empty()) merged.session = call_actor.session;
    if (call_actor.pid) merged.pid = call_actor.pid;
    if (call_actor.process_created_filetime) {
        merged.process_created_filetime = call_actor.process_created_filetime;
    }
    if (!call_actor.tool.empty()) merged.tool = call_actor.tool;
    if (call_actor.evidence != Evidence::unknown) merged.evidence = call_actor.evidence;
    return merged;
}

bool SqliteWorkspace::parent_exists_locked(std::wstring_view path) const {
    const auto split = path.rfind(L'\\');
    const auto parent = files_.find(split == std::wstring_view::npos ? std::wstring_view{}
                                                                     : path.substr(0, split));
    return parent != files_.end() && parent->second->directory &&
           !parent->second->directory_delete_pending;
}

bool SqliteWorkspace::has_children_locked(std::wstring_view path) const {
    std::wstring prefix(path);
    prefix += L'\\';
    const auto child = files_.lower_bound(prefix);
    if (child == files_.end()) return false;
    return core::wide_has_prefix(child->first, prefix);
}

OpenResult SqliteWorkspace::add_handle_locked(const std::shared_ptr<LiveNode>& node,
                                              bool writable,
                                              const Actor& actor) {
    const auto id = next_handle_++;
    handles_.emplace(id, OpenHandle{node, writable, actor});
    return {Status::ok, node->id, id};
}

// ============================================================================
// WorkspaceIo & WorkspaceBackend implementation
// ============================================================================

OpenResult SqliteWorkspace::open(const std::string& branch, const std::string& path,
                                 bool writable, const Actor& actor) {
    if (branch != options_.branch) return {Status::not_found};
    const auto normalized = core::normalize_utf8_relpath(path);
    const auto wide = core::utf8_to_wide(normalized);
    if (!wide) return {Status::not_found};
    return open_file(*wide, writable, nullptr, actor);
}

OpenResult SqliteWorkspace::open_file(std::wstring_view path, bool writable, FileInfo* info,
                                      const Actor& actor) {
    std::lock_guard lock(mutex_);
    if (!core::validate_relative_wide_path(path, true)) return {Status::not_found};
    if (writable && options_.read_only) return {Status::access_denied};
    const auto it = files_.find(path);
    if (it == files_.end()) return {Status::not_found};
    if (info) *info = to_file_info(*it->second);
    return add_handle_locked(it->second, writable && !it->second->directory, actor);
}

OpenResult SqliteWorkspace::create(std::wstring_view path, bool writable, bool directory,
                                   std::uint32_t attributes, const Actor& actor) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) return {Status::access_denied};
    if (!core::validate_relative_wide_path(path, false)) return {Status::access_denied};
    if (files_.contains(path)) return {Status::conflict};
    if (!parent_exists_locked(path)) return {Status::not_found};

    const auto utf8_opt = core::wide_to_utf8_checked(path);
    if (!utf8_opt) return {Status::access_denied};

    auto node = std::make_shared<LiveNode>();
    node->directory = directory;
    node->file_revision = 1;
    node->content_sha256 = directory ? "" : empty_sha256_;
    node->size = 0;
    node->allocation = 0;
    node->attributes = core::normalize_attributes(attributes, directory);
    node->times = initial_times();
    node->wide_path = std::wstring(path);
    node->utf8_path = *utf8_opt;

    const auto utc = core::current_utc_ns();
    const OpenId open_id = next_handle_;
    std::uint64_t new_rev = 0;
    {
        TxGuard tx(db_);
        const auto cur_head = branch_head_locked(options_.branch);
        assert_expected_head_locked(cur_head);
        node->id = allocate_file_id_locked();
        const auto seq = next_sequence_locked();
        const auto snap = to_snapshot_entry(*node);
        new_rev = insert_revision_locked(cur_head, options_.branch, "create", seq, utc, actor,
                                         "create " + node->utf8_path, std::nullopt);
        upsert_branch_entry_locked(options_.branch, snap);
        insert_revision_change_locked(new_rev, "add", snap);
        insert_file_version_locked(options_.branch, new_rev, snap, utc);
        advance_branch_head_locked(options_.branch, new_rev, false);
        insert_event_locked(seq, utc, options_.branch, new_rev, "create", node->id, open_id,
                            node->utf8_path, "", 0, 0, 0, "", version_string(1),
                            "", node->content_sha256, "SUCCESS", actor, "backend_exact",
                            std::nullopt);
        trigger_fault(FaultPoint::before_commit, "create");
        tx.commit();
    }

    expected_head_revision_ = new_rev;
    files_.emplace(node->wide_path, node);
    next_handle_ = open_id + 1;
    handles_.emplace(open_id, OpenHandle{node, writable && !directory, actor});
    trigger_fault(FaultPoint::after_commit_before_reply, "create");
    return {Status::ok, node->id, open_id};
}

std::optional<WorkspaceBackend::FileInfo> SqliteWorkspace::lookup(std::wstring_view path) {
    std::lock_guard lock(mutex_);
    if (!core::validate_relative_wide_path(path, true)) return std::nullopt;
    const auto it = files_.find(path);
    if (it == files_.end()) return std::nullopt;
    return to_file_info(*it->second);
}

WorkspaceBackend::FileInfo SqliteWorkspace::info(OpenId open) {
    std::lock_guard lock(mutex_);
    return to_file_info(*handles_.at(open).node);
}

WorkspaceBackend::FileInfo SqliteWorkspace::set_basic_info(OpenId open,
                                                           std::uint32_t attributes,
                                                           const Times& times) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) throw std::runtime_error("read-only workspace");
    const auto& handle = handles_.at(open);
    auto& node = *handle.node;
    std::uint32_t new_attr = node.attributes;
    if (attributes != core::attr::kInvalid) {
        new_attr = core::normalize_attributes(attributes, node.directory);
    }
    Times new_times = node.times;
    apply_time(new_times.created, times.created);
    apply_time(new_times.accessed, times.accessed);
    apply_time(new_times.written, times.written);
    apply_time(new_times.changed, times.changed);

    const bool changed =
        new_attr != node.attributes || new_times.created != node.times.created ||
        new_times.accessed != node.times.accessed || new_times.written != node.times.written ||
        new_times.changed != node.times.changed;

    if (!node.unlinked && changed) {
        FileSnapshotEntry next_entry = to_snapshot_entry(node);
        next_entry.attributes = new_attr;
        next_entry.times = new_times;
        const auto utc = core::current_utc_ns();
        std::uint64_t new_rev = 0;
        {
            TxGuard tx(db_);
            const auto cur_head = branch_head_locked(options_.branch);
            assert_expected_head_locked(cur_head);
            const auto seq = next_sequence_locked();
            new_rev = insert_revision_locked(cur_head, options_.branch, "set_basic_info", seq, utc,
                                             handle.opener, "metadata " + node.utf8_path,
                                             std::nullopt);
            upsert_branch_entry_locked(options_.branch, next_entry);
            insert_revision_change_locked(new_rev, "modify", next_entry);
            advance_branch_head_locked(options_.branch, new_rev, false);
            tx.commit();
        }
        expected_head_revision_ = new_rev;
    }
    node.attributes = new_attr;
    node.times = new_times;
    return to_file_info(node);
}

std::vector<std::pair<std::wstring, WorkspaceBackend::FileInfo>> SqliteWorkspace::directory(
    OpenId open, const wchar_t* marker) {
    std::lock_guard lock(mutex_);
    auto prefix = handles_.at(open).node->wide_path;
    if (!prefix.empty()) prefix += L'\\';
    std::vector<std::pair<std::wstring, FileInfo>> entries;
    const auto start = marker ? files_.upper_bound(prefix + marker) : files_.lower_bound(prefix);
    const core::WidePathLess less;
    for (auto it = start; it != files_.end(); ++it) {
        const auto& [name, node] = *it;
        const auto dir_prefix = std::wstring_view(name).substr(0, prefix.size());
        if (less(prefix, dir_prefix) || less(dir_prefix, prefix)) break;
        const auto child = std::wstring_view(name).substr(prefix.size());
        if (!child.empty() && child.find(L'\\') == std::wstring_view::npos) {
            entries.emplace_back(std::wstring(child), to_file_info(*node));
        }
    }
    return entries;
}

std::optional<std::pair<std::wstring, WorkspaceBackend::FileInfo>> SqliteWorkspace::directory_entry(
    OpenId open, std::wstring_view name) {
    std::lock_guard lock(mutex_);
    auto path = handles_.at(open).node->wide_path;
    if (!path.empty()) path += L'\\';
    const auto parent_len = path.size();
    path += name;
    const auto it = files_.find(path);
    if (it == files_.end()) return std::nullopt;
    return std::pair{it->first.substr(parent_len), to_file_info(*it->second)};
}

ReadResult SqliteWorkspace::read(OpenId open, std::uint64_t offset, std::uint64_t length,
                                 const Actor& actor) {
    std::lock_guard lock(mutex_);
    const auto it = handles_.find(open);
    if (it == handles_.end()) return {Status::invalid_open, {}, {}, {}};
    const auto& node = *it->second.node;
    if (node.directory) return {Status::access_denied, {}, {}, {}};

    const auto start = (std::min)(offset, static_cast<std::uint64_t>(node.size));
    const auto count = (std::min)(length, static_cast<std::uint64_t>(node.size) - start);
    if (count == 0) {
        return {Status::ok, {}, {}, {}};
    }

    const auto blob = load_content_object_locked(node.content_sha256);
    if (!blob || blob->size() < start + count) {
        return {Status::io_error, {}, {}, {}};
    }
    Bytes out(blob->begin() + static_cast<std::ptrdiff_t>(start),
              blob->begin() + static_cast<std::ptrdiff_t>(start + count));

    const auto ver = version_string(node.file_revision);
    if (options_.read_only) {
        return {Status::ok, std::move(out), ver, std::nullopt};
    }

    auto eff_actor = merge_actor(actor, it->second.opener);
    const auto utc = core::current_utc_ns();
    std::string task_id;
    // Resolve per-process-instance (pid, created_filetime) task binding FIRST so concurrent tasks
    // inside the same session never overwrite each other's ReadSet task_id.
    bool matched_proc_task = false;
    if (eff_actor.pid) {
        const std::string pkey = std::to_string(*eff_actor.pid) + ":" +
                                 std::to_string(eff_actor.process_created_filetime.value_or(0));
        if (const auto pit = process_tasks_.find(pkey); pit != process_tasks_.end()) {
            if (eff_actor.session.empty()) eff_actor.session = pit->second.first;
            task_id = pit->second.second;
            matched_proc_task = true;
        }
    }
    if (!matched_proc_task && !eff_actor.session.empty()) {
        if (const auto tit = session_tasks_.find(eff_actor.session); tit != session_tasks_.end()) {
            task_id = tit->second;
        }
    }

    std::uint64_t seq = 0;
    {
        TxGuard tx(db_);
        seq = next_sequence_locked();
        const auto event_id = insert_event_locked(
            seq, utc, options_.branch, std::nullopt, "read", node.id, open,
            node.utf8_path, "", 0, start, count, ver, ver,
            node.content_sha256, node.content_sha256, "SUCCESS", eff_actor,
            options_.default_read_observation_level, std::nullopt);
        insert_readset_locked(eff_actor.session, task_id, event_id, seq, options_.branch,
                              node.id, node.utf8_path, ver, node.content_sha256,
                              start, count, node.size, options_.default_read_observation_level,
                              eff_actor, utc);
        tx.commit();
    }
    return {Status::ok, std::move(out), ver, seq};
}

WriteResult SqliteWorkspace::write(OpenId open, std::uint64_t offset, const Bytes& bytes,
                                   const Actor& actor) {
    return write_file(open, offset, bytes, false, false, nullptr, actor);
}

WriteResult SqliteWorkspace::write_file(OpenId open, std::uint64_t offset, const Bytes& bytes,
                                        bool append, bool constrained, std::uint64_t* written_at,
                                        const Actor& actor) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) return {Status::access_denied, 0, {}, {}, {}};
    const auto it = handles_.find(open);
    if (it == handles_.end()) return {Status::invalid_open, 0, {}, {}, {}};
    if (!it->second.writable || it->second.node->directory) {
        return {Status::access_denied, 0, {}, {}, {}};
    }
    auto& node = *it->second.node;
    if (append) offset = node.size;
    auto count = bytes.size();
    if (constrained) {
        if (offset >= node.size) return {Status::ok, 0, {}, {}, {}};
        count = (std::min)(count, node.size - static_cast<std::size_t>(offset));
    }
    if (count == 0) return {Status::ok, 0, {}, {}, {}};
    if (offset > options_.max_file_size || count > options_.max_file_size - offset) {
        return {Status::io_error, 0, {}, {}, {}};
    }
    const auto new_size = (std::max)(node.size, static_cast<std::size_t>(offset) + count);
    const auto new_alloc = (std::max)(node.allocation, allocation_size(new_size));
    const auto growth = new_alloc - node.allocation;
    if (growth > 0 && (allocated_ > options_.capacity || growth > options_.capacity - allocated_)) {
        return {Status::io_error, 0, {}, {}, {}};
    }

    Bytes content;
    if (offset == 0 && count >= node.size) {
        content.assign(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(count));
    } else {
        const auto existing = load_content_object_locked(node.content_sha256);
        if (!existing) return {Status::io_error, 0, {}, {}, {}};
        content = *existing;
        if (content.size() < new_size) content.resize(new_size, 0);
        std::copy_n(bytes.begin(), count, content.begin() + static_cast<std::ptrdiff_t>(offset));
    }

    const auto new_sha = Sha256::hash_hex(content);
    const auto old_ver = version_string(node.file_revision);
    const auto new_file_rev = node.file_revision + 1;
    const auto new_ver = version_string(new_file_rev);
    const auto now_ft = core::current_filetime();
    const auto utc = core::current_utc_ns();
    const auto eff_actor = merge_actor(actor, it->second.opener);

    FileSnapshotEntry next_entry = to_snapshot_entry(node);
    next_entry.file_revision = new_file_rev;
    next_entry.version = new_ver;
    next_entry.content_sha256 = new_sha;
    next_entry.size = content.size();
    next_entry.allocated = new_alloc;
    next_entry.times.written = now_ft;
    next_entry.times.changed = now_ft;

    std::uint64_t seq = 0;
    std::optional<std::uint64_t> new_rev;
    {
        TxGuard tx(db_);
        ensure_content_object_locked(new_sha, content, utc);
        seq = next_sequence_locked();
        if (!node.unlinked) {
            const auto cur_head = branch_head_locked(options_.branch);
            assert_expected_head_locked(cur_head);
            new_rev = insert_revision_locked(cur_head, options_.branch, "write", seq, utc,
                                             eff_actor, "write " + node.utf8_path, std::nullopt);
            upsert_branch_entry_locked(options_.branch, next_entry);
            insert_revision_change_locked(*new_rev, "modify", next_entry);
            insert_file_version_locked(options_.branch, *new_rev, next_entry, utc);
            advance_branch_head_locked(options_.branch, *new_rev, false);
        } else {
            // Detached open handle still records its version in file_versions (fixes P1-6).
            insert_file_version_locked(options_.branch, std::nullopt, next_entry, utc);
        }
        insert_event_locked(seq, utc, options_.branch, new_rev, "write", node.id, open,
                            node.utf8_path, "", 0, offset, count, old_ver, new_ver,
                            node.content_sha256, new_sha, "SUCCESS", eff_actor,
                            "backend_exact", std::nullopt);
        trigger_fault(FaultPoint::before_commit, "write");
        tx.commit();
    }

    if (new_rev) expected_head_revision_ = *new_rev;
    allocated_ += growth;
    node.content_sha256 = new_sha;
    node.size = content.size();
    node.allocation = new_alloc;
    node.file_revision = new_file_rev;
    node.times.written = now_ft;
    node.times.changed = now_ft;
    if (written_at) *written_at = offset;

    trigger_fault(FaultPoint::after_commit_before_reply, "write");
    return {Status::ok, count, old_ver, new_ver, seq};
}

WriteResult SqliteWorkspace::atomic_write_path(const std::string& raw_path,
                                               std::uint64_t offset,
                                               const Bytes& bytes,
                                               bool append,
                                               bool truncate_first,
                                               bool create_parents,
                                               bool flush_after,
                                               const Actor& actor,
                                               FileId* out_file_id,
                                               std::uint64_t* out_written_at,
                                               bool* out_committed,
                                               bool* out_wal_checkpointed) {
    if (out_committed) *out_committed = false;
    if (out_wal_checkpointed) *out_wal_checkpointed = false;
    std::lock_guard lock(mutex_);
    if (options_.read_only) return {Status::access_denied, 0, {}, {}, {}};

    const auto rel = core::normalize_utf8_relpath(raw_path);
    const auto wide = core::utf8_to_wide(rel);
    if (!wide || !core::validate_relative_wide_path(*wide, false)) {
        return {Status::access_denied, 0, {}, {}, {}};
    }

    // Pre-validate parent directories BEFORE mutating anything (fixes P0-4).
    std::vector<std::wstring> missing_dirs;
    {
        std::size_t pos = 0;
        while (true) {
            const auto sep = wide->find(L'\\', pos);
            if (sep == std::wstring::npos) break;
            const auto dir = wide->substr(0, sep);
            const auto dit = files_.find(dir);
            if (dit == files_.end()) {
                if (!create_parents) return {Status::not_found, 0, {}, {}, {}};
                missing_dirs.push_back(dir);
            } else if (!dit->second->directory || dit->second->directory_delete_pending) {
                return {Status::not_found, 0, {}, {}, {}};
            }
            pos = sep + 1;
        }
    }

    const auto existing_it = files_.find(*wide);
    const bool creating = (existing_it == files_.end());
    if (!creating && existing_it->second->directory) {
        return {Status::access_denied, 0, {}, {}, {}};
    }

    const std::size_t base_size = (creating || truncate_first) ? 0 : existing_it->second->size;
    const std::size_t base_alloc = creating ? 0 : existing_it->second->allocation;
    const std::uint64_t eff_offset = append ? static_cast<std::uint64_t>(base_size) : offset;
    const std::size_t count = bytes.size();
    if (eff_offset > options_.max_file_size || count > options_.max_file_size - eff_offset) {
        return {Status::io_error, 0, {}, {}, {}};
    }

    // Existing file with empty payload and no --truncate is a pure no-op (never bumps version!).
    if (!creating && count == 0 && !truncate_first) {
        const auto cur_ver = version_string(existing_it->second->file_revision);
        if (out_file_id) *out_file_id = existing_it->second->id;
        if (out_written_at) *out_written_at = eff_offset;
        if (flush_after) {
            const bool wal_ok = checkpoint_wal_full_locked();
            if (out_wal_checkpointed) *out_wal_checkpointed = wal_ok;
        }
        return {Status::ok, 0, cur_ver, cur_ver, std::nullopt};
    }

    // Zero-byte write NEVER extends EOF (matches POSIX/Win32/WorkspaceBackend::write_file).
    const std::size_t new_size =
        (count == 0)
            ? 0
            : (std::max)(base_size, static_cast<std::size_t>(eff_offset) + count);
    const std::size_t new_alloc = truncate_first
                                      ? allocation_size(new_size)
                                      : (std::max)(base_alloc, allocation_size(new_size));
    if (new_alloc > base_alloc) {
        const std::size_t growth = new_alloc - base_alloc;
        if (allocated_ > options_.capacity || growth > options_.capacity - allocated_) {
            return {Status::io_error, 0, {}, {}, {}};
        }
    }

    Bytes content;
    if (creating || truncate_first || (eff_offset == 0 && count >= base_size)) {
        content.resize(new_size, 0);
        if (count > 0) {
            std::copy_n(bytes.begin(), count, content.begin() + static_cast<std::ptrdiff_t>(eff_offset));
        }
    } else {
        const auto existing_bytes = load_content_object_locked(existing_it->second->content_sha256);
        if (!existing_bytes) return {Status::io_error, 0, {}, {}, {}};
        content = *existing_bytes;
        if (content.size() < new_size) content.resize(new_size, 0);
        if (count > 0) {
            std::copy_n(bytes.begin(), count, content.begin() + static_cast<std::ptrdiff_t>(eff_offset));
        }
    }

    const auto new_sha = Sha256::hash_hex(content);
    const auto utc = core::current_utc_ns();
    const auto now_ft = core::current_filetime();
    const auto times = initial_times();

    std::vector<std::shared_ptr<LiveNode>> new_dir_nodes;
    std::shared_ptr<LiveNode> target_node;
    std::string before_ver;
    std::string after_ver;
    std::string before_sha;
    std::uint64_t seq = 0;
    std::uint64_t new_rev = 0;
    FileId target_id = 0;

    {
        TxGuard tx(db_);
        const auto cur_head = branch_head_locked(options_.branch);
        assert_expected_head_locked(cur_head);
        ensure_content_object_locked(new_sha, content, utc);
        seq = next_sequence_locked();

        new_rev = insert_revision_locked(cur_head, options_.branch, "write", seq, utc, actor,
                                         "atomic_write " + rel, std::nullopt);

        for (const auto& dwide : missing_dirs) {
            auto dnode = std::make_shared<LiveNode>();
            dnode->id = allocate_file_id_locked();
            dnode->directory = true;
            dnode->file_revision = 1;
            dnode->attributes = core::attr::kDirectory;
            dnode->times = times;
            dnode->wide_path = dwide;
            dnode->utf8_path = core::wide_to_utf8(dwide);
            const auto dsnap = to_snapshot_entry(*dnode);
            upsert_branch_entry_locked(options_.branch, dsnap);
            insert_revision_change_locked(new_rev, "add", dsnap);
            insert_file_version_locked(options_.branch, new_rev, dsnap, utc);
            new_dir_nodes.push_back(std::move(dnode));
        }

        if (creating) {
            target_node = std::make_shared<LiveNode>();
            target_node->id = allocate_file_id_locked();
            target_node->directory = false;
            target_node->file_revision = (count > 0) ? 2 : 1;
            target_node->content_sha256 = new_sha;
            target_node->size = content.size();
            target_node->allocation = new_alloc;
            target_node->attributes = core::attr::kNormal;
            target_node->times = times;
            target_node->wide_path = *wide;
            target_node->utf8_path = rel;
            target_id = target_node->id;
            before_ver = version_string(1);
            after_ver = version_string(target_node->file_revision);
            before_sha = empty_sha256_;

            const auto snap = to_snapshot_entry(*target_node);
            if (target_node->file_revision == 1) {
                insert_file_version_locked(options_.branch, new_rev, snap, utc);
            } else {
                FileSnapshotEntry v1 = snap;
                v1.file_revision = 1;
                v1.version = "v1";
                v1.content_sha256 = empty_sha256_;
                v1.size = 0;
                v1.allocated = 0;
                insert_file_version_locked(options_.branch, new_rev, v1, utc);
                insert_file_version_locked(options_.branch, new_rev, snap, utc);
            }
            upsert_branch_entry_locked(options_.branch, snap);
            insert_revision_change_locked(new_rev, "add", snap);
        } else {
            target_node = existing_it->second;
            target_id = target_node->id;
            before_ver = version_string(target_node->file_revision);
            before_sha = target_node->content_sha256;
            const auto next_frev = target_node->file_revision + 1;
            after_ver = version_string(next_frev);

            FileSnapshotEntry snap = to_snapshot_entry(*target_node);
            snap.file_revision = next_frev;
            snap.version = after_ver;
            snap.content_sha256 = new_sha;
            snap.size = content.size();
            snap.allocated = new_alloc;
            snap.times.written = now_ft;
            snap.times.changed = now_ft;
            upsert_branch_entry_locked(options_.branch, snap);
            insert_revision_change_locked(new_rev, "modify", snap);
            insert_file_version_locked(options_.branch, new_rev, snap, utc);
        }

        advance_branch_head_locked(options_.branch, new_rev, false);
        insert_event_locked(seq, utc, options_.branch, new_rev, "write", target_id, 0,
                            rel, "", 0, eff_offset, count, before_ver, after_ver,
                            before_sha, new_sha, "SUCCESS", actor, "backend_exact", std::nullopt);
        trigger_fault(FaultPoint::before_commit, "write");
        tx.commit();
    }

    if (out_committed) *out_committed = true;
    expected_head_revision_ = new_rev;
    for (auto& dnode : new_dir_nodes) {
        files_.emplace(dnode->wide_path, std::move(dnode));
    }
    if (creating) {
        allocated_ += new_alloc;
        files_.emplace(target_node->wide_path, target_node);
    } else {
        allocated_ = allocated_ - base_alloc + new_alloc;
        target_node->content_sha256 = new_sha;
        target_node->size = content.size();
        target_node->allocation = new_alloc;
        target_node->file_revision += 1;
        target_node->times.written = now_ft;
        target_node->times.changed = now_ft;
    }

    if (out_file_id) *out_file_id = target_id;
    if (out_written_at) *out_written_at = eff_offset;

    trigger_fault(FaultPoint::after_commit_before_reply, "write");
    if (flush_after) {
        const bool wal_ok = checkpoint_wal_full_locked();
        if (out_wal_checkpointed) *out_wal_checkpointed = wal_ok;
        if (wal_ok) {
            trigger_fault(FaultPoint::after_durable_confirm, "write_flush");
        }
    }
    return {Status::ok, count, before_ver, after_ver, seq};
}

WriteResult SqliteWorkspace::truncate(OpenId open) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) return {Status::access_denied, 0, {}, {}, {}};
    const auto it = handles_.find(open);
    if (it == handles_.end()) return {Status::invalid_open, 0, {}, {}, {}};
    if (!it->second.writable || it->second.node->directory) {
        return {Status::access_denied, 0, {}, {}, {}};
    }
    auto& node = *it->second.node;
    const auto old_ver = version_string(node.file_revision);
    const auto new_file_rev = node.file_revision + 1;
    const auto new_ver = version_string(new_file_rev);
    const auto now_ft = core::current_filetime();
    const auto utc = core::current_utc_ns();
    const auto& eff_actor = it->second.opener;

    FileSnapshotEntry next_entry = to_snapshot_entry(node);
    next_entry.file_revision = new_file_rev;
    next_entry.version = new_ver;
    next_entry.content_sha256 = empty_sha256_;
    next_entry.size = 0;
    next_entry.allocated = 0;
    next_entry.times.written = now_ft;
    next_entry.times.changed = now_ft;

    std::uint64_t seq = 0;
    std::optional<std::uint64_t> new_rev;
    {
        TxGuard tx(db_);
        seq = next_sequence_locked();
        if (!node.unlinked) {
            const auto cur_head = branch_head_locked(options_.branch);
            assert_expected_head_locked(cur_head);
            new_rev = insert_revision_locked(cur_head, options_.branch, "truncate", seq, utc,
                                             eff_actor, "truncate " + node.utf8_path, std::nullopt);
            upsert_branch_entry_locked(options_.branch, next_entry);
            insert_revision_change_locked(*new_rev, "modify", next_entry);
            insert_file_version_locked(options_.branch, *new_rev, next_entry, utc);
            advance_branch_head_locked(options_.branch, *new_rev, false);
        } else {
            insert_file_version_locked(options_.branch, std::nullopt, next_entry, utc);
        }
        insert_event_locked(seq, utc, options_.branch, new_rev, "truncate", node.id, open,
                            node.utf8_path, "", 0, 0, 0, old_ver, new_ver,
                            node.content_sha256, empty_sha256_, "SUCCESS", eff_actor,
                            "backend_exact", std::nullopt);
        trigger_fault(FaultPoint::before_commit, "truncate");
        tx.commit();
    }

    if (new_rev) expected_head_revision_ = *new_rev;
    allocated_ -= (std::min)(allocated_, node.allocation);
    node.allocation = 0;
    node.size = 0;
    node.content_sha256 = empty_sha256_;
    node.file_revision = new_file_rev;
    node.times.written = now_ft;
    node.times.changed = now_ft;

    trigger_fault(FaultPoint::after_commit_before_reply, "truncate");
    return {Status::ok, 0, old_ver, new_ver, seq};
}

WriteResult SqliteWorkspace::resize(OpenId open, std::uint64_t size, bool allocation_only) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) return {Status::access_denied, 0, {}, {}, {}};
    const auto it = handles_.find(open);
    if (it == handles_.end()) return {Status::invalid_open, 0, {}, {}, {}};
    if (!it->second.writable || it->second.node->directory) {
        return {Status::access_denied, 0, {}, {}, {}};
    }
    if (size > options_.max_file_size) return {Status::io_error, 0, {}, {}, {}};

    auto& node = *it->second.node;
    const auto new_alloc = allocation_size(static_cast<std::size_t>(size));
    const auto new_len = allocation_only ? (std::min)(node.size, new_alloc)
                                         : static_cast<std::size_t>(size);
    if (new_alloc > node.allocation) {
        const auto growth = new_alloc - node.allocation;
        if (allocated_ > options_.capacity || growth > options_.capacity - allocated_) {
            return {Status::io_error, 0, {}, {}, {}};
        }
    }

    const bool changed = new_len != node.size;
    if (!changed) {
        if (!node.unlinked && new_alloc != node.allocation) {
            FileSnapshotEntry next_entry = to_snapshot_entry(node);
            next_entry.allocated = new_alloc;
            const auto utc = core::current_utc_ns();
            std::uint64_t new_rev = 0;
            {
                TxGuard tx(db_);
                const auto cur_head = branch_head_locked(options_.branch);
                assert_expected_head_locked(cur_head);
                const auto seq = next_sequence_locked();
                new_rev = insert_revision_locked(cur_head, options_.branch, "set_allocation", seq,
                                                 utc, it->second.opener,
                                                 "allocation " + node.utf8_path, std::nullopt);
                upsert_branch_entry_locked(options_.branch, next_entry);
                insert_revision_change_locked(new_rev, "modify", next_entry);
                advance_branch_head_locked(options_.branch, new_rev, false);
                tx.commit();
            }
            expected_head_revision_ = new_rev;
        }
        allocated_ = allocated_ - node.allocation + new_alloc;
        node.allocation = new_alloc;
        return {Status::ok, 0, {}, {}, {}};
    }

    const auto existing = load_content_object_locked(node.content_sha256);
    if (!existing) return {Status::io_error, 0, {}, {}, {}};
    Bytes content = *existing;
    content.resize(new_len, 0);
    const auto new_sha = Sha256::hash_hex(content);
    const auto old_ver = version_string(node.file_revision);
    const auto new_file_rev = node.file_revision + 1;
    const auto new_ver = version_string(new_file_rev);
    const auto now_ft = core::current_filetime();
    const auto utc = core::current_utc_ns();
    const auto& eff_actor = it->second.opener;

    FileSnapshotEntry next_entry = to_snapshot_entry(node);
    next_entry.file_revision = new_file_rev;
    next_entry.version = new_ver;
    next_entry.content_sha256 = new_sha;
    next_entry.size = new_len;
    next_entry.allocated = new_alloc;
    next_entry.times.written = now_ft;
    next_entry.times.changed = now_ft;

    std::uint64_t seq = 0;
    std::optional<std::uint64_t> new_rev;
    {
        TxGuard tx(db_);
        ensure_content_object_locked(new_sha, content, utc);
        seq = next_sequence_locked();
        if (!node.unlinked) {
            const auto cur_head = branch_head_locked(options_.branch);
            assert_expected_head_locked(cur_head);
            new_rev = insert_revision_locked(cur_head, options_.branch, "resize", seq, utc,
                                             eff_actor, "resize " + node.utf8_path, std::nullopt);
            upsert_branch_entry_locked(options_.branch, next_entry);
            insert_revision_change_locked(*new_rev, "modify", next_entry);
            insert_file_version_locked(options_.branch, *new_rev, next_entry, utc);
            advance_branch_head_locked(options_.branch, *new_rev, false);
        } else {
            insert_file_version_locked(options_.branch, std::nullopt, next_entry, utc);
        }
        insert_event_locked(seq, utc, options_.branch, new_rev, "resize", node.id, open,
                            node.utf8_path, "", 0, size, 0, old_ver, new_ver,
                            node.content_sha256, new_sha, "SUCCESS", eff_actor,
                            "backend_exact", std::nullopt);
        trigger_fault(FaultPoint::before_commit, "resize");
        tx.commit();
    }

    if (new_rev) expected_head_revision_ = *new_rev;
    allocated_ = allocated_ - node.allocation + new_alloc;
    node.allocation = new_alloc;
    node.size = new_len;
    node.content_sha256 = new_sha;
    node.file_revision = new_file_rev;
    node.times.written = now_ft;
    node.times.changed = now_ft;

    trigger_fault(FaultPoint::after_commit_before_reply, "resize");
    return {Status::ok, 0, old_ver, new_ver, seq};
}

WorkspaceBackend::NamespaceResult SqliteWorkspace::rename_directory_locked(
    FileMap::iterator source, std::wstring target, std::size_t max_path_length,
    OpenId open, const Actor& actor) {
    const auto& old_path = source->first;
    if (old_path.empty() || source->second->directory_delete_pending) {
        return {Status::access_denied};
    }
    const std::size_t limit = (std::min)(max_path_length, core::kMaxRelativePathLength);
    if (!core::validate_relative_wide_path(target, false, limit)) {
        return {Status::access_denied};
    }
    const auto prefix = old_path + L'\\';
    if (core::wide_has_prefix(target, prefix)) return {Status::access_denied};
    if (!parent_exists_locked(target)) return {Status::not_found};
    const auto existing = files_.find(target);
    if (existing != files_.end() && existing != source) return {Status::conflict};

    struct MoveItem {
        FileMap::iterator it;
        std::wstring old_wide;
        std::wstring new_wide;
        std::string old_utf8;
        std::string new_utf8;
    };
    const auto target_utf8 = core::wide_to_utf8_checked(target);
    if (!target_utf8) return {Status::access_denied};

    std::vector<MoveItem> moves;
    moves.push_back({source, old_path, target, source->second->utf8_path, *target_utf8});
    for (auto it = files_.lower_bound(prefix);
         it != files_.end() && core::wide_has_prefix(it->first, prefix); ++it) {
        auto dest = target + it->first.substr(old_path.size());
        if (!core::validate_relative_wide_path(dest, false, limit)) return {Status::access_denied};
        const auto dest_utf8 = core::wide_to_utf8_checked(dest);
        if (!dest_utf8) return {Status::access_denied};
        moves.push_back({it, it->first, dest, it->second->utf8_path, *dest_utf8});
    }

    const auto utc = core::current_utc_ns();
    const auto rev_num = source->second->file_revision;
    std::uint64_t seq = 0;
    std::uint64_t new_rev = 0;
    {
        TxGuard tx(db_);
        const auto cur_head = branch_head_locked(options_.branch);
        assert_expected_head_locked(cur_head);
        seq = next_sequence_locked();
        new_rev = insert_revision_locked(
            cur_head, options_.branch, "rename", seq, utc, actor,
            "rename dir " + moves.front().old_utf8 + " -> " + moves.front().new_utf8, std::nullopt);

        for (const auto& m : moves) {
            auto old_entry = to_snapshot_entry(*m.it->second);
            delete_branch_entry_locked(options_.branch, core::make_path_key_utf8(m.old_utf8));
            insert_revision_change_locked(new_rev, "rename_from", old_entry);
        }
        for (const auto& m : moves) {
            auto new_entry = to_snapshot_entry(*m.it->second);
            new_entry.path = m.new_utf8;
            upsert_branch_entry_locked(options_.branch, new_entry);
            insert_revision_change_locked(new_rev, "rename_to", new_entry);
        }
        advance_branch_head_locked(options_.branch, new_rev, false);
        insert_event_locked(seq, utc, options_.branch, new_rev, "rename", source->second->id, open,
                            moves.front().old_utf8, moves.front().new_utf8, 0, 0, 0,
                            version_string(rev_num), version_string(rev_num),
                            "", "", "SUCCESS", actor, "backend_exact", std::nullopt);
        trigger_fault(FaultPoint::before_commit, "rename");
        tx.commit();
    }

    expected_head_revision_ = new_rev;
    for (auto& m : moves) {
        auto extracted = files_.extract(m.it);
        extracted.key() = m.new_wide;
        extracted.mapped()->wide_path = m.new_wide;
        extracted.mapped()->utf8_path = m.new_utf8;
        files_.insert(std::move(extracted));
    }
    trigger_fault(FaultPoint::after_commit_before_reply, "rename");
    return {Status::ok, rev_num, seq, 0};
}

WorkspaceBackend::NamespaceResult SqliteWorkspace::rename(OpenId open,
                                                          std::wstring_view old_name,
                                                          std::wstring new_name,
                                                          bool replace,
                                                          std::size_t max_path_length) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) return {Status::access_denied};
    const auto hit = handles_.find(open);
    if (hit == handles_.end()) return {Status::invalid_open};
    const auto source = files_.find(old_name);
    if (source == files_.end() || source->second != hit->second.node) {
        return {Status::not_found};
    }
    if (source->second->directory) {
        return rename_directory_locked(source, std::move(new_name), max_path_length,
                                       open, hit->second.opener);
    }
    const std::size_t limit = (std::min)(max_path_length, core::kMaxRelativePathLength);
    if (!core::validate_relative_wide_path(new_name, false, limit)) {
        return {Status::access_denied};
    }
    if (!parent_exists_locked(new_name)) return {Status::not_found};
    const auto new_utf8_opt = core::wide_to_utf8_checked(new_name);
    if (!new_utf8_opt) return {Status::access_denied};

    const auto target = files_.find(new_name);
    FileId replaced = 0;
    std::shared_ptr<LiveNode> replaced_node;
    if (target != files_.end() && target != source) {
        if (!replace) return {Status::conflict};
        if (target->second->directory) return {Status::access_denied};
        replaced = target->second->id;
        replaced_node = target->second;
    }

    const auto old_utf8 = source->second->utf8_path;
    const auto& new_utf8 = *new_utf8_opt;
    const auto utc = core::current_utc_ns();
    const auto rev_num = source->second->file_revision;
    const auto& actor = hit->second.opener;
    std::uint64_t seq = 0;
    std::uint64_t new_rev = 0;

    {
        TxGuard tx(db_);
        const auto cur_head = branch_head_locked(options_.branch);
        assert_expected_head_locked(cur_head);
        seq = next_sequence_locked();
        new_rev = insert_revision_locked(
            cur_head, options_.branch, "rename", seq, utc, actor,
            "rename " + old_utf8 + " -> " + new_utf8, std::nullopt);

        if (replaced_node) {
            auto rep_entry = to_snapshot_entry(*replaced_node);
            delete_branch_entry_locked(options_.branch, core::make_path_key_utf8(rep_entry.path));
            insert_revision_change_locked(new_rev, "delete", rep_entry);
        }
        auto old_entry = to_snapshot_entry(*source->second);
        delete_branch_entry_locked(options_.branch, core::make_path_key_utf8(old_utf8));
        insert_revision_change_locked(new_rev, "rename_from", old_entry);

        auto new_entry = old_entry;
        new_entry.path = new_utf8;
        upsert_branch_entry_locked(options_.branch, new_entry);
        insert_revision_change_locked(new_rev, "rename_to", new_entry);

        advance_branch_head_locked(options_.branch, new_rev, false);
        insert_event_locked(seq, utc, options_.branch, new_rev, "rename", source->second->id, open,
                            old_utf8, new_utf8, replaced, 0, 0,
                            version_string(rev_num), version_string(rev_num),
                            source->second->content_sha256, source->second->content_sha256,
                            "SUCCESS", actor, "backend_exact", std::nullopt);
        trigger_fault(FaultPoint::before_commit, "rename");
        tx.commit();
    }

    expected_head_revision_ = new_rev;
    if (replaced_node) {
        replaced_node->unlinked = true;
        files_.erase(target);
        if (replaced_node.use_count() == 1) {
            allocated_ -= (std::min)(allocated_, replaced_node->allocation);
        }
    }
    auto entry = files_.extract(source);
    entry.key() = new_name;
    entry.mapped()->wide_path = std::move(new_name);
    entry.mapped()->utf8_path = new_utf8;
    files_.insert(std::move(entry));

    trigger_fault(FaultPoint::after_commit_before_reply, "rename");
    return {Status::ok, rev_num, seq, replaced};
}

Status SqliteWorkspace::set_directory_delete(OpenId open, std::wstring_view name, bool enabled) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) return Status::access_denied;
    const auto hit = handles_.find(open);
    if (hit == handles_.end()) return Status::invalid_open;
    auto& node = *hit->second.node;
    if (!node.directory || name.empty()) return Status::access_denied;
    if (enabled && has_children_locked(name)) return Status::conflict;
    node.directory_delete_pending = enabled;
    return Status::ok;
}

WorkspaceBackend::NamespaceResult SqliteWorkspace::unlink(OpenId open, std::wstring_view name) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) return {Status::access_denied};
    const auto hit = handles_.find(open);
    if (hit == handles_.end()) return {Status::invalid_open};
    const auto entry = files_.find(name);
    if (entry == files_.end() || entry->second != hit->second.node) {
        return {Status::not_found};
    }
    if (entry->second->directory && (name.empty() || has_children_locked(name))) {
        return {Status::access_denied};
    }

    auto node = entry->second;
    const auto utc = core::current_utc_ns();
    const auto& actor = hit->second.opener;
    std::uint64_t seq = 0;
    std::uint64_t new_rev = 0;

    {
        TxGuard tx(db_);
        const auto cur_head = branch_head_locked(options_.branch);
        assert_expected_head_locked(cur_head);
        seq = next_sequence_locked();
        new_rev = insert_revision_locked(cur_head, options_.branch, "delete", seq, utc,
                                         actor, "delete " + node->utf8_path, std::nullopt);
        auto snap = to_snapshot_entry(*node);
        delete_branch_entry_locked(options_.branch, core::make_path_key_utf8(node->utf8_path));
        insert_revision_change_locked(new_rev, "delete", snap);
        advance_branch_head_locked(options_.branch, new_rev, false);
        insert_event_locked(seq, utc, options_.branch, new_rev, "delete", node->id, open,
                            node->utf8_path, "", 0, 0, 0,
                            version_string(node->file_revision), version_string(node->file_revision),
                            node->content_sha256, "", "SUCCESS", actor, "backend_exact",
                            std::nullopt);
        // Atomically clear BOTH disposition and delete-on-close intents for this FileId inside
        // the exact delete transaction so completed deletes never trigger false remount faults!
        {
            StmtGuard clr(prepare_stmt(
                db_, "DELETE FROM pending_operations WHERE branch = ? AND op_id IN (?, ?);"));
            bind_text(clr.stmt, 1, options_.branch);
            bind_text(clr.stmt, 2, "delete-disposition-" + std::to_string(node->id));
            bind_text(clr.stmt, 3, "delete-on-close-" + std::to_string(node->id));
            step_done(db_, clr.stmt);
        }
        trigger_fault(FaultPoint::before_commit, "delete");
        tx.commit();
    }

    expected_head_revision_ = new_rev;
    node->unlinked = true;
    files_.erase(entry);
    trigger_fault(FaultPoint::after_commit_before_reply, "delete");
    return {Status::ok, node->file_revision, seq, 0};
}

Status SqliteWorkspace::close(OpenId open) {
    std::lock_guard lock(mutex_);
    const auto it = handles_.find(open);
    if (it == handles_.end()) return Status::invalid_open;
    auto node = it->second.node;
    handles_.erase(it);
    if (node->unlinked && node.use_count() == 1) {
        allocated_ -= (std::min)(allocated_, node->allocation);
    }
    return Status::ok;
}

Status SqliteWorkspace::flush(OpenId open) {
    std::lock_guard lock(mutex_);
    if (open != 0 && !handles_.contains(open)) return Status::invalid_open;
    if (options_.read_only) return Status::ok;
    if (options_.db_path == ":memory:") return Status::ok;
    if (!checkpoint_wal_full_locked()) {
        return Status::io_error;
    }
    trigger_fault(FaultPoint::after_durable_confirm, open == 0 ? "volume_flush" : "file_flush");
    return Status::ok;
}

std::size_t SqliteWorkspace::free_space() {
    std::lock_guard lock(mutex_);
    return options_.capacity > allocated_ ? options_.capacity - allocated_ : 0;
}

// ============================================================================
// WorkspaceAdmin implementation
// ============================================================================

std::uint64_t SqliteWorkspace::head_revision() {
    std::lock_guard lock(mutex_);
    return branch_head_locked(options_.branch);
}

std::size_t SqliteWorkspace::active_handle_count() {
    std::lock_guard lock(mutex_);
    return handles_.size();
}

void SqliteWorkspace::set_active_task_id(const std::string& session, const std::string& task_id) {
    std::lock_guard lock(mutex_);
    if (task_id.empty()) session_tasks_.erase(session);
    else session_tasks_[session] = task_id;
}

void SqliteWorkspace::set_process_task_id(std::uint32_t pid,
                                          std::uint64_t created_filetime,
                                          const std::string& session,
                                          const std::string& task_id) {
    std::lock_guard lock(mutex_);
    const std::string pkey = std::to_string(pid) + ":" + std::to_string(created_filetime);
    if (session.empty() && task_id.empty()) {
        process_tasks_.erase(pkey);
    } else {
        process_tasks_[pkey] = {session, task_id};
    }
}

OpenResult SqliteWorkspace::create_with_delete_intent(std::wstring_view path,
                                                      bool writable,
                                                      bool directory,
                                                      std::uint32_t attributes,
                                                      const Actor& actor) {
    // Atomically create the file AND persist its pending_delete intent in ONE SQLite transaction
    // so a failure cannot leave an orphan created file when FILE_DELETE_ON_CLOSE is requested.
    std::lock_guard lock(mutex_);
    if (options_.read_only) return {Status::access_denied, 0, 0};
    if (!core::validate_relative_wide_path(path, false)) return {Status::access_denied, 0, 0};
    if (files_.contains(path)) return {Status::conflict, 0, 0};
    if (!parent_exists_locked(path)) return {Status::not_found, 0, 0};
    if (directory) return {Status::access_denied, 0, 0};

    const auto u8_opt = core::wide_to_utf8_checked(path);
    if (!u8_opt) return {Status::access_denied, 0, 0};
    const std::string u8 = *u8_opt;
    const auto utc = core::current_utc_ns();
    const auto times = initial_times();
    const OpenId pre_open_id = next_handle_;

    auto node = std::make_shared<LiveNode>();
    node->directory = false;
    node->file_revision = 1;
    node->content_sha256 = empty_sha256_;
    node->size = 0;
    node->allocation = 0;
    node->attributes = (attributes & ~core::attr::kDirectory) ? (attributes & ~core::attr::kDirectory)
                                                              : core::attr::kNormal;
    node->times = times;
    node->wide_path = std::wstring(path);
    node->utf8_path = u8;

    std::uint64_t new_rev = 0;
    try {
        TxGuard tx(db_);
        const auto cur_head = branch_head_locked(options_.branch);
        assert_expected_head_locked(cur_head);
        node->id = allocate_file_id_locked();
        const auto seq = next_sequence_locked();
        const auto snap = to_snapshot_entry(*node);
        new_rev = insert_revision_locked(cur_head, options_.branch, "create", seq, utc, actor,
                                         "create(delete_on_close) " + u8, std::nullopt);
        upsert_branch_entry_locked(options_.branch, snap);
        insert_revision_change_locked(new_rev, "add", snap);
        insert_file_version_locked(options_.branch, new_rev, snap, utc);
        advance_branch_head_locked(options_.branch, new_rev, false);
        insert_event_locked(seq, utc, options_.branch, new_rev, "create", node->id, pre_open_id,
                            u8, "", 0, 0, 0, "", "v1", "", empty_sha256_, "SUCCESS", actor,
                            "backend_exact", std::nullopt);
        StmtGuard pd(prepare_stmt(
            db_, "INSERT INTO pending_operations(branch, op_id, op, owner_id, state, "
                 "started_utc_ns, finished_utc_ns, detail) "
                 "VALUES(?, ?, 'pending_delete', ?, 'in_progress', ?, NULL, ?);"));
        bind_text(pd.stmt, 1, options_.branch);
        bind_text(pd.stmt, 2, "delete-on-close-" + std::to_string(node->id));
        bind_text(pd.stmt, 3, instance_id_);
        sqlite3_bind_int64(pd.stmt, 4, utc);
        bind_text(pd.stmt, 5, u8);
        step_done(db_, pd.stmt);
        tx.commit();
    } catch (...) {
        return {Status::io_error, 0, 0};
    }

    expected_head_revision_ = new_rev;
    files_.emplace(node->wide_path, node);
    return add_handle_locked(node, writable, actor);
}

Status SqliteWorkspace::persist_delete_intent(FileId file_id,
                                              const std::string& path,
                                              bool enabled,
                                              bool delete_on_close) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) return Status::access_denied;
    const auto op_id =
        (delete_on_close ? "delete-on-close-" : "delete-disposition-") + std::to_string(file_id);
    const auto utc = core::current_utc_ns();
    try {
        TxGuard tx(db_);
        if (enabled) {
            StmtGuard stmt(prepare_stmt(
                db_, "INSERT INTO pending_operations(branch, op_id, op, owner_id, state, "
                     "started_utc_ns, finished_utc_ns, detail) "
                     "VALUES(?, ?, 'pending_delete', ?, 'in_progress', ?, NULL, ?) "
                     "ON CONFLICT(branch, op_id) DO UPDATE SET owner_id=excluded.owner_id, "
                     "state='in_progress', started_utc_ns=excluded.started_utc_ns, "
                     "finished_utc_ns=NULL, detail=excluded.detail;"));
            bind_text(stmt.stmt, 1, options_.branch);
            bind_text(stmt.stmt, 2, op_id);
            bind_text(stmt.stmt, 3, instance_id_);
            sqlite3_bind_int64(stmt.stmt, 4, utc);
            bind_text(stmt.stmt, 5, path);
            step_done(db_, stmt.stmt);
        } else {
            StmtGuard stmt(prepare_stmt(
                db_, "DELETE FROM pending_operations WHERE branch = ? AND op_id = ? AND owner_id = ?;"));
            bind_text(stmt.stmt, 1, options_.branch);
            bind_text(stmt.stmt, 2, op_id);
            bind_text(stmt.stmt, 3, instance_id_);
            step_done(db_, stmt.stmt);
        }
        tx.commit();
        return Status::ok;
    } catch (...) {
        return Status::io_error;
    }
}

Status SqliteWorkspace::set_directory_delete_persistent(OpenId open,
                                                        std::wstring_view name,
                                                        bool enabled) {
    // Validate directory non-empty and persist delete-disposition intent to SQLite BEFORE updating
    // in-memory directory_delete_pending, so a DB error leaves the prior flag completely untouched!
    std::lock_guard lock(mutex_);
    if (options_.read_only) return Status::access_denied;
    const auto hit = handles_.find(open);
    if (hit == handles_.end()) return Status::invalid_open;
    const auto entry = files_.find(name);
    if (entry == files_.end() || entry->second != hit->second.node || !entry->second->directory) {
        return Status::not_found;
    }
    if (enabled && (name.empty() || has_children_locked(name))) {
        return Status::conflict;
    }
    const auto op_id = "delete-disposition-" + std::to_string(entry->second->id);
    const auto utc = core::current_utc_ns();
    try {
        TxGuard tx(db_);
        if (enabled) {
            StmtGuard stmt(prepare_stmt(
                db_, "INSERT INTO pending_operations(branch, op_id, op, owner_id, state, "
                     "started_utc_ns, finished_utc_ns, detail) "
                     "VALUES(?, ?, 'pending_delete', ?, 'in_progress', ?, NULL, ?) "
                     "ON CONFLICT(branch, op_id) DO UPDATE SET owner_id=excluded.owner_id, "
                     "state='in_progress', started_utc_ns=excluded.started_utc_ns, "
                     "finished_utc_ns=NULL, detail=excluded.detail;"));
            bind_text(stmt.stmt, 1, options_.branch);
            bind_text(stmt.stmt, 2, op_id);
            bind_text(stmt.stmt, 3, instance_id_);
            sqlite3_bind_int64(stmt.stmt, 4, utc);
            bind_text(stmt.stmt, 5, entry->second->utf8_path);
            step_done(db_, stmt.stmt);
        } else {
            StmtGuard stmt(prepare_stmt(
                db_, "DELETE FROM pending_operations WHERE branch = ? AND op_id = ? AND owner_id = ?;"));
            bind_text(stmt.stmt, 1, options_.branch);
            bind_text(stmt.stmt, 2, op_id);
            bind_text(stmt.stmt, 3, instance_id_);
            step_done(db_, stmt.stmt);
        }
        tx.commit();
    } catch (...) {
        return Status::io_error;
    }
    entry->second->directory_delete_pending = enabled;
    return Status::ok;
}

std::uint64_t SqliteWorkspace::acknowledge_delete_faults() {
    std::lock_guard lock(mutex_);
    if (options_.read_only) throw std::runtime_error("read-only workspace");
    const auto utc = core::current_utc_ns();
    TxGuard tx(db_);
    StmtGuard upd(prepare_stmt(
        db_, "UPDATE pending_operations SET state = 'acknowledged', finished_utc_ns = ?, "
             "detail = detail || ' [acknowledged]' "
             "WHERE branch = ? AND op IN ('pending_delete', 'uncompleted_delete') "
             "AND state = 'quarantined';"));
    sqlite3_bind_int64(upd.stmt, 1, utc);
    bind_text(upd.stmt, 2, options_.branch);
    step_done(db_, upd.stmt);
    const auto changed = static_cast<std::uint64_t>(sqlite3_changes(db_));
    tx.commit();
    startup_report_.unresolved_delete_faults = 0;
    return changed;
}

void SqliteWorkspace::record_faulted_delete_best_effort(const std::string& path) noexcept {
    try {
        const auto op_id = "delete-fault-" + std::to_string(core::current_utc_ns());
        register_pending_operation(op_id, "uncompleted_delete", path);
    } catch (...) {
        // Best-effort persistence from noexcept WinFsp Cleanup path.
    }
}

void SqliteWorkspace::set_fault_hook(FaultHook hook) {
    std::lock_guard lock(mutex_);
    fault_hook_ = std::move(hook);
}

void SqliteWorkspace::register_pending_operation(const std::string& op_id,
                                                 const std::string& op,
                                                 const std::string& detail) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) throw std::runtime_error("read-only workspace");
    const auto utc = core::current_utc_ns();
    TxGuard tx(db_);
    // Strict INSERT scoped to (branch, op_id): never silently overwrite another op.
    StmtGuard stmt(prepare_stmt(
        db_, "INSERT INTO pending_operations(branch, op_id, op, owner_id, state, "
             "started_utc_ns, finished_utc_ns, detail) "
             "VALUES(?, ?, ?, ?, 'in_progress', ?, NULL, ?);"));
    bind_text(stmt.stmt, 1, options_.branch);
    bind_text(stmt.stmt, 2, op_id);
    bind_text(stmt.stmt, 3, op);
    bind_text(stmt.stmt, 4, instance_id_);
    sqlite3_bind_int64(stmt.stmt, 5, utc);
    bind_text(stmt.stmt, 6, detail);
    step_done(db_, stmt.stmt);
    tx.commit();
}

void SqliteWorkspace::complete_pending_operation(const std::string& op_id,
                                                 const std::string& detail) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) throw std::runtime_error("read-only workspace");
    const auto utc = core::current_utc_ns();
    TxGuard tx(db_);
    StmtGuard stmt(prepare_stmt(
        db_, "UPDATE pending_operations SET state = 'completed', finished_utc_ns = ?, "
             "detail = CASE WHEN ? = '' THEN detail ELSE ? END "
             "WHERE branch = ? AND op_id = ? AND owner_id = ?;"));
    sqlite3_bind_int64(stmt.stmt, 1, utc);
    bind_text(stmt.stmt, 2, detail);
    bind_text(stmt.stmt, 3, detail);
    bind_text(stmt.stmt, 4, options_.branch);
    bind_text(stmt.stmt, 5, op_id);
    bind_text(stmt.stmt, 6, instance_id_);
    step_done(db_, stmt.stmt);
    tx.commit();
}

std::vector<BranchInfo> SqliteWorkspace::list_branches() {
    std::lock_guard lock(mutex_);
    std::vector<BranchInfo> out;
    StmtGuard stmt(prepare_stmt(
        db_, "SELECT name, head_revision, parent_branch, fork_revision, created_utc_ns, git_head "
             "FROM branches ORDER BY created_utc_ns ASC, name ASC;"));
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
        BranchInfo b;
        b.name = col_text(stmt.stmt, 0);
        b.head_revision = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 1));
        b.parent_branch = col_opt_text(stmt.stmt, 2);
        b.fork_revision = col_opt_u64(stmt.stmt, 3);
        b.created_utc_ns = sqlite3_column_int64(stmt.stmt, 4);
        b.git_head = col_opt_text(stmt.stmt, 5);
        out.push_back(std::move(b));
    }
    assert_scan_done(db_, rc, "list_branches");
    return out;
}

std::vector<RevisionInfo> SqliteWorkspace::list_revisions(const std::optional<std::string>& branch,
                                                          std::size_t limit) {
    std::lock_guard lock(mutex_);
    std::vector<RevisionInfo> out;
    std::string sql =
        "SELECT revision_id, parent_revision, branch, op, sequence, utc_time_ns, "
        "actor_session, actor_tool, actor_pid, summary, request_id FROM revisions ";
    if (branch) sql += "WHERE branch = ? ";
    sql += "ORDER BY revision_id ASC LIMIT ?;";
    StmtGuard stmt(prepare_stmt(db_, sql.c_str()));
    int idx = 1;
    if (branch) bind_text(stmt.stmt, idx++, *branch);
    sqlite3_bind_int64(stmt.stmt, idx, static_cast<sqlite3_int64>(limit));
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
        RevisionInfo r;
        r.revision_id = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 0));
        r.parent_revision = col_opt_u64(stmt.stmt, 1);
        r.branch = col_text(stmt.stmt, 2);
        r.op = col_text(stmt.stmt, 3);
        r.sequence = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 4));
        r.utc_time_ns = sqlite3_column_int64(stmt.stmt, 5);
        r.actor_session = col_text(stmt.stmt, 6);
        r.actor_tool = col_text(stmt.stmt, 7);
        r.actor_pid = col_opt_u32(stmt.stmt, 8);
        r.summary = col_text(stmt.stmt, 9);
        r.request_id = col_opt_text(stmt.stmt, 10);
        out.push_back(std::move(r));
    }
    assert_scan_done(db_, rc, "list_revisions");
    return out;
}

std::vector<EventRecord> SqliteWorkspace::query_history(const HistoryQuery& query) {
    std::lock_guard lock(mutex_);
    std::vector<EventRecord> out;
    std::string sql =
        "SELECT event_id, sequence, utc_time_ns, branch, revision_id, op, file_id, open_id, "
        "path, new_path, replaced_file_id, offset, length, before_version, after_version, "
        "before_sha256, after_sha256, status, actor_session, actor_pid, actor_created_ft, "
        "actor_tool, actor_evidence, observation_level, mount_instance, request_id "
        "FROM events WHERE 1=1 ";
    if (query.branch) sql += "AND branch = ? ";
    if (query.path) sql += "AND (path_key = ? OR new_path_key = ?) ";
    if (query.file_id) sql += "AND file_id = ? ";
    if (query.session) sql += "AND actor_session = ? ";
    if (query.op) sql += "AND op = ? ";
    sql += "ORDER BY sequence ASC, event_id ASC LIMIT ?;";

    StmtGuard stmt(prepare_stmt(db_, sql.c_str()));
    int idx = 1;
    if (query.branch) bind_text(stmt.stmt, idx++, *query.branch);
    if (query.path) {
        const auto pkey = core::make_path_key_utf8(core::normalize_utf8_relpath(*query.path));
        bind_text(stmt.stmt, idx++, pkey);
        bind_text(stmt.stmt, idx++, pkey);
    }
    if (query.file_id) sqlite3_bind_int64(stmt.stmt, idx++, static_cast<sqlite3_int64>(*query.file_id));
    if (query.session) bind_text(stmt.stmt, idx++, *query.session);
    if (query.op) bind_text(stmt.stmt, idx++, *query.op);
    sqlite3_bind_int64(stmt.stmt, idx, static_cast<sqlite3_int64>(query.limit));

    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
        EventRecord e;
        e.event_id = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 0));
        e.sequence = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 1));
        e.utc_time_ns = sqlite3_column_int64(stmt.stmt, 2);
        e.branch = col_text(stmt.stmt, 3);
        e.revision_id = col_opt_u64(stmt.stmt, 4);
        e.op = col_text(stmt.stmt, 5);
        e.file_id = static_cast<FileId>(sqlite3_column_int64(stmt.stmt, 6));
        e.open_id = static_cast<OpenId>(sqlite3_column_int64(stmt.stmt, 7));
        e.path = col_text(stmt.stmt, 8);
        e.new_path = col_text(stmt.stmt, 9);
        e.replaced_file_id = static_cast<FileId>(sqlite3_column_int64(stmt.stmt, 10));
        e.offset = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 11));
        e.length = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 12));
        e.before_version = col_text(stmt.stmt, 13);
        e.after_version = col_text(stmt.stmt, 14);
        e.before_sha256 = col_text(stmt.stmt, 15);
        e.after_sha256 = col_text(stmt.stmt, 16);
        e.status = col_text(stmt.stmt, 17);
        e.actor.session = col_text(stmt.stmt, 18);
        e.actor.pid = col_opt_u32(stmt.stmt, 19);
        e.actor.process_created_filetime = col_opt_u64(stmt.stmt, 20);
        e.actor.tool = col_text(stmt.stmt, 21);
        e.actor.evidence = core::evidence_from_string(col_text(stmt.stmt, 22));
        e.observation_level = col_text(stmt.stmt, 23);
        e.mount_instance = col_text(stmt.stmt, 24);
        e.request_id = col_opt_text(stmt.stmt, 25);
        out.push_back(std::move(e));
    }
    assert_scan_done(db_, rc, "query_history");
    return out;
}

std::optional<std::map<std::string, FileSnapshotEntry>> SqliteWorkspace::reconstruct_tree_locked(
    std::uint64_t revision_id) {
    std::vector<std::uint64_t> chain;
    std::unordered_set<std::uint64_t> seen;
    std::uint64_t cur = revision_id;
    while (true) {
        if (!seen.insert(cur).second) return std::nullopt;
        StmtGuard stmt(prepare_stmt(
            db_, "SELECT parent_revision FROM revisions WHERE revision_id = ?;"));
        sqlite3_bind_int64(stmt.stmt, 1, static_cast<sqlite3_int64>(cur));
        if (sqlite3_step(stmt.stmt) != SQLITE_ROW) return std::nullopt;
        const auto parent = col_opt_u64(stmt.stmt, 0);
        chain.push_back(cur);
        if (snapshot_exists_locked(cur)) break;
        if (!parent) break;
        cur = *parent;
    }

    std::map<std::string, FileSnapshotEntry> tree;
    const auto base_rev = chain.back();
    if (snapshot_exists_locked(base_rev)) {
        StmtGuard snap(prepare_stmt(
            db_, "SELECT path_key, path, file_id, is_directory, file_revision, content_sha256, "
                 "size, allocated, attributes, created_ft, accessed_ft, written_ft, changed_ft "
                 "FROM revision_snapshots WHERE revision_id = ?;"));
        sqlite3_bind_int64(snap.stmt, 1, static_cast<sqlite3_int64>(base_rev));
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(snap.stmt)) == SQLITE_ROW) {
            FileSnapshotEntry e;
            const auto key = col_text(snap.stmt, 0);
            e.path = col_text(snap.stmt, 1);
            e.file_id = static_cast<FileId>(sqlite3_column_int64(snap.stmt, 2));
            e.is_directory = sqlite3_column_int(snap.stmt, 3) != 0;
            e.file_revision = static_cast<std::uint64_t>(sqlite3_column_int64(snap.stmt, 4));
            e.version = version_string(e.file_revision);
            e.content_sha256 = col_text(snap.stmt, 5);
            e.size = static_cast<std::uint64_t>(sqlite3_column_int64(snap.stmt, 6));
            e.allocated = static_cast<std::uint64_t>(sqlite3_column_int64(snap.stmt, 7));
            e.attributes = static_cast<std::uint32_t>(sqlite3_column_int64(snap.stmt, 8));
            e.times.created = static_cast<std::uint64_t>(sqlite3_column_int64(snap.stmt, 9));
            e.times.accessed = static_cast<std::uint64_t>(sqlite3_column_int64(snap.stmt, 10));
            e.times.written = static_cast<std::uint64_t>(sqlite3_column_int64(snap.stmt, 11));
            e.times.changed = static_cast<std::uint64_t>(sqlite3_column_int64(snap.stmt, 12));
            tree.emplace(key, std::move(e));
        }
        assert_scan_done(db_, rc, "reconstruct_tree snapshot");
    }

    const std::size_t start_idx = snapshot_exists_locked(base_rev) ? chain.size() - 1 : chain.size();
    StmtGuard ch(prepare_stmt(
        db_, "SELECT change_type, path_key, path, file_id, is_directory, file_revision, "
             "content_sha256, size, allocated, attributes, created_ft, accessed_ft, written_ft, changed_ft "
             "FROM revision_changes WHERE revision_id = ? ORDER BY id ASC;"));
    for (std::size_t idx = start_idx; idx > 0; --idx) {
        const auto rev = chain[idx - 1];
        sqlite3_reset(ch.stmt);
        sqlite3_clear_bindings(ch.stmt);
        sqlite3_bind_int64(ch.stmt, 1, static_cast<sqlite3_int64>(rev));
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(ch.stmt)) == SQLITE_ROW) {
            const auto change_type = col_text(ch.stmt, 0);
            const auto key = col_text(ch.stmt, 1);
            if (change_type == "delete" || change_type == "rename_from") {
                tree.erase(key);
            } else if (change_type == "add" || change_type == "modify" || change_type == "rename_to") {
                FileSnapshotEntry e;
                e.path = col_text(ch.stmt, 2);
                e.file_id = static_cast<FileId>(sqlite3_column_int64(ch.stmt, 3));
                e.is_directory = sqlite3_column_int(ch.stmt, 4) != 0;
                e.file_revision = static_cast<std::uint64_t>(sqlite3_column_int64(ch.stmt, 5));
                e.version = version_string(e.file_revision);
                e.content_sha256 = col_text(ch.stmt, 6);
                e.size = static_cast<std::uint64_t>(sqlite3_column_int64(ch.stmt, 7));
                e.allocated = static_cast<std::uint64_t>(sqlite3_column_int64(ch.stmt, 8));
                e.attributes = static_cast<std::uint32_t>(sqlite3_column_int64(ch.stmt, 9));
                e.times.created = static_cast<std::uint64_t>(sqlite3_column_int64(ch.stmt, 10));
                e.times.accessed = static_cast<std::uint64_t>(sqlite3_column_int64(ch.stmt, 11));
                e.times.written = static_cast<std::uint64_t>(sqlite3_column_int64(ch.stmt, 12));
                e.times.changed = static_cast<std::uint64_t>(sqlite3_column_int64(ch.stmt, 13));
                tree[key] = std::move(e);
            } else {
                return std::nullopt; // unknown change_type
            }
        }
        assert_scan_done(db_, rc, "reconstruct_tree changes");
    }
    return tree;
}

std::vector<FileSnapshotEntry> SqliteWorkspace::list_tree(std::uint64_t revision_id) {
    auto res = list_tree_checked(revision_id);
    return std::move(res.entries);
}

TreeResult SqliteWorkspace::list_tree_checked(std::uint64_t revision_id) {
    std::lock_guard lock(mutex_);
    const auto tree = reconstruct_tree_locked(revision_id);
    if (!tree) {
        return {Status::not_found, revision_id, {}, "revision not found: r" + std::to_string(revision_id)};
    }
    std::vector<FileSnapshotEntry> out;
    out.reserve(tree->size());
    for (const auto& [k, entry] : *tree) {
        if (!k.empty()) out.push_back(entry);
    }
    return {Status::ok, revision_id, std::move(out), ""};
}

HistoricalContentResult SqliteWorkspace::get_content_at_revision(std::uint64_t revision_id,
                                                                 const std::string& path) {
    std::lock_guard lock(mutex_);
    const auto tree = reconstruct_tree_locked(revision_id);
    if (!tree) {
        return {Status::not_found, 0, revision_id, path, "", "", {}, "revision not found"};
    }
    const auto key = core::make_path_key_utf8(core::normalize_utf8_relpath(path));
    const auto it = tree->find(key);
    if (it == tree->end() || it->second.is_directory) {
        return {Status::not_found, 0, revision_id, path, "", "", {}, "file not found at revision"};
    }
    const auto blob = load_content_object_locked(it->second.content_sha256);
    if (!blob) {
        return {Status::io_error, it->second.file_id, revision_id, it->second.path,
                it->second.version, it->second.content_sha256, {}, "missing content object"};
    }
    return {Status::ok, it->second.file_id, revision_id, it->second.path,
            it->second.version, it->second.content_sha256, *blob, ""};
}

HistoricalContentResult SqliteWorkspace::get_file_version_content(const std::string& branch,
                                                                  FileId file_id,
                                                                  std::uint64_t file_revision) {
    std::lock_guard lock(mutex_);
    StmtGuard stmt(prepare_stmt(
        db_, "SELECT workspace_revision, path, is_directory, content_sha256 FROM file_versions "
             "WHERE branch = ? AND file_id = ? AND file_revision = ?;"));
    bind_text(stmt.stmt, 1, branch);
    sqlite3_bind_int64(stmt.stmt, 2, static_cast<sqlite3_int64>(file_id));
    sqlite3_bind_int64(stmt.stmt, 3, static_cast<sqlite3_int64>(file_revision));
    if (sqlite3_step(stmt.stmt) != SQLITE_ROW) {
        return {Status::not_found, file_id, 0, "", version_string(file_revision), "", {},
                "file version not found"};
    }
    const auto ws_rev = col_opt_u64(stmt.stmt, 0).value_or(0);
    const auto path = col_text(stmt.stmt, 1);
    const bool is_dir = sqlite3_column_int(stmt.stmt, 2) != 0;
    const auto sha = col_text(stmt.stmt, 3);
    if (is_dir) {
        return {Status::access_denied, file_id, ws_rev, path, version_string(file_revision), "", {},
                "target is a directory"};
    }
    const auto blob = load_content_object_locked(sha);
    if (!blob) {
        return {Status::io_error, file_id, ws_rev, path, version_string(file_revision), sha, {},
                "missing content object"};
    }
    return {Status::ok, file_id, ws_rev, path, version_string(file_revision), sha, *blob, ""};
}

DiffResult SqliteWorkspace::diff_revisions(std::uint64_t from_revision, std::uint64_t to_revision) {
    std::lock_guard lock(mutex_);
    const auto tree_a = reconstruct_tree_locked(from_revision);
    const auto tree_b = reconstruct_tree_locked(to_revision);
    if (!tree_a || !tree_b) {
        return {Status::not_found, from_revision, to_revision, {}, "revision not found"};
    }

    std::unordered_map<FileId, std::string> b_by_id;
    for (const auto& [k, e] : *tree_b) {
        if (!k.empty()) b_by_id[e.file_id] = k;
    }

    // Fail explicitly if any referenced content object is missing (fixes P2-2).
    auto populate_content_diff = [&](DiffEntry& d, const std::string& sha_a,
                                     const std::string& sha_b, std::string& err) -> bool {
        Bytes bytes_a;
        Bytes bytes_b;
        if (!sha_a.empty()) {
            auto b = load_content_object_locked(sha_a);
            if (!b) {
                err = "missing content object: " + sha_a;
                return false;
            }
            bytes_a = std::move(*b);
        }
        if (!sha_b.empty()) {
            auto b = load_content_object_locked(sha_b);
            if (!b) {
                err = "missing content object: " + sha_b;
                return false;
            }
            bytes_b = std::move(*b);
        }
        d.is_binary = core::is_binary_content(bytes_a) || core::is_binary_content(bytes_b);
        if (d.is_binary) {
            d.changed_ranges = core::build_binary_changed_ranges(bytes_a, bytes_b);
        } else {
            const std::string old_lbl = d.old_path.empty() ? ("a/" + d.path) : ("a/" + d.old_path);
            const std::string new_lbl = "b/" + d.path;
            d.unified_diff = core::build_unified_text_diff(old_lbl, new_lbl, bytes_a, bytes_b);
        }
        return true;
    };

    std::vector<DiffEntry> entries;
    std::unordered_set<std::string> handled_a;
    std::unordered_set<std::string> handled_b;
    std::string blob_err;

    for (const auto& [k_a, e_a] : *tree_a) {
        if (k_a.empty()) continue;
        const auto bit = b_by_id.find(e_a.file_id);
        if (bit != b_by_id.end() && bit->second != k_a) {
            const auto& e_b = tree_b->at(bit->second);
            DiffEntry d;
            d.change_type = "renamed";
            d.old_path = e_a.path;
            d.path = e_b.path;
            d.before_file_id = e_a.file_id;
            d.after_file_id = e_b.file_id;
            d.before_version = e_a.version;
            d.after_version = e_b.version;
            d.before_sha256 = e_a.content_sha256;
            d.after_sha256 = e_b.content_sha256;
            d.before_size = e_a.size;
            d.after_size = e_b.size;
            if (!e_a.is_directory && !e_b.is_directory && e_a.content_sha256 != e_b.content_sha256) {
                if (!populate_content_diff(d, e_a.content_sha256, e_b.content_sha256, blob_err)) {
                    return {Status::io_error, from_revision, to_revision, {}, blob_err};
                }
            }
            entries.push_back(std::move(d));
            handled_a.insert(k_a);
            handled_b.insert(bit->second);
        }
    }

    for (const auto& [k_a, e_a] : *tree_a) {
        if (k_a.empty() || handled_a.contains(k_a)) continue;
        const auto it_b = tree_b->find(k_a);
        if (it_b == tree_b->end() || handled_b.contains(k_a)) {
            DiffEntry d;
            d.change_type = "removed";
            d.old_path = e_a.path;
            d.path = e_a.path;
            d.before_file_id = e_a.file_id;
            d.before_version = e_a.version;
            d.before_sha256 = e_a.content_sha256;
            d.before_size = e_a.size;
            if (!e_a.is_directory) {
                if (!populate_content_diff(d, e_a.content_sha256, "", blob_err)) {
                    return {Status::io_error, from_revision, to_revision, {}, blob_err};
                }
            }
            entries.push_back(std::move(d));
            handled_a.insert(k_a);
        } else {
            const auto& e_b = it_b->second;
            handled_a.insert(k_a);
            handled_b.insert(k_a);
            const bool path_case_changed = (e_a.path != e_b.path);
            const bool content_changed = (e_a.content_sha256 != e_b.content_sha256);
            const bool id_changed = (e_a.file_id != e_b.file_id);
            if (path_case_changed || content_changed || id_changed || e_a.is_directory != e_b.is_directory) {
                DiffEntry d;
                d.change_type = (path_case_changed && !content_changed && !id_changed) ? "renamed" : "modified";
                d.old_path = e_a.path;
                d.path = e_b.path;
                d.before_file_id = e_a.file_id;
                d.after_file_id = e_b.file_id;
                d.before_version = e_a.version;
                d.after_version = e_b.version;
                d.before_sha256 = e_a.content_sha256;
                d.after_sha256 = e_b.content_sha256;
                d.before_size = e_a.size;
                d.after_size = e_b.size;
                if (!e_a.is_directory && !e_b.is_directory && content_changed) {
                    if (!populate_content_diff(d, e_a.content_sha256, e_b.content_sha256, blob_err)) {
                        return {Status::io_error, from_revision, to_revision, {}, blob_err};
                    }
                }
                entries.push_back(std::move(d));
            }
        }
    }

    for (const auto& [k_b, e_b] : *tree_b) {
        if (k_b.empty() || handled_b.contains(k_b)) continue;
        DiffEntry d;
        d.change_type = "added";
        d.path = e_b.path;
        d.after_file_id = e_b.file_id;
        d.after_version = e_b.version;
        d.after_sha256 = e_b.content_sha256;
        d.after_size = e_b.size;
        if (!e_b.is_directory) {
            if (!populate_content_diff(d, "", e_b.content_sha256, blob_err)) {
                return {Status::io_error, from_revision, to_revision, {}, blob_err};
            }
        }
        entries.push_back(std::move(d));
    }

    std::sort(entries.begin(), entries.end(), [](const DiffEntry& lhs, const DiffEntry& rhs) {
        return lhs.path < rhs.path;
    });
    return {Status::ok, from_revision, to_revision, std::move(entries), ""};
}

std::optional<std::uint64_t> SqliteWorkspace::resolve_target_locked(
    const std::string& target, const std::optional<std::string>& branch) {
    if (target.empty()) return std::nullopt;
    if (target == "HEAD" || target == "head") {
        const std::string b = branch.value_or(options_.branch);
        if (!branch_exists_locked(b)) return std::nullopt;
        return branch_head_locked(b);
    }
    // Check explicit revision notation first (rN or N); checkpoint names cannot shadow this (fixes P2-1).
    {
        std::string_view digits(target);
        if (!digits.empty() && (digits.front() == 'r' || digits.front() == 'R')) {
            digits.remove_prefix(1);
        }
        if (!digits.empty() && std::all_of(digits.begin(), digits.end(),
                                           [](unsigned char c) { return c >= '0' && c <= '9'; })) {
            const auto rev = std::stoull(std::string(digits));
            StmtGuard stmt(prepare_stmt(db_, "SELECT 1 FROM revisions WHERE revision_id = ?;"));
            sqlite3_bind_int64(stmt.stmt, 1, static_cast<sqlite3_int64>(rev));
            if (sqlite3_step(stmt.stmt) == SQLITE_ROW) return rev;
            return std::nullopt;
        }
    }
    {
        StmtGuard stmt(prepare_stmt(db_, "SELECT target_revision FROM checkpoints WHERE name = ?;"));
        bind_text(stmt.stmt, 1, target);
        if (sqlite3_step(stmt.stmt) == SQLITE_ROW) {
            return static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 0));
        }
    }
    if (branch_exists_locked(target)) {
        return branch_head_locked(target);
    }
    return std::nullopt;
}

std::optional<std::uint64_t> SqliteWorkspace::resolve_target(
    const std::string& target, const std::optional<std::string>& branch) {
    std::lock_guard lock(mutex_);
    return resolve_target_locked(target, branch);
}

std::optional<std::string> SqliteWorkspace::revision_branch_locked(std::uint64_t revision_id) {
    StmtGuard stmt(prepare_stmt(db_, "SELECT branch FROM revisions WHERE revision_id = ?;"));
    sqlite3_bind_int64(stmt.stmt, 1, static_cast<sqlite3_int64>(revision_id));
    if (sqlite3_step(stmt.stmt) == SQLITE_ROW) return col_text(stmt.stmt, 0);
    return std::nullopt;
}

CheckpointResult SqliteWorkspace::create_checkpoint(const std::string& name,
                                                    const std::string& request_id,
                                                    const Actor& actor,
                                                    const std::optional<std::string>& git_head) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) return {Status::access_denied, false, false, {}, "read-only workspace"};
    if (is_reserved_checkpoint_name(name)) {
        return {Status::access_denied, false, false, {},
                "invalid or reserved checkpoint name (cannot be empty, HEAD, or r<digits>): " + name};
    }

    const auto params_json = build_request_params_json("checkpoint", options_.branch, name, "", git_head);
    CheckpointInfo info;

    // All idempotency checks, name checks, and target resolution run INSIDE BEGIN IMMEDIATE (fixes P1-8).
    {
        TxGuard tx(db_);
        if (!request_id.empty()) {
            if (const auto prev = find_management_request_locked(request_id)) {
                const auto& [op, branch, stored_params, res_json] = *prev;
                if (op != "checkpoint" || branch != options_.branch || stored_params != params_json) {
                    return {Status::conflict, false, false, {},
                            "request_id reused with different checkpoint parameters"};
                }
                const auto parsed = json::Value::parse(res_json);
                const auto* cp = (parsed && parsed->is_object()) ? parsed->get("checkpoint") : nullptr;
                if (!parsed || !parsed->get("status") || !cp || !cp->is_object() ||
                    !cp->get("name") || !cp->get("target_revision")) {
                    return {Status::io_error, false, false, {}, "corrupt management_requests payload"};
                }
                info.name = cp->get("name")->as_string();
                info.branch = cp->get("branch") ? cp->get("branch")->as_string() : options_.branch;
                info.target_revision = cp->get("target_revision")->as_uint64();
                info.sequence = cp->get("sequence") ? cp->get("sequence")->as_uint64() : 0;
                info.utc_time_ns = cp->get("utc_time_ns") ? cp->get("utc_time_ns")->as_int64() : 0;
                info.durable = is_durable_storage();
                info.request_id = request_id;
                if (cp->get("git_head") && cp->get("git_head")->is_string()) {
                    info.git_head = cp->get("git_head")->as_string();
                }
                tx.commit();
                const bool cp_wal_ok = checkpoint_wal_full_locked();
                info.wal_checkpointed = cp_wal_ok;
                info.durability_level = durability_label(cp_wal_ok);
                return {Status::ok, true, true, std::move(info), ""};
            }
        }

        {
            StmtGuard chk(prepare_stmt(db_, "SELECT 1 FROM checkpoints WHERE name = ?;"));
            bind_text(chk.stmt, 1, name);
            if (sqlite3_step(chk.stmt) == SQLITE_ROW) {
                return {Status::conflict, false, false, {}, "checkpoint already exists: " + name};
            }
        }

        const auto cur_head = branch_head_locked(options_.branch);
        assert_expected_head_locked(cur_head);
        info.name = name;
        info.branch = options_.branch;
        info.target_revision = cur_head;
        info.sequence = next_sequence_locked();
        info.utc_time_ns = core::current_utc_ns();
        info.durable = is_durable_storage();
        info.wal_checkpointed = false;
        info.durability_level = durability_label(false);
        if (!request_id.empty()) info.request_id = request_id;
        info.git_head = git_head;

        save_snapshot_for_revision_locked(info.target_revision);

        StmtGuard ins(prepare_stmt(
            db_, "INSERT INTO checkpoints(name, branch, target_revision, sequence, utc_time_ns, "
                 "durable, durability_level, request_id, git_head) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?);"));
        bind_text(ins.stmt, 1, info.name);
        bind_text(ins.stmt, 2, info.branch);
        sqlite3_bind_int64(ins.stmt, 3, static_cast<sqlite3_int64>(info.target_revision));
        sqlite3_bind_int64(ins.stmt, 4, static_cast<sqlite3_int64>(info.sequence));
        sqlite3_bind_int64(ins.stmt, 5, info.utc_time_ns);
        sqlite3_bind_int(ins.stmt, 6, info.durable ? 1 : 0);
        bind_text(ins.stmt, 7, info.durability_level);
        bind_opt_text(ins.stmt, 8, info.request_id);
        bind_opt_text(ins.stmt, 9, info.git_head);
        step_done(db_, ins.stmt);

        const auto event_id = insert_event_locked(
            info.sequence, info.utc_time_ns, options_.branch, info.target_revision,
            "checkpoint", 0, 0, info.name, "", 0, 0, 0, "", "", "", "", "SUCCESS",
            actor, "backend_exact", info.request_id);

        if (!request_id.empty()) {
            CheckpointResult to_store{Status::ok, true, false, info, ""};
            save_management_request_locked(request_id, "checkpoint", options_.branch, params_json,
                                           "ok", core::to_json(to_store).dump(), event_id,
                                           info.utc_time_ns);
        }
        trigger_fault(FaultPoint::before_commit, "checkpoint");
        tx.commit();
    }

    trigger_fault(FaultPoint::after_commit_before_reply, "checkpoint");
    const bool wal_ok = checkpoint_wal_full_locked();
    info.wal_checkpointed = wal_ok;
    info.durability_level = durability_label(wal_ok);
    // Unified boundary for both first call and replay: committed=true once WAL+FULL COMMIT succeeded;
    // wal_checkpointed & durability_level honestly reflect whether main-DB compaction completed.
    trigger_fault(FaultPoint::after_durable_confirm, "checkpoint");
    return {Status::ok, true, false, std::move(info), ""};
}

std::vector<CheckpointInfo> SqliteWorkspace::list_checkpoints(
    const std::optional<std::string>& branch) {
    std::lock_guard lock(mutex_);
    std::vector<CheckpointInfo> out;
    std::string sql =
        "SELECT name, branch, target_revision, sequence, utc_time_ns, durable, durability_level, "
        "request_id, git_head FROM checkpoints ";
    if (branch) sql += "WHERE branch = ? ";
    sql += "ORDER BY sequence ASC;";
    StmtGuard stmt(prepare_stmt(db_, sql.c_str()));
    if (branch) bind_text(stmt.stmt, 1, *branch);
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
        CheckpointInfo c;
        c.name = col_text(stmt.stmt, 0);
        c.branch = col_text(stmt.stmt, 1);
        c.target_revision = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 2));
        c.sequence = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 3));
        c.utc_time_ns = sqlite3_column_int64(stmt.stmt, 4);
        c.durable = sqlite3_column_int(stmt.stmt, 5) != 0;
        c.durability_level = col_text(stmt.stmt, 6);
        c.wal_checkpointed = (c.durability_level == "wal_full_checkpointed");
        c.request_id = col_opt_text(stmt.stmt, 7);
        c.git_head = col_opt_text(stmt.stmt, 8);
        out.push_back(std::move(c));
    }
    assert_scan_done(db_, rc, "list_checkpoints");
    return out;
}

RestoreResult SqliteWorkspace::restore_to(const std::string& target,
                                          const std::string& request_id,
                                          const Actor& actor) {
    std::lock_guard lock(mutex_);
    auto make_err = [&](Status st, std::string msg, std::uint64_t prev_rev = 0, std::uint64_t tgt_rev = 0) {
        RestoreResult r;
        r.status = st;
        r.branch = options_.branch;
        r.previous_revision = prev_rev;
        r.target_revision = tgt_rev;
        r.error = std::move(msg);
        return r;
    };
    if (options_.read_only) return make_err(Status::access_denied, "read-only workspace");

    const auto params_json = build_request_params_json("restore", options_.branch, target, "", std::nullopt);
    RestoreResult result;
    result.status = Status::ok;
    result.branch = options_.branch;
    const auto utc = core::current_utc_ns();
    const std::optional<std::string> opt_req =
        request_id.empty() ? std::nullopt : std::optional<std::string>(request_id);

    {
        TxGuard tx(db_);
        if (!request_id.empty()) {
            if (const auto prev = find_management_request_locked(request_id)) {
                const auto& [op, branch, stored_params, res_json] = *prev;
                if (op != "restore" || branch != options_.branch || stored_params != params_json) {
                    return make_err(Status::conflict, "request_id reused with different restore parameters");
                }
                const auto parsed = json::Value::parse(res_json);
                if (!parsed || !parsed->is_object() || !parsed->get("status") ||
                    !parsed->get("new_revision") || !parsed->get("target_revision")) {
                    return make_err(Status::io_error, "corrupt management_requests payload");
                }
                result.committed = true;
                result.idempotent_replay = true;
                result.previous_revision = parsed->get("previous_revision")
                                               ? parsed->get("previous_revision")->as_uint64()
                                               : 0;
                result.target_revision = parsed->get("target_revision")->as_uint64();
                result.new_revision = parsed->get("new_revision")->as_uint64();
                result.sequence = parsed->get("sequence") ? parsed->get("sequence")->as_uint64() : 0;
                result.event_id = parsed->get("event_id") ? parsed->get("event_id")->as_uint64() : 0;
                result.durable = is_durable_storage();
                if (const auto* ft = parsed->get("file_transitions"); ft && ft->is_array()) {
                    for (const auto& item : ft->as_array()) {
                        if (!item.is_object()) continue;
                        RestoredFileTransition tr;
                        tr.file_id = item.get("file_id") ? item.get("file_id")->as_uint64() : 0;
                        tr.path = item.get("path") ? item.get("path")->as_string() : "";
                        tr.before_version = item.get("before_version") ? item.get("before_version")->as_string() : "";
                        tr.after_version = item.get("after_version") ? item.get("after_version")->as_string() : "";
                        tr.after_sha256 = item.get("after_sha256") ? item.get("after_sha256")->as_string() : "";
                        result.file_transitions.push_back(std::move(tr));
                    }
                }
                tx.commit();
                const bool wal_ok = checkpoint_wal_full_locked();
                result.wal_checkpointed = wal_ok;
                result.durability_level = durability_label(wal_ok);
                return result;
            }
        }

        if (!handles_.empty()) {
            return make_err(Status::conflict,
                            "busy: active handles exist (" + std::to_string(handles_.size()) + ")",
                            expected_head_revision_);
        }

        const auto target_rev = resolve_target_locked(target, options_.branch);
        if (!target_rev) {
            return make_err(Status::not_found, "target not found: " + target, expected_head_revision_);
        }
        const auto target_tree_opt = reconstruct_tree_locked(*target_rev);
        if (!target_tree_opt) {
            return make_err(Status::not_found, "could not reconstruct target revision",
                            expected_head_revision_, *target_rev);
        }
        auto target_tree = *target_tree_opt;

        // Validate reconstructed historical tree integrity BEFORE mutating anything!
        std::string tree_err;
        if (!validate_tree_for_commit_locked(target_tree, &tree_err)) {
            return make_err(Status::io_error, tree_err, expected_head_revision_, *target_rev);
        }

        // Verify restored tree fits configured capacity (fixes P1-6).
        std::size_t restored_alloc = 0;
        for (const auto& [k, entry] : target_tree) {
            (void)k;
            if (entry.allocated > options_.capacity - restored_alloc) {
                return make_err(Status::io_error, "target tree exceeds workspace capacity",
                                expected_head_revision_, *target_rev);
            }
            restored_alloc += static_cast<std::size_t>(entry.allocated);
        }

        std::map<std::string, FileSnapshotEntry> current_tree;
        {
            StmtGuard cur(prepare_stmt(
                db_, "SELECT path_key, path, file_id, is_directory, file_revision, content_sha256, "
                     "size, allocated, attributes, created_ft, accessed_ft, written_ft, changed_ft "
                     "FROM branch_entries WHERE branch = ?;"));
            bind_text(cur.stmt, 1, options_.branch);
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(cur.stmt)) == SQLITE_ROW) {
                FileSnapshotEntry e;
                const auto key = col_text(cur.stmt, 0);
                e.path = col_text(cur.stmt, 1);
                e.file_id = static_cast<FileId>(sqlite3_column_int64(cur.stmt, 2));
                e.is_directory = sqlite3_column_int(cur.stmt, 3) != 0;
                e.file_revision = static_cast<std::uint64_t>(sqlite3_column_int64(cur.stmt, 4));
                e.version = version_string(e.file_revision);
                e.content_sha256 = col_text(cur.stmt, 5);
                e.size = static_cast<std::uint64_t>(sqlite3_column_int64(cur.stmt, 6));
                e.allocated = static_cast<std::uint64_t>(sqlite3_column_int64(cur.stmt, 7));
                e.attributes = static_cast<std::uint32_t>(sqlite3_column_int64(cur.stmt, 8));
                e.times.created = static_cast<std::uint64_t>(sqlite3_column_int64(cur.stmt, 9));
                e.times.accessed = static_cast<std::uint64_t>(sqlite3_column_int64(cur.stmt, 10));
                e.times.written = static_cast<std::uint64_t>(sqlite3_column_int64(cur.stmt, 11));
                e.times.changed = static_cast<std::uint64_t>(sqlite3_column_int64(cur.stmt, 12));
                current_tree.emplace(key, std::move(e));
            }
            assert_scan_done(db_, rc, "restore load current_tree");
        }

        const auto cur_head = branch_head_locked(options_.branch);
        assert_expected_head_locked(cur_head);
        result.previous_revision = cur_head;
        result.target_revision = *target_rev;
        result.sequence = next_sequence_locked();
        result.durable = is_durable_storage();
        result.committed = true;
        result.durability_level = durability_label(false);
        result.new_revision = insert_revision_locked(
            result.previous_revision, options_.branch, "restore", result.sequence, utc, actor,
            "restore to " + target + " (r" + std::to_string(*target_rev) + ")", opt_req);

        for (const auto& [k, cur_entry] : current_tree) {
            if (!target_tree.contains(k)) {
                delete_branch_entry_locked(options_.branch, k);
                insert_revision_change_locked(result.new_revision, "delete", cur_entry);
            }
        }

        for (auto& [k, tgt_entry] : target_tree) {
            const auto cur_it = current_tree.find(k);
            const bool content_same =
                cur_it != current_tree.end() &&
                cur_it->second.file_id == tgt_entry.file_id &&
                cur_it->second.is_directory == tgt_entry.is_directory &&
                cur_it->second.content_sha256 == tgt_entry.content_sha256 &&
                cur_it->second.size == tgt_entry.size;
            const bool meta_same =
                content_same &&
                cur_it->second.path == tgt_entry.path &&
                cur_it->second.allocated == tgt_entry.allocated &&
                cur_it->second.attributes == tgt_entry.attributes &&
                cur_it->second.times.created == tgt_entry.times.created &&
                cur_it->second.times.accessed == tgt_entry.times.accessed &&
                cur_it->second.times.written == tgt_entry.times.written &&
                cur_it->second.times.changed == tgt_entry.times.changed;
            if (meta_same) {
                tgt_entry.file_revision = cur_it->second.file_revision;
                tgt_entry.version = version_string(tgt_entry.file_revision);
                continue;
            }
            if (content_same) {
                tgt_entry.file_revision = cur_it->second.file_revision;
                tgt_entry.version = version_string(tgt_entry.file_revision);
                upsert_branch_entry_locked(options_.branch, tgt_entry);
                insert_revision_change_locked(result.new_revision, "modify", tgt_entry);
                continue;
            }
            const std::string before_ver =
                (cur_it != current_tree.end() && cur_it->second.file_id == tgt_entry.file_id)
                    ? cur_it->second.version
                    : "";
            if (!k.empty()) {
                const auto prev_max = max_file_revision_locked(options_.branch, tgt_entry.file_id);
                tgt_entry.file_revision = (std::max)(prev_max, tgt_entry.file_revision) + 1;
                tgt_entry.version = version_string(tgt_entry.file_revision);
                insert_file_version_locked(options_.branch, result.new_revision, tgt_entry, utc);
                if (!tgt_entry.is_directory) {
                    result.file_transitions.push_back(
                        {tgt_entry.file_id, tgt_entry.path, before_ver, tgt_entry.version,
                         tgt_entry.content_sha256});
                }
            }
            upsert_branch_entry_locked(options_.branch, tgt_entry);
            insert_revision_change_locked(result.new_revision,
                                          cur_it == current_tree.end() ? "add" : "modify",
                                          tgt_entry);
        }

        advance_branch_head_locked(options_.branch, result.new_revision, true);
        result.event_id = insert_event_locked(
            result.sequence, utc, options_.branch, result.new_revision, "restore", 0, 0,
            target, "r" + std::to_string(*target_rev), 0, result.previous_revision,
            result.new_revision, "r" + std::to_string(result.previous_revision),
            "r" + std::to_string(result.new_revision), "", "", "SUCCESS", actor,
            "backend_exact", opt_req);

        if (!request_id.empty()) {
            save_management_request_locked(request_id, "restore", options_.branch, params_json,
                                           "ok", core::to_json(result).dump(), result.event_id, utc);
        }
        trigger_fault(FaultPoint::before_commit, "restore");
        tx.commit();
    }

    load_branch_state_locked();
    trigger_fault(FaultPoint::after_commit_before_reply, "restore");
    const bool wal_ok = checkpoint_wal_full_locked();
    result.wal_checkpointed = wal_ok;
    result.durability_level = durability_label(wal_ok);
    trigger_fault(FaultPoint::after_durable_confirm, "restore");
    return result;
}

ForkResult SqliteWorkspace::fork_branch(const std::string& target,
                                        const std::string& new_branch,
                                        const std::string& request_id,
                                        const Actor& actor,
                                        const std::optional<std::string>& git_head) {
    std::lock_guard lock(mutex_);
    auto make_err = [&](Status st, std::string msg, std::string src_b = "", std::uint64_t src_r = 0) {
        ForkResult r;
        r.status = st;
        r.source_branch = std::move(src_b);
        r.source_revision = src_r;
        r.new_branch = new_branch;
        r.error = std::move(msg);
        return r;
    };
    if (options_.read_only) return make_err(Status::access_denied, "read-only workspace");
    if (new_branch.empty()) return make_err(Status::access_denied, "new branch name cannot be empty");

    const auto params_json =
        build_request_params_json("fork", options_.branch, target, new_branch, git_head);
    ForkResult result;
    result.status = Status::ok;
    result.new_branch = new_branch;
    const auto utc = core::current_utc_ns();
    const std::optional<std::string> opt_req =
        request_id.empty() ? std::nullopt : std::optional<std::string>(request_id);

    {
        TxGuard tx(db_);
        if (!request_id.empty()) {
            if (const auto prev = find_management_request_locked(request_id)) {
                const auto& [op, branch, stored_params, res_json] = *prev;
                if (op != "fork" || branch != options_.branch || stored_params != params_json) {
                    return make_err(Status::conflict, "request_id reused with different fork parameters");
                }
                const auto parsed = json::Value::parse(res_json);
                if (!parsed || !parsed->is_object() || !parsed->get("status") ||
                    !parsed->get("new_branch") || !parsed->get("new_head_revision")) {
                    return make_err(Status::io_error, "corrupt management_requests payload");
                }
                result.committed = true;
                result.idempotent_replay = true;
                result.source_branch = parsed->get("source_branch")
                                           ? parsed->get("source_branch")->as_string()
                                           : branch;
                result.source_revision = parsed->get("source_revision")
                                             ? parsed->get("source_revision")->as_uint64()
                                             : 0;
                result.new_head_revision = parsed->get("new_head_revision")->as_uint64();
                result.copied_entries = parsed->get("copied_entries")
                                            ? parsed->get("copied_entries")->as_uint64()
                                            : 0;
                result.copy_cost_ns = parsed->get("copy_cost_ns")
                                          ? parsed->get("copy_cost_ns")->as_uint64()
                                          : 0;
                result.durable = is_durable_storage();
                tx.commit();
                const bool wal_ok = checkpoint_wal_full_locked();
                result.wal_checkpointed = wal_ok;
                result.durability_level = durability_label(wal_ok);
                return result;
            }
        }

        if (branch_exists_locked(new_branch)) {
            return make_err(Status::conflict, "branch already exists: " + new_branch);
        }

        const auto source_rev = resolve_target_locked(target, options_.branch);
        if (!source_rev) {
            return make_err(Status::not_found, "fork source target not found: " + target);
        }
        const auto source_branch = revision_branch_locked(*source_rev).value_or(options_.branch);

        const auto copy_start = std::chrono::steady_clock::now();
        const auto tree_opt = reconstruct_tree_locked(*source_rev);
        if (!tree_opt) {
            return make_err(Status::not_found, "could not reconstruct source tree", source_branch, *source_rev);
        }
        const auto& tree = *tree_opt;

        std::string tree_err;
        if (!validate_tree_for_commit_locked(tree, &tree_err)) {
            return make_err(Status::io_error, tree_err, source_branch, *source_rev);
        }

        result.source_branch = source_branch;
        result.source_revision = *source_rev;
        result.copied_entries = tree.size();
        result.durable = is_durable_storage();
        result.committed = true;
        result.durability_level = durability_label(false);

        const auto seq = next_sequence_locked();
        result.new_head_revision = insert_revision_locked(
            *source_rev, new_branch, "fork", seq, utc, actor,
            "fork " + new_branch + " from " + target + " (r" + std::to_string(*source_rev) + ")",
            opt_req);

        {
            StmtGuard ins(prepare_stmt(
                db_, "INSERT INTO branches(name, head_revision, parent_branch, fork_revision, "
                     "revs_since_snapshot, created_utc_ns, git_head) VALUES(?, ?, ?, ?, 0, ?, ?);"));
            bind_text(ins.stmt, 1, new_branch);
            sqlite3_bind_int64(ins.stmt, 2, static_cast<sqlite3_int64>(result.new_head_revision));
            bind_text(ins.stmt, 3, source_branch);
            sqlite3_bind_int64(ins.stmt, 4, static_cast<sqlite3_int64>(*source_rev));
            sqlite3_bind_int64(ins.stmt, 5, utc);
            bind_opt_text(ins.stmt, 6, git_head);
            step_done(db_, ins.stmt);
        }

        for (const auto& [k, entry] : tree) {
            (void)k;
            upsert_branch_entry_locked(new_branch, entry);
            insert_file_version_locked(new_branch, result.new_head_revision, entry, utc);
        }
        save_snapshot_entries_locked(result.new_head_revision, tree);

        result.copy_cost_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - copy_start)
                .count());

        const auto event_id = insert_event_locked(
            seq, utc, new_branch, result.new_head_revision, "fork", 0, 0,
            source_branch, new_branch, 0, *source_rev, result.copied_entries,
            "r" + std::to_string(*source_rev), "r" + std::to_string(result.new_head_revision),
            "", "", "SUCCESS", actor, "backend_exact", opt_req);

        if (!request_id.empty()) {
            save_management_request_locked(request_id, "fork", options_.branch, params_json,
                                           "ok", core::to_json(result).dump(), event_id, utc);
        }
        trigger_fault(FaultPoint::before_commit, "fork");
        tx.commit();
    }

    trigger_fault(FaultPoint::after_commit_before_reply, "fork");
    const bool wal_ok = checkpoint_wal_full_locked();
    result.wal_checkpointed = wal_ok;
    result.durability_level = durability_label(wal_ok);
    trigger_fault(FaultPoint::after_durable_confirm, "fork");
    return result;
}

// ============================================================================
// ReadSet & Derived Knowledge (fixes P1-12)
// ============================================================================

std::vector<ReadSetEntry> SqliteWorkspace::query_readset(const std::optional<std::string>& session,
                                                         const std::optional<std::string>& task_id,
                                                         const std::optional<std::string>& branch) {
    std::lock_guard lock(mutex_);
    std::vector<ReadSetEntry> out;
    std::string sql =
        "SELECT read_id, session, task_id, event_id, event_sequence, branch, file_id, path, "
        "file_version, content_sha256, offset, length, file_size, observation_level, "
        "actor_tool, actor_pid, actor_evidence, utc_time_ns FROM readset WHERE 1=1 ";
    if (session) sql += "AND session = ? ";
    if (task_id) sql += "AND task_id = ? ";
    if (branch) sql += "AND branch = ? ";
    sql += "ORDER BY read_id ASC;";

    StmtGuard stmt(prepare_stmt(db_, sql.c_str()));
    int idx = 1;
    if (session) bind_text(stmt.stmt, idx++, *session);
    if (task_id) bind_text(stmt.stmt, idx++, *task_id);
    if (branch) bind_text(stmt.stmt, idx++, *branch);

    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
        ReadSetEntry e;
        e.read_id = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 0));
        e.session = col_text(stmt.stmt, 1);
        e.task_id = col_text(stmt.stmt, 2);
        e.event_id = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 3));
        e.event_sequence = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 4));
        e.branch = col_text(stmt.stmt, 5);
        e.file_id = static_cast<FileId>(sqlite3_column_int64(stmt.stmt, 6));
        e.path = col_text(stmt.stmt, 7);
        e.file_version = col_text(stmt.stmt, 8);
        e.content_sha256 = col_text(stmt.stmt, 9);
        e.offset = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 10));
        e.length = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 11));
        e.file_size = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 12));
        e.observation_level = col_text(stmt.stmt, 13);
        e.tool = col_text(stmt.stmt, 14);
        e.pid = col_opt_u32(stmt.stmt, 15);
        e.evidence = col_text(stmt.stmt, 16);
        e.utc_time_ns = sqlite3_column_int64(stmt.stmt, 17);
        out.push_back(std::move(e));
    }
    assert_scan_done(db_, rc, "query_readset");
    return out;
}

Status SqliteWorkspace::record_explicit_read(const std::string& session,
                                             const std::string& task_id,
                                             FileId file_id,
                                             const std::string& path,
                                             const std::string& file_version,
                                             const std::string& content_sha256,
                                             std::uint64_t offset,
                                             std::uint64_t length,
                                             std::uint64_t file_size,
                                             const std::string& observation_level,
                                             const Actor& actor) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) return Status::access_denied;
    if (length == 0 || content_sha256.empty() || file_version.size() < 2 || file_version[0] != 'v' ||
        !is_valid_observation_level(observation_level)) {
        return Status::access_denied;
    }
    const auto norm_path = core::normalize_utf8_relpath(path);
    const auto wide = core::utf8_to_wide(norm_path);
    if (!wide || !core::validate_relative_wide_path(*wide, false)) {
        return Status::access_denied;
    }
    const std::string_view digits = std::string_view(file_version).substr(1);
    if (!std::all_of(digits.begin(), digits.end(), [](unsigned char c) { return c >= '0' && c <= '9'; })) {
        return Status::access_denied;
    }
    const auto fver_num = std::stoull(std::string(digits));

    // Validate (branch, file_id, file_revision, path, content_sha256, range) against file_versions.
    {
        StmtGuard fv(prepare_stmt(
            db_, "SELECT path, content_sha256, size FROM file_versions "
                 "WHERE branch = ? AND file_id = ? AND file_revision = ? AND is_directory = 0;"));
        bind_text(fv.stmt, 1, options_.branch);
        sqlite3_bind_int64(fv.stmt, 2, static_cast<sqlite3_int64>(file_id));
        sqlite3_bind_int64(fv.stmt, 3, static_cast<sqlite3_int64>(fver_num));
        if (sqlite3_step(fv.stmt) != SQLITE_ROW) return Status::not_found;
        const auto stored_path = col_text(fv.stmt, 0);
        const auto stored_sha = col_text(fv.stmt, 1);
        const auto stored_size = static_cast<std::uint64_t>(sqlite3_column_int64(fv.stmt, 2));
        if (core::make_path_key_utf8(stored_path) != core::make_path_key_utf8(norm_path) ||
            stored_sha != content_sha256 || file_size != stored_size ||
            offset > stored_size || length > stored_size - offset) {
            return Status::access_denied;
        }
    }

    const auto utc = core::current_utc_ns();
    Actor eff = actor;
    if (eff.session.empty()) eff.session = session;

    TxGuard tx(db_);
    const auto seq = next_sequence_locked();
    const auto event_id = insert_event_locked(
        seq, utc, options_.branch, std::nullopt, "read_explicit", file_id, 0,
        norm_path, "", 0, offset, length, file_version, file_version,
        content_sha256, content_sha256, "SUCCESS", eff, observation_level, std::nullopt);
    insert_readset_locked(session, task_id, event_id, seq, options_.branch, file_id,
                          norm_path, file_version, content_sha256, offset, length,
                          file_size, observation_level, eff, utc);
    tx.commit();
    return Status::ok;
}

Status SqliteWorkspace::record_knowledge(const KnowledgeInput& input, KnowledgeRecord* out_record) {
    std::lock_guard lock(mutex_);
    if (options_.read_only) return Status::access_denied;
    if (input.knowledge_id.empty()) return Status::access_denied;
    const std::string branch = input.branch.empty() ? options_.branch : input.branch;

    // Run freezing + insertion inside ONE atomic transaction (fixes P1-12).
    TxGuard tx(db_);
    if (!branch_exists_locked(branch)) return Status::not_found;
    {
        StmtGuard chk(prepare_stmt(db_, "SELECT 1 FROM knowledge_entries WHERE knowledge_id = ?;"));
        bind_text(chk.stmt, 1, input.knowledge_id);
        if (sqlite3_step(chk.stmt) == SQLITE_ROW) return Status::conflict;
    }

    KnowledgeRecord rec;
    rec.knowledge_id = input.knowledge_id;
    rec.kind = input.kind.empty() ? "test_report" : input.kind;
    rec.session = input.session;
    rec.task_id = input.task_id;
    rec.branch = branch;
    rec.created_revision = branch_head_locked(branch);
    {
        StmtGuard wm(prepare_stmt(
            db_, "SELECT COALESCE(MAX(event_id), 0) FROM events WHERE branch = ?;"));
        bind_text(wm.stmt, 1, branch);
        if (sqlite3_step(wm.stmt) == SQLITE_ROW) {
            rec.watermark_event_id = static_cast<std::uint64_t>(sqlite3_column_int64(wm.stmt, 0));
        }
    }
    rec.command = input.command;
    rec.tool_version = input.tool_version;
    rec.exit_code = input.exit_code;
    rec.summary = input.summary;
    rec.coverage_complete = input.coverage_complete;
    rec.coverage_note = input.coverage_note;
    rec.utc_time_ns = core::current_utc_ns();

    if (!input.explicit_dependencies.empty()) {
        rec.dependencies = input.explicit_dependencies;
        for (auto& d : rec.dependencies) {
            if (!is_valid_observation_level(d.observation_level) ||
                d.file_version.size() < 2 || d.file_version[0] != 'v') {
                return Status::access_denied;
            }
            const std::string_view digits = std::string_view(d.file_version).substr(1);
            if (!std::all_of(digits.begin(), digits.end(),
                             [](unsigned char c) { return c >= '0' && c <= '9'; })) {
                return Status::access_denied;
            }
            const auto fver_num = std::stoull(std::string(digits));
            StmtGuard fv(prepare_stmt(
                db_, "SELECT content_sha256, size FROM file_versions "
                     "WHERE branch = ? AND file_id = ? AND file_revision = ? AND is_directory = 0;"));
            bind_text(fv.stmt, 1, branch);
            sqlite3_bind_int64(fv.stmt, 2, static_cast<sqlite3_int64>(d.file_id));
            sqlite3_bind_int64(fv.stmt, 3, static_cast<sqlite3_int64>(fver_num));
            if (sqlite3_step(fv.stmt) != SQLITE_ROW) return Status::not_found;
            const auto stored_sha = col_text(fv.stmt, 0);
            const auto stored_size = static_cast<std::uint64_t>(sqlite3_column_int64(fv.stmt, 1));
            if (stored_sha != d.content_sha256 ||
                (d.file_size != 0 && d.file_size != stored_size) ||
                d.observed_bytes > stored_size) {
                return Status::access_denied;
            }
            d.file_size = stored_size;
            if (d.observed_versions.empty()) {
                d.observed_versions.push_back(d.file_version + "@" + d.content_sha256.substr(0, 12));
            }
            if (d.version_byte_traces.empty()) {
                d.version_byte_traces.emplace_back(d.file_version + "@" + d.content_sha256.substr(0, 12),
                                                   d.observed_bytes);
            }
            if (d.observation_level != "backend_exact" && d.observation_level != "explicit_adapter") {
                rec.coverage_complete = false;
                if (rec.coverage_note.empty()) {
                    rec.coverage_note = "dependency observation level is " + d.observation_level;
                }
            }
        }
    } else {
        std::string sql =
            "SELECT file_id, path, file_version, content_sha256, offset, length, file_size, "
            "observation_level FROM readset WHERE branch = ? AND session = ? AND event_id <= ? ";
        if (!input.task_id.empty()) sql += "AND task_id = ? ";
        sql += "ORDER BY read_id ASC;";

        StmtGuard stmt(prepare_stmt(db_, sql.c_str()));
        bind_text(stmt.stmt, 1, branch);
        bind_text(stmt.stmt, 2, input.session);
        sqlite3_bind_int64(stmt.stmt, 3, static_cast<sqlite3_int64>(rec.watermark_event_id));
        if (!input.task_id.empty()) bind_text(stmt.stmt, 4, input.task_id);

        struct VersionKey {
            std::string file_version;
            std::string content_sha256;
            bool operator<(const VersionKey& o) const {
                return std::tie(file_version, content_sha256) < std::tie(o.file_version, o.content_sha256);
            }
        };
        struct Agg {
            KnowledgeDependency dep;
            std::vector<VersionKey> ordered_keys;
            std::map<VersionKey, std::vector<std::pair<std::uint64_t, std::uint64_t>>> per_ver_intervals;
            VersionKey last_key;
        };
        std::map<FileId, Agg> grouped;
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
            const auto fid = static_cast<FileId>(sqlite3_column_int64(stmt.stmt, 0));
            const auto path = col_text(stmt.stmt, 1);
            const auto fver = col_text(stmt.stmt, 2);
            const auto sha = col_text(stmt.stmt, 3);
            const auto off = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 4));
            const auto len = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 5));
            const auto fsize = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 6));
            const auto obs = col_text(stmt.stmt, 7);

            auto& agg = grouped[fid];
            if (agg.dep.file_id == 0) {
                agg.dep.file_id = fid;
                agg.dep.observation_level = obs;
            }
            agg.dep.path = path;
            agg.dep.file_version = fver;
            agg.dep.content_sha256 = sha;
            agg.dep.file_size = fsize;
            VersionKey vk{fver, sha};
            agg.last_key = vk;
            if (!agg.per_ver_intervals.contains(vk)) {
                agg.ordered_keys.push_back(vk);
            }
            if (len > 0) {
                const auto clamped_end = (std::min)(off + len, fsize);
                if (clamped_end > off) {
                    agg.per_ver_intervals[vk].emplace_back(off, clamped_end);
                }
            }
            if (obs != "backend_exact" && obs != "explicit_adapter") {
                agg.dep.observation_level = obs;
                rec.coverage_complete = false;
                if (rec.coverage_note.empty()) {
                    rec.coverage_note = "observed via non-exact level (" + obs + ") for " + path;
                }
            }
        }
        assert_scan_done(db_, rc, "record_knowledge readset");

        if (grouped.empty()) {
            rec.coverage_complete = false;
            if (rec.coverage_note.empty()) {
                rec.coverage_note = "no ReadSet entries recorded for session '" + input.session + "'";
            }
        } else {
            for (auto& [fid, agg] : grouped) {
                (void)fid;
                // Compute interval union STRICTLY per (file_version, content_sha256) so observed_bytes
                // NEVER blends offsets from a different version or exceeds listed file_size!
                agg.dep.mixed_versions = agg.per_ver_intervals.size() > 1;
                for (const auto& vk : agg.ordered_keys) {
                    const auto label = vk.file_version + "@" + vk.content_sha256.substr(0, 12);
                    const auto vbytes = merged_interval_bytes(agg.per_ver_intervals[vk]);
                    agg.dep.observed_versions.push_back(label);
                    agg.dep.version_byte_traces.emplace_back(label, vbytes);
                }
                agg.dep.observed_bytes = merged_interval_bytes(agg.per_ver_intervals[agg.last_key]);
                rec.dependencies.push_back(std::move(agg.dep));
            }
        }
    }

    {
        StmtGuard ins(prepare_stmt(
            db_, "INSERT INTO knowledge_entries(knowledge_id, kind, session, task_id, branch, "
                 "created_revision, watermark_event_id, command, tool_version, exit_code, summary, "
                 "coverage_complete, coverage_note, utc_time_ns) "
                 "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);"));
        bind_text(ins.stmt, 1, rec.knowledge_id);
        bind_text(ins.stmt, 2, rec.kind);
        bind_text(ins.stmt, 3, rec.session);
        bind_text(ins.stmt, 4, rec.task_id);
        bind_text(ins.stmt, 5, rec.branch);
        sqlite3_bind_int64(ins.stmt, 6, static_cast<sqlite3_int64>(rec.created_revision));
        sqlite3_bind_int64(ins.stmt, 7, static_cast<sqlite3_int64>(rec.watermark_event_id));
        bind_text(ins.stmt, 8, rec.command);
        bind_text(ins.stmt, 9, rec.tool_version);
        sqlite3_bind_int(ins.stmt, 10, rec.exit_code);
        bind_text(ins.stmt, 11, rec.summary);
        sqlite3_bind_int(ins.stmt, 12, rec.coverage_complete ? 1 : 0);
        bind_text(ins.stmt, 13, rec.coverage_note);
        sqlite3_bind_int64(ins.stmt, 14, rec.utc_time_ns);
        step_done(db_, ins.stmt);
    }

    StmtGuard dep_stmt(prepare_stmt(
        db_, "INSERT INTO knowledge_dependencies(knowledge_id, file_id, path, file_version, "
             "content_sha256, observed_bytes, file_size, observation_level, mixed_versions, "
             "observed_versions_json, version_byte_traces_json) "
             "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);"));
    for (const auto& d : rec.dependencies) {
        sqlite3_reset(dep_stmt.stmt);
        sqlite3_clear_bindings(dep_stmt.stmt);
        bind_text(dep_stmt.stmt, 1, rec.knowledge_id);
        sqlite3_bind_int64(dep_stmt.stmt, 2, static_cast<sqlite3_int64>(d.file_id));
        bind_text(dep_stmt.stmt, 3, core::normalize_utf8_relpath(d.path));
        bind_text(dep_stmt.stmt, 4, d.file_version);
        bind_text(dep_stmt.stmt, 5, d.content_sha256);
        sqlite3_bind_int64(dep_stmt.stmt, 6, static_cast<sqlite3_int64>(d.observed_bytes));
        sqlite3_bind_int64(dep_stmt.stmt, 7, static_cast<sqlite3_int64>(d.file_size));
        bind_text(dep_stmt.stmt, 8, d.observation_level);
        sqlite3_bind_int(dep_stmt.stmt, 9, d.mixed_versions ? 1 : 0);
        auto arr = json::Value::array();
        for (const auto& v : d.observed_versions) arr.push_back(v);
        bind_text(dep_stmt.stmt, 10, arr.dump());
        auto tarr = json::Value::array();
        for (const auto& [vk, vb] : d.version_byte_traces) {
            auto o = json::Value::object();
            o.set("version", vk);
            o.set("observed_bytes", vb);
            tarr.push_back(std::move(o));
        }
        bind_text(dep_stmt.stmt, 11, tarr.dump());
        step_done(db_, dep_stmt.stmt);
    }

    const auto seq = next_sequence_locked();
    Actor actor{rec.session, {}, {}, rec.tool_version, Evidence::unknown};
    insert_event_locked(seq, rec.utc_time_ns, rec.branch, rec.created_revision,
                        "knowledge_record", 0, 0, rec.knowledge_id, rec.kind, 0, 0,
                        rec.dependencies.size(), "", "", "", "", "SUCCESS", actor,
                        rec.coverage_complete ? "backend_exact" : "incomplete_coverage",
                        std::nullopt);
    tx.commit();

    if (out_record) *out_record = std::move(rec);
    return Status::ok;
}

KnowledgeEvaluation SqliteWorkspace::evaluate_knowledge(
    const std::string& knowledge_id, const std::optional<std::string>& target_branch) {
    std::lock_guard lock(mutex_);
    KnowledgeEvaluation eval;
    eval.status = Status::not_found;

    // Single consistent read snapshot across record, target_revision, and branch_entries (fixes P1-12).
    TxGuard read_tx(db_, "BEGIN DEFERRED;");

    {
        StmtGuard stmt(prepare_stmt(
            db_, "SELECT knowledge_id, kind, session, task_id, branch, created_revision, "
                 "watermark_event_id, command, tool_version, exit_code, summary, coverage_complete, "
                 "coverage_note, utc_time_ns FROM knowledge_entries WHERE knowledge_id = ?;"));
        bind_text(stmt.stmt, 1, knowledge_id);
        if (sqlite3_step(stmt.stmt) != SQLITE_ROW) {
            eval.error = "knowledge entry not found: " + knowledge_id;
            return eval;
        }
        eval.record.knowledge_id = col_text(stmt.stmt, 0);
        eval.record.kind = col_text(stmt.stmt, 1);
        eval.record.session = col_text(stmt.stmt, 2);
        eval.record.task_id = col_text(stmt.stmt, 3);
        eval.record.branch = col_text(stmt.stmt, 4);
        eval.record.created_revision = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 5));
        eval.record.watermark_event_id = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 6));
        eval.record.command = col_text(stmt.stmt, 7);
        eval.record.tool_version = col_text(stmt.stmt, 8);
        eval.record.exit_code = sqlite3_column_int(stmt.stmt, 9);
        eval.record.summary = col_text(stmt.stmt, 10);
        eval.record.coverage_complete = sqlite3_column_int(stmt.stmt, 11) != 0;
        eval.record.coverage_note = col_text(stmt.stmt, 12);
        eval.record.utc_time_ns = sqlite3_column_int64(stmt.stmt, 13);
    }

    {
        StmtGuard deps(prepare_stmt(
            db_, "SELECT file_id, path, file_version, content_sha256, observed_bytes, file_size, "
                 "observation_level, mixed_versions, observed_versions_json, version_byte_traces_json "
                 "FROM knowledge_dependencies WHERE knowledge_id = ? ORDER BY id ASC;"));
        bind_text(deps.stmt, 1, knowledge_id);
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(deps.stmt)) == SQLITE_ROW) {
            KnowledgeDependency d;
            d.file_id = static_cast<FileId>(sqlite3_column_int64(deps.stmt, 0));
            d.path = col_text(deps.stmt, 1);
            d.file_version = col_text(deps.stmt, 2);
            d.content_sha256 = col_text(deps.stmt, 3);
            d.observed_bytes = static_cast<std::uint64_t>(sqlite3_column_int64(deps.stmt, 4));
            d.file_size = static_cast<std::uint64_t>(sqlite3_column_int64(deps.stmt, 5));
            d.observation_level = col_text(deps.stmt, 6);
            d.mixed_versions = sqlite3_column_int(deps.stmt, 7) != 0;
            if (const auto parsed = json::Value::parse(col_text(deps.stmt, 8));
                parsed && parsed->is_array()) {
                for (const auto& item : parsed->as_array()) {
                    if (item.is_string()) d.observed_versions.push_back(item.as_string());
                }
            }
            if (const auto parsed = json::Value::parse(col_text(deps.stmt, 9));
                parsed && parsed->is_array()) {
                for (const auto& item : parsed->as_array()) {
                    if (item.is_object() && item.get("version") && item.get("observed_bytes")) {
                        d.version_byte_traces.emplace_back(item.get("version")->as_string(),
                                                           item.get("observed_bytes")->as_uint64());
                    }
                }
            }
            if (d.mixed_versions) eval.mixed_version_paths.push_back(d.path);
            eval.record.dependencies.push_back(std::move(d));
        }
        assert_scan_done(db_, rc, "evaluate_knowledge deps");
    }

    eval.status = Status::ok;
    eval.target_branch = target_branch.value_or(eval.record.branch);
    eval.coverage_note = eval.record.coverage_note;

    if (!branch_exists_locked(eval.target_branch)) {
        eval.state = FreshnessState::stale;
        eval.state_label = core::freshness_to_zh_label(eval.state);
        eval.changes.push_back({0, "", "branch_missing", "", "", "", "", 0, ""});
        return eval;
    }

    eval.target_revision = branch_head_locked(eval.target_branch);

    struct CurrentEntry {
        FileId file_id = 0;
        std::string path;
        std::uint64_t file_revision = 0;
        std::string content_sha256;
    };
    std::unordered_map<std::string, CurrentEntry> by_path;
    std::unordered_map<FileId, CurrentEntry> by_id;
    {
        StmtGuard stmt(prepare_stmt(
            db_, "SELECT path_key, path, file_id, file_revision, content_sha256 "
                 "FROM branch_entries WHERE branch = ? AND is_directory = 0;"));
        bind_text(stmt.stmt, 1, eval.target_branch);
        int rc = SQLITE_OK;
        while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
            CurrentEntry ce;
            const auto pkey = col_text(stmt.stmt, 0);
            ce.path = col_text(stmt.stmt, 1);
            ce.file_id = static_cast<FileId>(sqlite3_column_int64(stmt.stmt, 2));
            ce.file_revision = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 3));
            ce.content_sha256 = col_text(stmt.stmt, 4);
            by_path[pkey] = ce;
            by_id[ce.file_id] = std::move(ce);
        }
        assert_scan_done(db_, rc, "evaluate_knowledge branch_entries");
    }

    for (const auto& dep : eval.record.dependencies) {
        const auto pkey = core::make_path_key_utf8(core::normalize_utf8_relpath(dep.path));
        const auto pit = by_path.find(pkey);
        const auto iit = by_id.find(dep.file_id);

        if (pit == by_path.end()) {
            if (iit != by_id.end()) {
                DependencyChange c;
                c.file_id = dep.file_id;
                c.path = dep.path;
                c.reason = (iit->second.content_sha256 != dep.content_sha256)
                               ? "path_renamed_and_content_changed"
                               : "path_renamed";
                c.recorded_version = dep.file_version;
                c.current_version = version_string(iit->second.file_revision);
                c.recorded_sha256 = dep.content_sha256;
                c.current_sha256 = iit->second.content_sha256;
                c.current_file_id = iit->second.file_id;
                c.current_path = iit->second.path;
                eval.changes.push_back(std::move(c));
            } else {
                DependencyChange c;
                c.file_id = dep.file_id;
                c.path = dep.path;
                c.reason = "file_deleted";
                c.recorded_version = dep.file_version;
                c.recorded_sha256 = dep.content_sha256;
                eval.changes.push_back(std::move(c));
            }
        } else if (pit->second.file_id != dep.file_id) {
            DependencyChange c;
            c.file_id = dep.file_id;
            c.path = dep.path;
            c.reason = "file_replaced";
            c.recorded_version = dep.file_version;
            c.current_version = version_string(pit->second.file_revision);
            c.recorded_sha256 = dep.content_sha256;
            c.current_sha256 = pit->second.content_sha256;
            c.current_file_id = pit->second.file_id;
            c.current_path = pit->second.path;
            eval.changes.push_back(std::move(c));
        } else if (pit->second.content_sha256 != dep.content_sha256) {
            DependencyChange c;
            c.file_id = dep.file_id;
            c.path = dep.path;
            c.reason = "content_changed";
            c.recorded_version = dep.file_version;
            c.current_version = version_string(pit->second.file_revision);
            c.recorded_sha256 = dep.content_sha256;
            c.current_sha256 = pit->second.content_sha256;
            c.current_file_id = pit->second.file_id;
            c.current_path = pit->second.path;
            eval.changes.push_back(std::move(c));
        }
    }

    if (!eval.changes.empty()) eval.state = FreshnessState::stale;
    else if (!eval.mixed_version_paths.empty()) eval.state = FreshnessState::mixed_versions;
    else if (!eval.record.coverage_complete) eval.state = FreshnessState::incomplete_coverage;
    else eval.state = FreshnessState::fresh;
    eval.state_label = core::freshness_to_zh_label(eval.state);
    return eval;
}

std::vector<KnowledgeRecord> SqliteWorkspace::list_knowledge(
    const std::optional<std::string>& session) {
    std::lock_guard lock(mutex_);
    std::vector<KnowledgeRecord> out;
    std::string sql =
        "SELECT knowledge_id, kind, session, task_id, branch, created_revision, watermark_event_id, "
        "command, tool_version, exit_code, summary, coverage_complete, coverage_note, utc_time_ns "
        "FROM knowledge_entries ";
    if (session) sql += "WHERE session = ? ";
    sql += "ORDER BY utc_time_ns ASC, knowledge_id ASC;";
    StmtGuard stmt(prepare_stmt(db_, sql.c_str()));
    if (session) bind_text(stmt.stmt, 1, *session);
    int rc = SQLITE_OK;
    while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
        KnowledgeRecord rec;
        rec.knowledge_id = col_text(stmt.stmt, 0);
        rec.kind = col_text(stmt.stmt, 1);
        rec.session = col_text(stmt.stmt, 2);
        rec.task_id = col_text(stmt.stmt, 3);
        rec.branch = col_text(stmt.stmt, 4);
        rec.created_revision = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 5));
        rec.watermark_event_id = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 6));
        rec.command = col_text(stmt.stmt, 7);
        rec.tool_version = col_text(stmt.stmt, 8);
        rec.exit_code = sqlite3_column_int(stmt.stmt, 9);
        rec.summary = col_text(stmt.stmt, 10);
        rec.coverage_complete = sqlite3_column_int(stmt.stmt, 11) != 0;
        rec.coverage_note = col_text(stmt.stmt, 12);
        rec.utc_time_ns = sqlite3_column_int64(stmt.stmt, 13);
        out.push_back(std::move(rec));
    }
    assert_scan_done(db_, rc, "list_knowledge");
    return out;
}

// ============================================================================
// Comprehensive Single-Snapshot Integrity Verification (fixes P1-9)
// ============================================================================

VerifyReport SqliteWorkspace::verify_integrity() {
    std::lock_guard lock(mutex_);
    const auto start = std::chrono::steady_clock::now();
    VerifyReport rep;

    try {
        TxGuard snap_tx(db_, "BEGIN DEFERRED;");

        // 1. SQLite B-tree / page integrity check.
        {
            StmtGuard stmt(prepare_stmt(db_, "PRAGMA integrity_check;"));
            std::vector<std::string> rows;
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
                rows.push_back(col_text(stmt.stmt, 0));
            }
            assert_scan_done(db_, rc, "PRAGMA integrity_check");
            rep.sqlite_integrity_ok = (rows.size() == 1 && rows[0] == "ok");
            if (!rep.sqlite_integrity_ok) {
                for (const auto& r : rows) rep.errors.push_back("sqlite integrity_check: " + r);
            }
        }

        // 2. SQLite foreign key check.
        {
            StmtGuard stmt(prepare_stmt(db_, "PRAGMA foreign_key_check;"));
            int fk_errors = 0;
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
                ++fk_errors;
                ++rep.broken_references;
                rep.errors.push_back("foreign_key_check violation in table " + col_text(stmt.stmt, 0) +
                                     " rowid=" + std::to_string(sqlite3_column_int64(stmt.stmt, 1)));
            }
            assert_scan_done(db_, rc, "PRAGMA foreign_key_check");
            rep.foreign_keys_ok = (fk_errors == 0);
        }

        // 3. Recompute SHA-256 and check declared size for EVERY content object.
        std::unordered_map<std::string, std::uint64_t> valid_objects;
        {
            StmtGuard stmt(prepare_stmt(db_, "SELECT sha256, size, data FROM content_objects;"));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
                ++rep.objects_checked;
                const auto sha = col_text(stmt.stmt, 0);
                const auto declared_size = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 1));
                const auto* ptr = static_cast<const std::uint8_t*>(sqlite3_column_blob(stmt.stmt, 2));
                const auto actual_size = static_cast<std::uint64_t>(sqlite3_column_bytes(stmt.stmt, 2));
                if (actual_size != declared_size) {
                    ++rep.corrupt_objects;
                    rep.errors.push_back("content_object size mismatch: " + sha);
                    continue;
                }
                const auto computed = Sha256::hash_hex(ptr, static_cast<std::size_t>(actual_size));
                if (computed != sha) {
                    ++rep.corrupt_objects;
                    rep.errors.push_back("content_object sha256 mismatch: expected=" + sha +
                                         " actual=" + computed);
                    continue;
                }
                valid_objects.emplace(sha, declared_size);
            }
            assert_scan_done(db_, rc, "verify content_objects");
        }

        // 4. Verify ALL revisions (including unreachable) have valid parents & no cycles.
        std::unordered_map<std::uint64_t, std::optional<std::uint64_t>> rev_parents;
        {
            StmtGuard stmt(prepare_stmt(db_, "SELECT revision_id, parent_revision FROM revisions;"));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
                const auto rid = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 0));
                rev_parents[rid] = col_opt_u64(stmt.stmt, 1);
            }
            assert_scan_done(db_, rc, "verify revisions");
        }
        for (const auto& [rid, parent] : rev_parents) {
            ++rep.revisions_checked;
            std::unordered_set<std::uint64_t> seen;
            std::optional<std::uint64_t> cur = rid;
            while (cur) {
                if (!seen.insert(*cur).second) {
                    ++rep.broken_references;
                    rep.errors.push_back("cycle detected in revision parent chain at r" +
                                         std::to_string(*cur));
                    break;
                }
                const auto it = rev_parents.find(*cur);
                if (it == rev_parents.end()) {
                    ++rep.broken_references;
                    rep.errors.push_back("missing ancestor revision r" + std::to_string(*cur));
                    break;
                }
                cur = it->second;
            }
            (void)parent;
        }

        // 5. Verify EVERY branch's live `branch_entries` equals `reconstruct_tree(head_revision)`
        //    plus unique FileIds, valid parents, and valid paths!
        rep.branch_trees_consistent = true;
        {
            StmtGuard stmt(prepare_stmt(db_, "SELECT name, head_revision FROM branches;"));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
                ++rep.branches_checked;
                const auto bname = col_text(stmt.stmt, 0);
                const auto head = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 1));
                const auto recon = reconstruct_tree_locked(head);
                if (!recon) {
                    rep.branch_trees_consistent = false;
                    ++rep.broken_references;
                    rep.errors.push_back("cannot reconstruct head r" + std::to_string(head) +
                                         " for branch " + bname);
                    continue;
                }

                std::map<std::string, FileSnapshotEntry> live;
                std::unordered_set<FileId> seen_ids;
                StmtGuard be(prepare_stmt(
                    db_, "SELECT path_key, path, parent_key, file_id, is_directory, file_revision, "
                         "content_sha256, size, allocated, attributes, created_ft, accessed_ft, "
                         "written_ft, changed_ft FROM branch_entries WHERE branch = ?;"));
                bind_text(be.stmt, 1, bname);
                int brc = SQLITE_OK;
                while ((brc = sqlite3_step(be.stmt)) == SQLITE_ROW) {
                    FileSnapshotEntry e;
                    const auto pkey = col_text(be.stmt, 0);
                    e.path = col_text(be.stmt, 1);
                    const auto stored_parent = col_text(be.stmt, 2);
                    e.file_id = static_cast<FileId>(sqlite3_column_int64(be.stmt, 3));
                    e.is_directory = sqlite3_column_int(be.stmt, 4) != 0;
                    e.file_revision = static_cast<std::uint64_t>(sqlite3_column_int64(be.stmt, 5));
                    e.version = version_string(e.file_revision);
                    e.content_sha256 = col_text(be.stmt, 6);
                    e.size = static_cast<std::uint64_t>(sqlite3_column_int64(be.stmt, 7));
                    e.allocated = static_cast<std::uint64_t>(sqlite3_column_int64(be.stmt, 8));
                    e.attributes = static_cast<std::uint32_t>(sqlite3_column_int64(be.stmt, 9));
                    e.times.created = static_cast<std::uint64_t>(sqlite3_column_int64(be.stmt, 10));
                    e.times.accessed = static_cast<std::uint64_t>(sqlite3_column_int64(be.stmt, 11));
                    e.times.written = static_cast<std::uint64_t>(sqlite3_column_int64(be.stmt, 12));
                    e.times.changed = static_cast<std::uint64_t>(sqlite3_column_int64(be.stmt, 13));

                    if (!seen_ids.insert(e.file_id).second) {
                        rep.branch_trees_consistent = false;
                        ++rep.broken_references;
                        rep.errors.push_back("duplicate file_id=" + std::to_string(e.file_id) +
                                             " in branch " + bname);
                    }
                    if (core::make_path_key_utf8(e.path) != pkey ||
                        core::parent_key_of(pkey) != stored_parent) {
                        rep.branch_trees_consistent = false;
                        ++rep.broken_references;
                        rep.errors.push_back("corrupt path_key/parent_key for " + e.path +
                                             " in branch " + bname);
                    }
                    live.emplace(pkey, std::move(e));
                }
                assert_scan_done(db_, brc, "verify branch_entries");

                // Check parent directory existence.
                for (const auto& [k, e] : live) {
                    if (k.empty()) continue;
                    const auto pk = core::parent_key_of(k);
                    const auto pit = live.find(pk);
                    if (pit == live.end() || !pit->second.is_directory) {
                        rep.branch_trees_consistent = false;
                        ++rep.broken_references;
                        rep.errors.push_back("orphan branch entry '" + e.path + "' in branch " + bname);
                    }
                }

                // Compare live branch_entries against reconstructed head tree.
                if (live.size() != recon->size()) {
                    rep.branch_trees_consistent = false;
                    ++rep.broken_references;
                    rep.errors.push_back("branch_entries count (" + std::to_string(live.size()) +
                                         ") != reconstructed head r" + std::to_string(head) +
                                         " count (" + std::to_string(recon->size()) + ") on branch " +
                                         bname);
                } else {
                    for (const auto& [k, le] : live) {
                        const auto rit = recon->find(k);
                        if (rit == recon->end()) {
                            rep.branch_trees_consistent = false;
                            ++rep.broken_references;
                            rep.errors.push_back("live entry missing from reconstructed tree: " + le.path);
                            continue;
                        }
                        const auto& re = rit->second;
                        if (le.file_id != re.file_id || le.path != re.path ||
                            le.is_directory != re.is_directory ||
                            le.file_revision != re.file_revision ||
                            le.content_sha256 != re.content_sha256 || le.size != re.size ||
                            le.allocated != re.allocated || le.attributes != re.attributes ||
                            le.times.created != re.times.created ||
                            le.times.accessed != re.times.accessed ||
                            le.times.written != re.times.written ||
                            le.times.changed != re.times.changed) {
                            rep.branch_trees_consistent = false;
                            ++rep.broken_references;
                            rep.errors.push_back("branch_entries mismatch vs reconstructed head r" +
                                                 std::to_string(head) + " at path '" + le.path + "'");
                        }
                    }
                }

                // Verify every live entry has an exact matching row in file_versions!
                for (const auto& [k, le] : live) {
                    (void)k;
                    if (le.is_directory) continue;
                    StmtGuard fv(prepare_stmt(
                        db_, "SELECT content_sha256, size FROM file_versions "
                             "WHERE branch = ? AND file_id = ? AND file_revision = ? AND is_directory = 0;"));
                    bind_text(fv.stmt, 1, bname);
                    sqlite3_bind_int64(fv.stmt, 2, static_cast<sqlite3_int64>(le.file_id));
                    sqlite3_bind_int64(fv.stmt, 3, static_cast<sqlite3_int64>(le.file_revision));
                    if (sqlite3_step(fv.stmt) != SQLITE_ROW) {
                        rep.branch_trees_consistent = false;
                        ++rep.broken_references;
                        rep.errors.push_back("live entry missing file_versions row: " + le.path +
                                             " v" + std::to_string(le.file_revision));
                    } else if (col_text(fv.stmt, 0) != le.content_sha256 ||
                               static_cast<std::uint64_t>(sqlite3_column_int64(fv.stmt, 1)) != le.size) {
                        rep.branch_trees_consistent = false;
                        ++rep.broken_references;
                        rep.errors.push_back("file_versions disagrees with live branch_entry for " +
                                             le.path + " v" + std::to_string(le.file_revision));
                    }
                }
            }
            assert_scan_done(db_, rc, "verify branches");
        }

        // 5b. Verify ALL historical snapshots in snapshot_index / revision_snapshots!
        {
            StmtGuard sidx(prepare_stmt(db_, "SELECT revision_id FROM snapshot_index;"));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(sidx.stmt)) == SQLITE_ROW) {
                const auto srev = static_cast<std::uint64_t>(sqlite3_column_int64(sidx.stmt, 0));
                std::map<std::string, FileSnapshotEntry> snap_tree;
                StmtGuard rs(prepare_stmt(
                    db_, "SELECT path_key, path, file_id, is_directory, file_revision, content_sha256, "
                         "size, allocated, attributes, created_ft, accessed_ft, written_ft, changed_ft "
                         "FROM revision_snapshots WHERE revision_id = ?;"));
                sqlite3_bind_int64(rs.stmt, 1, static_cast<sqlite3_int64>(srev));
                int src = SQLITE_OK;
                while ((src = sqlite3_step(rs.stmt)) == SQLITE_ROW) {
                    FileSnapshotEntry e;
                    const auto pkey = col_text(rs.stmt, 0);
                    e.path = col_text(rs.stmt, 1);
                    e.file_id = static_cast<FileId>(sqlite3_column_int64(rs.stmt, 2));
                    e.is_directory = sqlite3_column_int(rs.stmt, 3) != 0;
                    e.file_revision = static_cast<std::uint64_t>(sqlite3_column_int64(rs.stmt, 4));
                    e.content_sha256 = col_text(rs.stmt, 5);
                    e.size = static_cast<std::uint64_t>(sqlite3_column_int64(rs.stmt, 6));
                    e.allocated = static_cast<std::uint64_t>(sqlite3_column_int64(rs.stmt, 7));
                    e.attributes = static_cast<std::uint32_t>(sqlite3_column_int64(rs.stmt, 8));
                    snap_tree.emplace(pkey, std::move(e));
                }
                assert_scan_done(db_, src, "verify revision_snapshots");
                std::string serr;
                if (!validate_tree_for_commit_locked(snap_tree, &serr)) {
                    rep.branch_trees_consistent = false;
                    ++rep.broken_references;
                    rep.errors.push_back("historical snapshot r" + std::to_string(srev) + ": " + serr);
                }
            }
            assert_scan_done(db_, rc, "verify snapshot_index");
        }

        // 5c. Verify non-null workspace_revision rows in file_versions agree with revision_changes/snapshots!
        {
            StmtGuard fv(prepare_stmt(
                db_, "SELECT branch, file_id, file_revision, workspace_revision, content_sha256, size "
                     "FROM file_versions WHERE is_directory = 0 AND workspace_revision IS NOT NULL;"));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(fv.stmt)) == SQLITE_ROW) {
                const auto bname = col_text(fv.stmt, 0);
                const auto fid = static_cast<FileId>(sqlite3_column_int64(fv.stmt, 1));
                const auto frev = static_cast<std::uint64_t>(sqlite3_column_int64(fv.stmt, 2));
                const auto wrev = static_cast<std::uint64_t>(sqlite3_column_int64(fv.stmt, 3));
                const auto sha = col_text(fv.stmt, 4);
                const auto sz = static_cast<std::uint64_t>(sqlite3_column_int64(fv.stmt, 5));

                // Either matches a revision_changes row or a revision_snapshots row at wrev (or empty v1 created atomically with v2).
                bool matched = false;
                {
                    StmtGuard rcq(prepare_stmt(
                        db_, "SELECT content_sha256, size FROM revision_changes "
                             "WHERE revision_id = ? AND file_id = ? AND file_revision = ? AND is_directory = 0;"));
                    sqlite3_bind_int64(rcq.stmt, 1, static_cast<sqlite3_int64>(wrev));
                    sqlite3_bind_int64(rcq.stmt, 2, static_cast<sqlite3_int64>(fid));
                    sqlite3_bind_int64(rcq.stmt, 3, static_cast<sqlite3_int64>(frev));
                    if (sqlite3_step(rcq.stmt) == SQLITE_ROW) {
                        matched = (col_text(rcq.stmt, 0) == sha &&
                                   static_cast<std::uint64_t>(sqlite3_column_int64(rcq.stmt, 1)) == sz);
                        if (!matched) {
                            ++rep.broken_references;
                            rep.errors.push_back("file_versions sha/size disagrees with revision_changes at r" +
                                                 std::to_string(wrev) + " file_id=" + std::to_string(fid) +
                                                 " v" + std::to_string(frev));
                            continue;
                        }
                    }
                }
                if (!matched) {
                    StmtGuard rsq(prepare_stmt(
                        db_, "SELECT content_sha256, size FROM revision_snapshots "
                             "WHERE revision_id = ? AND file_id = ? AND file_revision = ? AND is_directory = 0;"));
                    sqlite3_bind_int64(rsq.stmt, 1, static_cast<sqlite3_int64>(wrev));
                    sqlite3_bind_int64(rsq.stmt, 2, static_cast<sqlite3_int64>(fid));
                    sqlite3_bind_int64(rsq.stmt, 3, static_cast<sqlite3_int64>(frev));
                    if (sqlite3_step(rsq.stmt) == SQLITE_ROW) {
                        matched = (col_text(rsq.stmt, 0) == sha &&
                                   static_cast<std::uint64_t>(sqlite3_column_int64(rsq.stmt, 1)) == sz);
                        if (!matched) {
                            ++rep.broken_references;
                            rep.errors.push_back("file_versions sha/size disagrees with revision_snapshots at r" +
                                                 std::to_string(wrev) + " file_id=" + std::to_string(fid) +
                                                 " v" + std::to_string(frev));
                            continue;
                        }
                    }
                }
                if (!matched && frev == 1 && sha == empty_sha256_ && sz == 0) {
                    // Empty initial v1 recorded atomically alongside v2 in atomic_write_path.
                    StmtGuard v2q(prepare_stmt(
                        db_, "SELECT 1 FROM revision_changes WHERE revision_id = ? AND file_id = ? AND file_revision = 2;"));
                    sqlite3_bind_int64(v2q.stmt, 1, static_cast<sqlite3_int64>(wrev));
                    sqlite3_bind_int64(v2q.stmt, 2, static_cast<sqlite3_int64>(fid));
                    if (sqlite3_step(v2q.stmt) == SQLITE_ROW) matched = true;
                }
                if (!matched) {
                    ++rep.broken_references;
                    rep.errors.push_back("file_versions row (" + bname + ", file_id=" + std::to_string(fid) +
                                         ", v" + std::to_string(frev) + ") has no matching history record at r" +
                                         std::to_string(wrev));
                }
            }
            assert_scan_done(db_, rc, "verify file_versions vs history");
        }

        // 5d. Reverse check: EVERY historical file version recorded in revision_changes (add/modify)
        //     and revision_snapshots MUST exist in file_versions with exact sha256 & size!
        auto check_history_to_fv = [&](const char* label, const char* sql) {
            StmtGuard hq(prepare_stmt(db_, sql));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(hq.stmt)) == SQLITE_ROW) {
                const auto bname = col_text(hq.stmt, 0);
                const auto rev_id = static_cast<std::uint64_t>(sqlite3_column_int64(hq.stmt, 1));
                const auto fid = static_cast<FileId>(sqlite3_column_int64(hq.stmt, 2));
                const auto frev = static_cast<std::uint64_t>(sqlite3_column_int64(hq.stmt, 3));
                const auto sha = col_text(hq.stmt, 4);
                const auto sz = static_cast<std::uint64_t>(sqlite3_column_int64(hq.stmt, 5));

                StmtGuard fvq(prepare_stmt(
                    db_, "SELECT content_sha256, size FROM file_versions "
                         "WHERE branch = ? AND file_id = ? AND file_revision = ? AND is_directory = 0;"));
                bind_text(fvq.stmt, 1, bname);
                sqlite3_bind_int64(fvq.stmt, 2, static_cast<sqlite3_int64>(fid));
                sqlite3_bind_int64(fvq.stmt, 3, static_cast<sqlite3_int64>(frev));
                if (sqlite3_step(fvq.stmt) != SQLITE_ROW) {
                    ++rep.broken_references;
                    rep.errors.push_back(std::string(label) + " r" + std::to_string(rev_id) +
                                         " (" + bname + ", file_id=" + std::to_string(fid) +
                                         ", v" + std::to_string(frev) + ") missing in file_versions");
                } else if (col_text(fvq.stmt, 0) != sha ||
                           static_cast<std::uint64_t>(sqlite3_column_int64(fvq.stmt, 1)) != sz) {
                    ++rep.broken_references;
                    rep.errors.push_back(std::string(label) + " r" + std::to_string(rev_id) +
                                         " (" + bname + ", file_id=" + std::to_string(fid) +
                                         ", v" + std::to_string(frev) + ") disagrees with file_versions");
                }
            }
            assert_scan_done(db_, rc, label);
        };
        check_history_to_fv(
            "revision_changes->file_versions",
            "SELECT rev.branch, rc.revision_id, rc.file_id, rc.file_revision, rc.content_sha256, rc.size "
            "FROM revision_changes rc JOIN revisions rev ON rev.revision_id = rc.revision_id "
            "WHERE rc.is_directory = 0 AND rc.change_type IN ('add', 'modify');");
        check_history_to_fv(
            "revision_snapshots->file_versions",
            "SELECT rev.branch, rs.revision_id, rs.file_id, rs.file_revision, rs.content_sha256, rs.size "
            "FROM revision_snapshots rs JOIN revisions rev ON rev.revision_id = rs.revision_id "
            "WHERE rs.is_directory = 0;");

        // 6. Verify checkpoints.
        {
            StmtGuard stmt(prepare_stmt(db_, "SELECT name, branch, target_revision FROM checkpoints;"));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
                ++rep.checkpoints_checked;
                const auto name = col_text(stmt.stmt, 0);
                const auto branch = col_text(stmt.stmt, 1);
                const auto target = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 2));
                if (!branch_exists_locked(branch) || !rev_parents.contains(target)) {
                    ++rep.broken_references;
                    rep.errors.push_back("checkpoint " + name + " has broken branch/revision ref");
                }
            }
            assert_scan_done(db_, rc, "verify checkpoints");
        }

        // 7. Verify ALL non-directory content_sha256 & size references (never skip empty SHA!).
        auto check_file_refs = [&](const char* table_name, const char* sql,
                                   bool check_size, std::uint64_t* counter) {
            StmtGuard stmt(prepare_stmt(db_, sql));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
                if (counter) ++(*counter);
                const auto sha = col_text(stmt.stmt, 0);
                if (sha.empty()) {
                    ++rep.missing_objects;
                    rep.errors.push_back(std::string("empty/NULL content_sha256 in ") + table_name);
                    continue;
                }
                const auto oit = valid_objects.find(sha);
                if (oit == valid_objects.end()) {
                    ++rep.missing_objects;
                    rep.errors.push_back(std::string("missing/invalid content object in ") +
                                         table_name + ": " + sha);
                    continue;
                }
                if (check_size) {
                    const auto sz = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 1));
                    if (sz != oit->second) {
                        ++rep.broken_references;
                        rep.errors.push_back(std::string("size mismatch vs content_objects in ") +
                                             table_name + " for " + sha);
                    }
                }
            }
            assert_scan_done(db_, rc, table_name);
        };
        check_file_refs("branch_entries",
                        "SELECT content_sha256, size FROM branch_entries WHERE is_directory = 0;",
                        true, nullptr);
        check_file_refs("revision_changes",
                        "SELECT content_sha256, size FROM revision_changes WHERE is_directory = 0;",
                        true, nullptr);
        check_file_refs("revision_snapshots",
                        "SELECT content_sha256, size FROM revision_snapshots WHERE is_directory = 0;",
                        true, nullptr);
        check_file_refs("file_versions",
                        "SELECT content_sha256, size FROM file_versions WHERE is_directory = 0;",
                        true, nullptr);
        check_file_refs("readset",
                        "SELECT content_sha256, file_size FROM readset;",
                        true, &rep.readset_checked);
        check_file_refs("knowledge_dependencies",
                        "SELECT content_sha256, file_size FROM knowledge_dependencies;",
                        true, &rep.knowledge_checked);

        // 8. Verify readset.event_id binding matches events row completely (branch, file_id, version, sha, offset, length).
        {
            StmtGuard stmt(prepare_stmt(
                db_, "SELECT r.read_id, r.event_id, r.branch, r.file_id, r.file_version, "
                     "r.content_sha256, r.offset, r.length, "
                     "e.branch, e.file_id, e.after_version, e.after_sha256, e.offset, e.length "
                     "FROM readset r LEFT JOIN events e ON e.event_id = r.event_id;"));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
                if (sqlite3_column_type(stmt.stmt, 9) == SQLITE_NULL) {
                    ++rep.broken_references;
                    rep.errors.push_back("readset read_id=" +
                                         std::to_string(sqlite3_column_int64(stmt.stmt, 0)) +
                                         " references missing event");
                } else if (col_text(stmt.stmt, 2) != col_text(stmt.stmt, 8) ||
                           sqlite3_column_int64(stmt.stmt, 3) != sqlite3_column_int64(stmt.stmt, 9) ||
                           col_text(stmt.stmt, 4) != col_text(stmt.stmt, 10) ||
                           col_text(stmt.stmt, 5) != col_text(stmt.stmt, 11) ||
                           sqlite3_column_int64(stmt.stmt, 6) != sqlite3_column_int64(stmt.stmt, 12) ||
                           sqlite3_column_int64(stmt.stmt, 7) != sqlite3_column_int64(stmt.stmt, 13)) {
                    ++rep.broken_references;
                    rep.errors.push_back("readset read_id=" +
                                         std::to_string(sqlite3_column_int64(stmt.stmt, 0)) +
                                         " disagrees with bound event (branch/file_id/version/sha/range)");
                }
            }
            assert_scan_done(db_, rc, "verify readset->events");
        }

        // 9. Verify management_requests.event_id & strict result_json schema (reject empty {}).
        {
            StmtGuard stmt(prepare_stmt(
                db_, "SELECT m.request_id, m.op, m.result_json, e.event_id FROM management_requests m "
                     "LEFT JOIN events e ON e.event_id = m.event_id;"));
            int rc = SQLITE_OK;
            while ((rc = sqlite3_step(stmt.stmt)) == SQLITE_ROW) {
                const auto rid = col_text(stmt.stmt, 0);
                const auto mop = col_text(stmt.stmt, 1);
                const auto parsed = json::Value::parse(col_text(stmt.stmt, 2));
                bool schema_ok = parsed && parsed->is_object() &&
                                 parsed->get("status") && parsed->get("status")->is_string();
                if (schema_ok && mop == "checkpoint") {
                    const auto* cp = parsed->get("checkpoint");
                    schema_ok = cp && cp->is_object() && cp->get("name") && cp->get("target_revision");
                } else if (schema_ok && mop == "restore") {
                    schema_ok = parsed->get("new_revision") && parsed->get("target_revision");
                } else if (schema_ok && mop == "fork") {
                    schema_ok = parsed->get("new_branch") && parsed->get("new_head_revision");
                }
                if (!schema_ok) {
                    ++rep.broken_references;
                    rep.errors.push_back("management_requests invalid/empty result_json schema for " + rid);
                }
                if (sqlite3_column_type(stmt.stmt, 3) == SQLITE_NULL) {
                    ++rep.broken_references;
                    rep.errors.push_back("management_requests missing event for " + rid);
                }
            }
            assert_scan_done(db_, rc, "verify management_requests");
        }

        // 10. Count quarantined incomplete operations.
        {
            StmtGuard stmt(prepare_stmt(
                db_, "SELECT COUNT(*) FROM pending_operations WHERE state = 'quarantined';"));
            if (sqlite3_step(stmt.stmt) == SQLITE_ROW) {
                rep.quarantined_temp_ops = static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 0));
            }
        }
    } catch (const std::exception& ex) {
        rep.errors.push_back(std::string("verify exception: ") + ex.what());
    }

    rep.duration_ns = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - start)
            .count());
    rep.ok = rep.sqlite_integrity_ok && rep.foreign_keys_ok && rep.branch_trees_consistent &&
             rep.missing_objects == 0 && rep.corrupt_objects == 0 &&
             rep.broken_references == 0 && rep.errors.empty();
    return rep;
}

StorageStats SqliteWorkspace::storage_stats() {
    std::lock_guard lock(mutex_);
    StorageStats s;
    auto query_u64 = [&](const char* sql) -> std::uint64_t {
        StmtGuard stmt(prepare_stmt(db_, sql));
        if (sqlite3_step(stmt.stmt) == SQLITE_ROW) {
            return static_cast<std::uint64_t>(sqlite3_column_int64(stmt.stmt, 0));
        }
        return 0;
    };
    s.logical_bytes = query_u64("SELECT COALESCE(SUM(size), 0) FROM file_versions WHERE is_directory = 0;");
    s.unique_content_bytes = query_u64("SELECT COALESCE(SUM(size), 0) FROM content_objects;");
    s.live_allocated_bytes = allocated_;
    s.content_object_count = query_u64("SELECT COUNT(*) FROM content_objects;");
    s.revision_count = query_u64("SELECT COUNT(*) FROM revisions;");
    s.event_count = query_u64("SELECT COUNT(*) FROM events;");
    s.branch_count = query_u64("SELECT COUNT(*) FROM branches;");
    s.checkpoint_count = query_u64("SELECT COUNT(*) FROM checkpoints;");
    s.readset_count = query_u64("SELECT COUNT(*) FROM readset;");
    s.knowledge_count = query_u64("SELECT COUNT(*) FROM knowledge_entries;");

    if (canonical_db_path_ != ":memory:") {
        std::error_code ec;
        const auto db_sz = std::filesystem::file_size(core::host_fs_path(canonical_db_path_), ec);
        if (!ec) s.db_file_bytes = db_sz;
        ec.clear();
        const auto wal_sz = std::filesystem::file_size(core::host_fs_path(canonical_db_path_ + "-wal"), ec);
        if (!ec) s.wal_file_bytes = wal_sz;
        ec.clear();
        const auto shm_sz = std::filesystem::file_size(core::host_fs_path(canonical_db_path_ + "-shm"), ec);
        if (!ec) s.shm_file_bytes = shm_sz;
    }
    return s;
}

} // namespace proj62
