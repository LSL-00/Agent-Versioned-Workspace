#pragma once

#include "../../contracts/workspace_admin.hpp"
#include "core_json.hpp"
#include "path_utils.hpp"
#include "sha256.hpp"
#include "sqlite_workspace.hpp"

#include <cstdint>
#include <algorithm>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace proj62::core {

// Server-side trusted session/task registry keyed by OS process identity (pid, created_filetime).
// Prevents callers from spoofing arbitrary session/tool identities on management/IO requests.
class TrustedSessionRegistry {
public:
    struct Registration {
        std::string session;
        std::string task_id;
        std::string tool;
        std::uint32_t pid = 0;
        std::uint64_t created_filetime = 0;
        std::uint32_t registrar_pid = 0;
        std::uint64_t registrar_created_ft = 0;
    };

    static std::optional<std::uint64_t> query_process_created_ft(std::uint32_t pid) {
#ifdef _WIN32
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!h) return std::nullopt;
        FILETIME created{}, exited{}, kernel{}, user{};
        const BOOL ok = GetProcessTimes(h, &created, &exited, &kernel, &user);
        CloseHandle(h);
        if (!ok) return std::nullopt;
        return (static_cast<std::uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
#else
        (void)pid;
        return std::nullopt;
#endif
    }

    bool register_process_checked(std::uint32_t registrar_pid,
                                  std::uint64_t registrar_created_ft,
                                  std::uint32_t pid,
                                  std::uint64_t created_filetime,
                                  const std::string& session,
                                  const std::string& task_id,
                                  const std::string& tool,
                                  std::string* error_out) {
        std::lock_guard lock(mutex_);
        const auto key = make_key(pid, created_filetime);
        const auto it = entries_.find(key);
        if (it != entries_.end()) {
            // ONLY the target process itself OR the exact original registrar process instance
            // (same PID + creation FILETIME) may update an existing registration — even if a
            // third-party caller supplies the same session string!
            const bool is_self = (registrar_pid == pid && registrar_created_ft == created_filetime);
            const bool is_orig_registrar = (it->second.registrar_pid == registrar_pid &&
                                            it->second.registrar_created_ft == registrar_created_ft);
            if (!is_self && !is_orig_registrar) {
                if (error_out) {
                    *error_out = "process registration is owned by another process instance";
                }
                return false;
            }
        }
        entries_[key] = Registration{session, task_id, tool, pid, created_filetime,
                                     registrar_pid, registrar_created_ft};
        return true;
    }

    void enrich_actor(Actor& actor) const {
        if (!actor.pid) return;
        std::uint64_t ft = actor.process_created_filetime.value_or(0);
        if (ft == 0) {
            if (const auto queried = query_process_created_ft(*actor.pid)) {
                ft = *queried;
                actor.process_created_filetime = ft;
            }
        }
        std::lock_guard lock(mutex_);
        const auto it = entries_.find(make_key(*actor.pid, ft));
        if (it != entries_.end()) {
            actor.session = it->second.session;
            if (!it->second.tool.empty()) actor.tool = it->second.tool;
        }
    }

    std::optional<Registration> lookup(std::uint32_t pid, std::uint64_t created_filetime) const {
        std::lock_guard lock(mutex_);
        const auto it = entries_.find(make_key(pid, created_filetime));
        if (it == entries_.end()) return std::nullopt;
        return it->second;
    }

private:
    static std::string make_key(std::uint32_t pid, std::uint64_t ft) {
        return std::to_string(pid) + ":" + std::to_string(ft);
    }

    mutable std::mutex mutex_;
    std::unordered_map<std::string, Registration> entries_;
};

