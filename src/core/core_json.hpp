#pragma once

#include "../../contracts/workspace_admin.hpp"
#include "json_utils.hpp"

#include <string>

namespace proj62::core {

inline std::string status_to_string(Status s) {
    switch (s) {
    case Status::ok: return "ok";
    case Status::not_found: return "not_found";
    case Status::invalid_open: return "invalid_open";
    case Status::access_denied: return "access_denied";
    case Status::conflict: return "conflict";
    case Status::io_error: return "io_error";
    }
    return "io_error";
}

inline std::string evidence_to_string(Evidence e) {
    switch (e) {
    case Evidence::request_process: return "request_process";
    case Evidence::opening_process: return "opening_process";
    case Evidence::unknown: return "unknown";
    }
    return "unknown";
}

inline Evidence evidence_from_string(std::string_view s) {
    if (s == "request_process") return Evidence::request_process;
    if (s == "opening_process") return Evidence::opening_process;
    return Evidence::unknown;
}

inline std::string freshness_to_string(FreshnessState s) {
    switch (s) {
    case FreshnessState::fresh: return "fresh";
    case FreshnessState::stale: return "stale";
    case FreshnessState::mixed_versions: return "mixed_versions";
    case FreshnessState::incomplete_coverage: return "incomplete_coverage";
    }
    return "incomplete_coverage";
}

inline std::string freshness_to_zh_label(FreshnessState s) {
    switch (s) {
    case FreshnessState::fresh: return "已记录输入匹配";
    case FreshnessState::stale: return "依赖已变化";
    case FreshnessState::mixed_versions: return "混合版本-需在稳定状态重测";
    case FreshnessState::incomplete_coverage: return "覆盖不完整";
    }
    return "覆盖不完整";
}

inline json::Value to_json(const BranchInfo& b) {
    auto o = json::Value::object();
    o.set("name", b.name);
    o.set("head_revision", b.head_revision);
    o.set("parent_branch", b.parent_branch ? json::Value(*b.parent_branch) : json::Value(nullptr));
    o.set("fork_revision", b.fork_revision ? json::Value(*b.fork_revision) : json::Value(nullptr));
    o.set("created_utc_ns", b.created_utc_ns);
    o.set("git_head", b.git_head ? json::Value(*b.git_head) : json::Value(nullptr));
    return o;
}

inline json::Value to_json(const RevisionInfo& r) {
    auto o = json::Value::object();
    o.set("revision_id", r.revision_id);
    o.set("parent_revision", r.parent_revision ? json::Value(*r.parent_revision) : json::Value(nullptr));
    o.set("branch", r.branch);
    o.set("op", r.op);
    o.set("sequence", r.sequence);
    o.set("utc_time_ns", r.utc_time_ns);
    o.set("actor_session", r.actor_session);
    o.set("actor_tool", r.actor_tool);
    o.set("actor_pid", r.actor_pid ? json::Value(*r.actor_pid) : json::Value(nullptr));
    o.set("summary", r.summary);
    o.set("request_id", r.request_id ? json::Value(*r.request_id) : json::Value(nullptr));
    return o;
}

inline json::Value to_json(const EventRecord& e) {
    auto o = json::Value::object();
    o.set("event_id", e.event_id);
    o.set("sequence", e.sequence);
    o.set("utc_time_ns", e.utc_time_ns);
    o.set("branch", e.branch);
    o.set("revision_id", e.revision_id ? json::Value(*e.revision_id) : json::Value(nullptr));
    o.set("op", e.op);
    o.set("file_id", e.file_id);
    o.set("open_id", e.open_id);
    o.set("path", e.path);
    o.set("new_path", e.new_path);
    o.set("replaced_file_id", e.replaced_file_id);
    o.set("offset", e.offset);
    o.set("length", e.length);
    o.set("before_version", e.before_version);
    o.set("after_version", e.after_version);
    o.set("before_sha256", e.before_sha256);
    o.set("after_sha256", e.after_sha256);
    o.set("status", e.status);
    o.set("actor_session", e.actor.session);
    o.set("actor_pid", e.actor.pid ? json::Value(*e.actor.pid) : json::Value(nullptr));
    o.set("actor_created_ft", e.actor.process_created_filetime
                                  ? json::Value(*e.actor.process_created_filetime)
                                  : json::Value(nullptr));
    o.set("actor_tool", e.actor.tool);
    o.set("actor_evidence", evidence_to_string(e.actor.evidence));
    o.set("observation_level", e.observation_level);
    o.set("mount_instance", e.mount_instance);
    o.set("request_id", e.request_id ? json::Value(*e.request_id) : json::Value(nullptr));
    return o;
}

inline json::Value to_json(const FileSnapshotEntry& f) {
    auto o = json::Value::object();
    o.set("file_id", f.file_id);
    o.set("path", f.path);
    o.set("is_directory", f.is_directory);
    o.set("file_revision", f.file_revision);
    o.set("version", f.version);
    o.set("content_sha256", f.content_sha256);
    o.set("size", f.size);
    o.set("allocated", f.allocated);
    o.set("attributes", f.attributes);
    o.set("created_ft", f.times.created);
    o.set("accessed_ft", f.times.accessed);
    o.set("written_ft", f.times.written);
    o.set("changed_ft", f.times.changed);
    return o;
}

inline json::Value to_json(const DiffEntry& d) {
    auto o = json::Value::object();
    o.set("path", d.path);
    o.set("old_path", d.old_path);
    o.set("change_type", d.change_type);
    o.set("before_file_id", d.before_file_id);
    o.set("after_file_id", d.after_file_id);
    o.set("before_version", d.before_version);
    o.set("after_version", d.after_version);
    o.set("before_sha256", d.before_sha256);
    o.set("after_sha256", d.after_sha256);
    o.set("before_size", d.before_size);
    o.set("after_size", d.after_size);
    o.set("is_binary", d.is_binary);
    o.set("unified_diff", d.unified_diff);
    auto ranges = json::Value::array();
    for (const auto& [off, len] : d.changed_ranges) {
        auto r = json::Value::object();
        r.set("offset", off);
        r.set("length", len);
        ranges.push_back(std::move(r));
    }
    o.set("changed_ranges", std::move(ranges));
    return o;
}

inline json::Value to_json(const DiffResult& d) {
    auto o = json::Value::object();
    o.set("status", status_to_string(d.status));
    o.set("from_revision", d.from_revision);
    o.set("to_revision", d.to_revision);
    auto arr = json::Value::array();
    for (const auto& e : d.entries) arr.push_back(to_json(e));
    o.set("entries", std::move(arr));
    if (!d.error.empty()) o.set("error", d.error);
    return o;
}

inline json::Value to_json(const CheckpointInfo& c) {
    auto o = json::Value::object();
    o.set("name", c.name);
    o.set("branch", c.branch);
    o.set("target_revision", c.target_revision);
    o.set("sequence", c.sequence);
    o.set("utc_time_ns", c.utc_time_ns);
    o.set("durable", c.durable);
    o.set("wal_checkpointed", c.wal_checkpointed);
    o.set("durability_level", c.durability_level);
    o.set("request_id", c.request_id ? json::Value(*c.request_id) : json::Value(nullptr));
    o.set("git_head", c.git_head ? json::Value(*c.git_head) : json::Value(nullptr));
    return o;
}

inline json::Value to_json(const CheckpointResult& r) {
    auto o = json::Value::object();
    o.set("status", status_to_string(r.status));
    o.set("committed", r.committed);
    o.set("idempotent_replay", r.idempotent_replay);
    o.set("checkpoint", to_json(r.checkpoint));
    if (!r.error.empty()) o.set("error", r.error);
    return o;
}

inline json::Value to_json(const RestoredFileTransition& t) {
    auto o = json::Value::object();
    o.set("file_id", t.file_id);
    o.set("path", t.path);
    o.set("before_version", t.before_version);
    o.set("after_version", t.after_version);
    o.set("after_sha256", t.after_sha256);
    return o;
}

inline json::Value to_json(const RestoreResult& r) {
    auto o = json::Value::object();
    o.set("status", status_to_string(r.status));
    o.set("committed", r.committed);
    o.set("idempotent_replay", r.idempotent_replay);
    o.set("branch", r.branch);
    o.set("previous_revision", r.previous_revision);
    o.set("target_revision", r.target_revision);
    o.set("new_revision", r.new_revision);
    o.set("sequence", r.sequence);
    o.set("event_id", r.event_id);
    o.set("durable", r.durable);
    o.set("wal_checkpointed", r.wal_checkpointed);
    o.set("durability_level", r.durability_level);
    auto trans = json::Value::array();
    for (const auto& t : r.file_transitions) trans.push_back(to_json(t));
    o.set("file_transitions", std::move(trans));
    if (!r.error.empty()) o.set("error", r.error);
    return o;
}

inline json::Value to_json(const ForkResult& r) {
    auto o = json::Value::object();
    o.set("status", status_to_string(r.status));
    o.set("committed", r.committed);
    o.set("idempotent_replay", r.idempotent_replay);
    o.set("source_branch", r.source_branch);
    o.set("source_revision", r.source_revision);
    o.set("new_branch", r.new_branch);
    o.set("new_head_revision", r.new_head_revision);
    o.set("copied_entries", r.copied_entries);
    o.set("copy_cost_ns", r.copy_cost_ns);
    o.set("durable", r.durable);
    o.set("wal_checkpointed", r.wal_checkpointed);
    o.set("durability_level", r.durability_level);
    if (!r.error.empty()) o.set("error", r.error);
    return o;
}

inline json::Value to_json(const ReadSetEntry& e) {
    auto o = json::Value::object();
    o.set("read_id", e.read_id);
    o.set("session", e.session);
    o.set("task_id", e.task_id);
    o.set("event_id", e.event_id);
    o.set("event_sequence", e.event_sequence);
    o.set("branch", e.branch);
    o.set("file_id", e.file_id);
    o.set("path", e.path);
    o.set("file_version", e.file_version);
    o.set("content_sha256", e.content_sha256);
    o.set("offset", e.offset);
    o.set("length", e.length);
    o.set("file_size", e.file_size);
    o.set("observation_level", e.observation_level);
    o.set("tool", e.tool);
    o.set("pid", e.pid ? json::Value(*e.pid) : json::Value(nullptr));
    o.set("evidence", e.evidence);
    o.set("utc_time_ns", e.utc_time_ns);
    return o;
}

inline json::Value to_json(const KnowledgeDependency& d) {
    auto o = json::Value::object();
    o.set("file_id", d.file_id);
    o.set("path", d.path);
    o.set("file_version", d.file_version);
    o.set("content_sha256", d.content_sha256);
    o.set("observed_bytes", d.observed_bytes);
    o.set("file_size", d.file_size);
    o.set("observation_level", d.observation_level);
    o.set("mixed_versions", d.mixed_versions);
    auto vers = json::Value::array();
    for (const auto& v : d.observed_versions) vers.push_back(v);
    o.set("observed_versions", std::move(vers));
    auto traces = json::Value::array();
    for (const auto& [vk, vb] : d.version_byte_traces) {
        auto tr = json::Value::object();
        tr.set("version", vk);
        tr.set("observed_bytes", vb);
        traces.push_back(std::move(tr));
    }
    o.set("version_byte_traces", std::move(traces));
    return o;
}

inline json::Value to_json(const KnowledgeRecord& k) {
    auto o = json::Value::object();
    o.set("knowledge_id", k.knowledge_id);
    o.set("kind", k.kind);
    o.set("session", k.session);
    o.set("task_id", k.task_id);
    o.set("branch", k.branch);
    o.set("created_revision", k.created_revision);
    o.set("watermark_event_id", k.watermark_event_id);
    o.set("command", k.command);
    o.set("tool_version", k.tool_version);
    o.set("exit_code", k.exit_code);
    o.set("summary", k.summary);
    o.set("coverage_complete", k.coverage_complete);
    o.set("coverage_note", k.coverage_note);
    o.set("utc_time_ns", k.utc_time_ns);
    auto deps = json::Value::array();
    for (const auto& d : k.dependencies) deps.push_back(to_json(d));
    o.set("dependencies", std::move(deps));
    return o;
}

inline json::Value to_json(const DependencyChange& c) {
    auto o = json::Value::object();
    o.set("file_id", c.file_id);
    o.set("path", c.path);
    o.set("reason", c.reason);
    o.set("recorded_version", c.recorded_version);
    o.set("current_version", c.current_version);
    o.set("recorded_sha256", c.recorded_sha256);
    o.set("current_sha256", c.current_sha256);
    o.set("current_file_id", c.current_file_id);
    o.set("current_path", c.current_path);
    return o;
}

inline json::Value to_json(const KnowledgeEvaluation& e) {
    auto o = json::Value::object();
    o.set("status", status_to_string(e.status));
    o.set("record", to_json(e.record));
    o.set("target_branch", e.target_branch);
    o.set("target_revision", e.target_revision);
    o.set("state", freshness_to_string(e.state));
    o.set("state_label", e.state_label);
    auto ch = json::Value::array();
    for (const auto& c : e.changes) ch.push_back(to_json(c));
    o.set("changes", std::move(ch));
    auto mixed = json::Value::array();
    for (const auto& p : e.mixed_version_paths) mixed.push_back(p);
    o.set("mixed_version_paths", std::move(mixed));
    o.set("coverage_note", e.coverage_note);
    if (!e.error.empty()) o.set("error", e.error);
    return o;
}

inline json::Value to_json(const VerifyReport& v) {
    auto o = json::Value::object();
    o.set("ok", v.ok);
    o.set("sqlite_integrity_ok", v.sqlite_integrity_ok);
    o.set("foreign_keys_ok", v.foreign_keys_ok);
    o.set("branch_trees_consistent", v.branch_trees_consistent);
    o.set("branches_checked", v.branches_checked);
    o.set("revisions_checked", v.revisions_checked);
    o.set("checkpoints_checked", v.checkpoints_checked);
    o.set("objects_checked", v.objects_checked);
    o.set("readset_checked", v.readset_checked);
    o.set("knowledge_checked", v.knowledge_checked);
    o.set("missing_objects", v.missing_objects);
    o.set("corrupt_objects", v.corrupt_objects);
    o.set("broken_references", v.broken_references);
    o.set("quarantined_temp_ops", v.quarantined_temp_ops);
    o.set("duration_ns", v.duration_ns);
    auto errs = json::Value::array();
    for (const auto& e : v.errors) errs.push_back(e);
    o.set("errors", std::move(errs));
    return o;
}

inline json::Value to_json(const RecoveryStartupReport& r) {
    auto o = json::Value::object();
    o.set("clean_previous_shutdown", r.clean_previous_shutdown);
    o.set("owner_state", r.owner_state);
    o.set("path_fold_scheme", r.path_fold_scheme);
    o.set("quarantined_ops", r.quarantined_ops);
    o.set("unresolved_delete_faults", r.unresolved_delete_faults);
    o.set("startup_verify_ns", r.startup_verify_ns);
    o.set("integrity_ok", r.integrity_ok);
    o.set("actual_journal_mode", r.actual_journal_mode);
    o.set("actual_synchronous", r.actual_synchronous);
    o.set("durable_storage", r.durable_storage);
    o.set("instance_id", r.instance_id);
    auto notes = json::Value::array();
    for (const auto& n : r.notes) notes.push_back(n);
    o.set("notes", std::move(notes));
    return o;
}

inline json::Value to_json(const StorageStats& s) {
    auto o = json::Value::object();
    o.set("logical_bytes", s.logical_bytes);
    o.set("unique_content_bytes", s.unique_content_bytes);
    o.set("live_allocated_bytes", s.live_allocated_bytes);
    o.set("content_object_count", s.content_object_count);
    o.set("revision_count", s.revision_count);
    o.set("event_count", s.event_count);
    o.set("branch_count", s.branch_count);
    o.set("checkpoint_count", s.checkpoint_count);
    o.set("readset_count", s.readset_count);
    o.set("knowledge_count", s.knowledge_count);
    o.set("db_file_bytes", s.db_file_bytes);
    o.set("wal_file_bytes", s.wal_file_bytes);
    o.set("shm_file_bytes", s.shm_file_bytes);
    return o;
}

} // namespace proj62::core