struct RpcHooks {
    // Optional hooks supplied by WinFsp mount service (nullptr for standalone pipe-serve).
    std::function<bool()> is_faulted;
    std::function<bool()> is_maintenance;
    std::function<std::size_t()> active_handles;
    std::function<json::Value(const Actor&)> prepare_maintenance;
    std::function<json::Value(const Actor&)> resume_maintenance;
    // Atomic maintenance-guarded restore path (holds access_mutex -> mutation_mutex end-to-end).
    std::function<json::Value(const std::string& target, const std::string& req_id, const Actor&)>
        restore_with_maintenance;
    std::function<json::Value(const Actor&)> ack_delete_faults;
    std::function<void()> on_shutdown_requested;
    TrustedSessionRegistry* sessions = nullptr;
};

inline std::string bytes_to_hex_str(const Bytes& data) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (std::uint8_t b : data) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0fu]);
    }
    return out;
}

inline std::optional<std::string> opt_str_field(const json::Value& req, const char* key) {
    const auto* v = req.get(key);
    if (!v || !v->is_string() || v->as_string().empty()) return std::nullopt;
    return v->as_string();
}

inline std::string str_field(const json::Value& req, const char* key, const std::string& def = "") {
    const auto* v = req.get(key);
    if (!v || !v->is_string()) return def;
    return v->as_string();
}

inline json::Value rpc_error(const std::string& status_str, const std::string& msg) {
    auto o = json::Value::object();
    o.set("status", status_str);
    o.set("error", msg);
    return o;
}

// Unified C <-> B online RPC dispatcher shared by proj62_mount.exe and proj62_core.exe pipe-serve.
inline json::Value dispatch_admin_rpc(SqliteWorkspace& ws,
                                      const json::Value& req,
                                      std::uint32_t client_pid,
                                      const RpcHooks& hooks = {}) {
    const std::string op = str_field(req, "op");
    if (op.empty()) return rpc_error("access_denied", "missing required field: op");

    // Derive actor from OS client_pid + trusted server-side session registry (never blind self-report).
    Actor actor;
    actor.pid = client_pid;
    actor.evidence = Evidence::request_process;
    if (const auto ft = TrustedSessionRegistry::query_process_created_ft(client_pid)) {
        actor.process_created_filetime = *ft;
    }
    if (hooks.sessions) {
        hooks.sessions->enrich_actor(actor);
    }

    const bool faulted = hooks.is_faulted ? hooks.is_faulted() : false;
    auto req_id = str_field(req, "request_id");
    if (req_id.empty()) req_id = str_field(req, "req_id");

    if (op == "register_session") {
        if (!hooks.sessions) return rpc_error("access_denied", "session registry unavailable");
        const auto target_pid = req.get("pid") && req.get("pid")->is_number()
                                    ? static_cast<std::uint32_t>(req.get("pid")->as_uint64())
                                    : client_pid;
        const auto session = str_field(req, "session");
        const auto task_id = str_field(req, "task_id");
        const auto tool = str_field(req, "tool");
        if (session.empty()) return rpc_error("access_denied", "register_session requires non-empty session");
        const auto actual_ft = TrustedSessionRegistry::query_process_created_ft(target_pid);
        if (target_pid != client_pid && !actual_ft) {
            return rpc_error("access_denied",
                             "cross-PID register_session requires verifiable live target process");
        }
        std::uint64_t ft = actual_ft.value_or(0);
        if (req.get("created_filetime") && req.get("created_filetime")->is_number()) {
            const auto supplied_ft = req.get("created_filetime")->as_uint64();
            if (actual_ft && supplied_ft != 0 && supplied_ft != *actual_ft) {
                return rpc_error("access_denied", "supplied created_filetime does not match live OS process");
            }
            if (!actual_ft) ft = supplied_ft;
        }
        std::string reg_err;
        const auto registrar_ft = actor.process_created_filetime.value_or(0);
        if (!hooks.sessions->register_process_checked(client_pid, registrar_ft, target_pid, ft,
                                                      session, task_id, tool, &reg_err)) {
            return rpc_error("conflict", reg_err);
        }
        ws.set_process_task_id(target_pid, ft, session, task_id);
        auto o = json::Value::object();
        o.set("status", "ok");
        o.set("pid", target_pid);
        o.set("created_filetime", ft);
        o.set("session", session);
        o.set("task_id", task_id);
        return o;
    }

    if (op == "status") {
        auto o = json::Value::object();
        o.set("status", "ok");
        o.set("branch", ws.branch_name());
        o.set("head_revision", ws.head_revision());
        o.set("client_pid", client_pid);
        o.set("faulted", faulted);
        if (hooks.is_maintenance) o.set("maintenance", hooks.is_maintenance());
        if (hooks.active_handles) {
            o.set("active_handles", static_cast<std::uint64_t>(hooks.active_handles()));
        }
        o.set("startup_recovery", to_json(ws.startup_recovery_report()));
        o.set("stats", to_json(ws.storage_stats()));
        return o;
    }

    if (op == "prepare") {
        if (!hooks.prepare_maintenance) {
            return rpc_error("access_denied", "prepare is only available on mounted workspace service");
        }
        return hooks.prepare_maintenance(actor);
    }

    if (op == "resume") {
        if (!hooks.resume_maintenance) {
            return rpc_error("access_denied", "resume is only available on mounted workspace service");
        }
        return hooks.resume_maintenance(actor);
    }

    if (op == "checkpoint") {
        if (faulted) return rpc_error("io_error", "volume is faulted; refusing mutating checkpoint");
        if (req_id.empty()) return rpc_error("access_denied", "checkpoint RPC requires non-empty request_id");
        const auto name = str_field(req, "name");
        const auto git_head = opt_str_field(req, "git_head");
        return to_json(ws.create_checkpoint(name, req_id, actor, git_head));
    }

    if (op == "restore") {
        if (req_id.empty()) return rpc_error("access_denied", "restore RPC requires non-empty request_id");
        const auto target = str_field(req, "target");
        if (hooks.restore_with_maintenance) {
            return hooks.restore_with_maintenance(target, req_id, actor);
        }
        if (faulted) return rpc_error("io_error", "volume is faulted; refusing mutating restore");
        return to_json(ws.restore_to(target, req_id, actor));
    }

    if (op == "fork") {
        if (faulted) return rpc_error("io_error", "volume is faulted; refusing mutating fork");
        if (req_id.empty()) return rpc_error("access_denied", "fork RPC requires non-empty request_id");
        const auto source = str_field(req, "source", "HEAD");
        const auto new_branch = str_field(req, "new_branch");
        const auto git_head = opt_str_field(req, "git_head");
        return to_json(ws.fork_branch(source, new_branch, req_id, actor, git_head));
    }

    if (op == "verify") {
        auto out = to_json(ws.verify_integrity());
        out.set("status", out.get("ok") && out.get("ok")->as_bool(false) ? "ok" : "io_error");
        return out;
    }

    if (op == "stats") {
        auto out = json::Value::object();
        out.set("status", "ok");
        out.set("stats", to_json(ws.storage_stats()));
        return out;
    }

    if (op == "tree") {
        std::uint64_t rev = ws.head_revision();
        if (req.get("rev") && req.get("rev")->is_number()) {
            rev = req.get("rev")->as_uint64();
        } else if (const auto target = opt_str_field(req, "target")) {
            const auto resolved = ws.resolve_target(*target, opt_str_field(req, "branch"));
            if (!resolved) return rpc_error("not_found", "target not found: " + *target);
            rev = *resolved;
        }
        const auto tr = ws.list_tree_checked(rev);
        auto out = json::Value::object();
        out.set("status", status_to_string(tr.status));
        out.set("revision_id", tr.revision_id);
        auto arr = json::Value::array();
        if (req.get("limit") && req.get("limit")->is_number()) {
            const auto limit = std::clamp<std::uint64_t>(req.get("limit")->as_uint64(), 1, 200);
            const auto offset = req.get("offset") && req.get("offset")->is_number()
                ? std::min<std::uint64_t>(req.get("offset")->as_uint64(), tr.entries.size()) : 0;
            const auto end = std::min<std::uint64_t>(tr.entries.size(), offset + limit);
            for (auto i = offset; i < end; ++i) arr.push_back(to_json(tr.entries[i]));
            out.set("total_entries", static_cast<std::uint64_t>(tr.entries.size()));
            out.set("next_offset", end);
        } else {
            for (const auto& e : tr.entries) arr.push_back(to_json(e));
        }
        out.set("entries", std::move(arr));
        if (!tr.error.empty()) out.set("error", tr.error);
        return out;
    }

    if (op == "revisions" || op == "branches" || op == "checkpoints" || op == "knowledge_list") {
        auto out = json::Value::object();
        out.set("status", "ok");
        auto arr = json::Value::array();
        if (op == "revisions") {
            for (const auto& row : ws.list_revisions(opt_str_field(req, "branch"), 40)) arr.push_back(to_json(row));
        } else if (op == "branches") {
            for (const auto& row : ws.list_branches()) arr.push_back(to_json(row));
        } else if (op == "checkpoints") {
            for (const auto& row : ws.list_checkpoints(opt_str_field(req, "branch"))) arr.push_back(to_json(row));
        } else {
            std::size_t count = 0;
            for (const auto& row : ws.list_knowledge(opt_str_field(req, "session"))) {
                if (row.branch != ws.branch_name()) continue;
                if (count++ == 20) break;
                arr.push_back(to_json(row));
            }
        }
        out.set(op, std::move(arr));
        return out;
    }

    if (op == "history") {
        HistoryQuery q;
        q.branch = opt_str_field(req, "branch");
        q.path = opt_str_field(req, "path");
        q.session = opt_str_field(req, "session");
        q.op = opt_str_field(req, "filter_op");
        if (req.get("file_id") && req.get("file_id")->is_number()) {
            q.file_id = req.get("file_id")->as_uint64();
        }
        if (req.get("limit") && req.get("limit")->is_number()) {
            q.limit = static_cast<std::size_t>(req.get("limit")->as_uint64());
        }
        auto out = json::Value::object();
        out.set("status", "ok");
        auto arr = json::Value::array();
        for (const auto& ev : ws.query_history(q)) arr.push_back(to_json(ev));
        out.set("events", std::move(arr));
        return out;
    }

    if (op == "diff") {
        const auto from_s = str_field(req, "from");
        const auto to_s = str_field(req, "to");
        const auto b = opt_str_field(req, "branch");
        const auto from_rev = ws.resolve_target(from_s, b);
        const auto to_rev = ws.resolve_target(to_s, b);
        if (!from_rev || !to_rev) return rpc_error("not_found", "could not resolve diff targets");
        return to_json(ws.diff_revisions(*from_rev, *to_rev));
    }

    if (op == "content") {
        const auto path = str_field(req, "path");
        std::uint64_t rev = ws.head_revision();
        if (req.get("rev") && req.get("rev")->is_number()) {
            rev = req.get("rev")->as_uint64();
        } else if (const auto target = opt_str_field(req, "target")) {
            const auto resolved = ws.resolve_target(*target, opt_str_field(req, "branch"));
            if (!resolved) return rpc_error("not_found", "target not found: " + *target);
            rev = *resolved;
        }
        const auto res = ws.get_content_at_revision(rev, path);
        auto out = json::Value::object();
        out.set("status", status_to_string(res.status));
        out.set("revision_id", res.revision_id);
        out.set("file_id", res.file_id);
        out.set("path", res.path);
        out.set("version", res.version);
        out.set("content_sha256", res.content_sha256);
        auto preview = res.bytes;
        if (req.get("preview_bytes") && req.get("preview_bytes")->is_number()) {
            const auto limit = std::min<std::uint64_t>(8192, req.get("preview_bytes")->as_uint64());
            if (preview.size() > limit) preview.resize(static_cast<std::size_t>(limit));
            out.set("total_bytes", static_cast<std::uint64_t>(res.bytes.size()));
            out.set("truncated", preview.size() < res.bytes.size());
        }
        out.set("hex", bytes_to_hex_str(preview));
        const std::string_view sv(reinterpret_cast<const char*>(preview.data()), preview.size());
        if (is_valid_utf8(sv)) {
            out.set("encoding", "utf8+hex");
            out.set("text", std::string(sv));
        } else {
            out.set("encoding", "hex");
        }
        if (!res.error.empty()) out.set("error", res.error);
        return out;
    }

    if (op == "readset") {
        auto out = json::Value::object();
        out.set("status", "ok");
        auto arr = json::Value::array();
        const auto rows = ws.query_readset(opt_str_field(req, "session"),
                                          opt_str_field(req, "task_id"),
                                          opt_str_field(req, "branch"));
        std::size_t begin = 0, end = rows.size();
        if (req.get("limit") && req.get("limit")->is_number()) {
            const auto limit = std::max<std::uint64_t>(1, std::min<std::uint64_t>(80, req.get("limit")->as_uint64()));
            if (req.get("offset") && req.get("offset")->is_number())
                begin = std::min<std::uint64_t>(rows.size(), req.get("offset")->as_uint64());
            end = std::min<std::size_t>(rows.size(), begin + limit);
            out.set("total_entries", static_cast<std::uint64_t>(rows.size()));
            out.set("next_offset", static_cast<std::uint64_t>(end));
        }
        for (auto i = begin; i < end; ++i) {
            arr.push_back(to_json(rows[i]));
        }
        out.set("readset", std::move(arr));
        return out;
    }

    if (op == "knowledge_record") {
        if (faulted) return rpc_error("io_error", "volume is faulted; refusing knowledge_record");
        KnowledgeInput in;
        in.knowledge_id = str_field(req, "knowledge_id");
        if (in.knowledge_id.empty()) in.knowledge_id = str_field(req, "id");
        in.kind = str_field(req, "kind", "test_report");
        in.session = str_field(req, "session", actor.session);
        in.task_id = str_field(req, "task_id");
        in.branch = str_field(req, "branch", ws.branch_name());
        in.command = str_field(req, "command");
        in.tool_version = str_field(req, "tool_version");
        if (req.get("exit_code") && req.get("exit_code")->is_number()) {
            in.exit_code = static_cast<int>(req.get("exit_code")->as_int64());
        }
        in.summary = str_field(req, "summary");
        if (req.get("coverage_complete") && req.get("coverage_complete")->is_bool()) {
            in.coverage_complete = req.get("coverage_complete")->as_bool(true);
        }
        in.coverage_note = str_field(req, "coverage_note");
        KnowledgeRecord rec;
        const auto st = ws.record_knowledge(in, &rec);
        auto out = json::Value::object();
        out.set("status", status_to_string(st));
        if (st == Status::ok) out.set("record", to_json(rec));
        return out;
    }

    if (op == "knowledge_eval" || op == "knowledge_show") {
        auto kid = str_field(req, "knowledge_id");
        if (kid.empty()) kid = str_field(req, "id");
        return to_json(ws.evaluate_knowledge(kid, opt_str_field(req, "branch")));
    }

    if (op == "ack_delete_faults") {
        if (hooks.ack_delete_faults) return hooks.ack_delete_faults(actor);
        const auto acked = ws.acknowledge_delete_faults();
        auto o = json::Value::object();
        o.set("status", "ok");
        o.set("acknowledged", acked);
        return o;
    }

    if (op == "shutdown" && hooks.on_shutdown_requested) {
        hooks.on_shutdown_requested();
        auto o = json::Value::object();
        o.set("status", "ok");
        return o;
    }

    return rpc_error("access_denied", "unknown pipe op: " + op);
}

} // namespace proj62::core
