// SPDX-License-Identifier: GPL-3.0-or-later
// Agent-Versioned-Workspace (proj62, BJTU ZHXZ Team)
#pragma once

#include "workspace_backend.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace proj62 {

enum class FaultPoint {
    none,
    before_commit,
    after_commit_before_reply,
    after_durable_confirm
};

using FaultHook = std::function<void(FaultPoint point, const std::string& operation)>;

struct CoreOptions {
    std::string db_path;
    std::string branch = "main";
    bool seed_sample = false;
    std::size_t max_file_size = WorkspaceBackend::max_file_size;
    std::size_t capacity = WorkspaceBackend::capacity;
    bool wal_mode = true;
    bool sync_full = true;
    bool read_only = false;
    std::string instance_id;
    std::string default_read_observation_level = "backend_exact";
};

struct RevisionInfo {
    std::uint64_t revision_id = 0;
    std::optional<std::uint64_t> parent_revision;
    std::string branch;
    std::string op;
    std::uint64_t sequence = 0;
    std::int64_t utc_time_ns = 0;
    std::string actor_session;
    std::string actor_tool;
    std::optional<std::uint32_t> actor_pid;
    std::string summary;
    std::optional<std::string> request_id;
};

struct EventRecord {
    std::uint64_t event_id = 0;
    std::uint64_t sequence = 0;
    std::int64_t utc_time_ns = 0;
    std::string branch;
    std::optional<std::uint64_t> revision_id;
    std::string op;
    FileId file_id = 0;
    OpenId open_id = 0;
    std::string path;
    std::string new_path;
    FileId replaced_file_id = 0;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    std::string before_version;
    std::string after_version;
    std::string before_sha256;
    std::string after_sha256;
    std::string status;
    Actor actor;
    std::string observation_level;
    std::string mount_instance;
    std::optional<std::string> request_id;
};

struct FileSnapshotEntry {
    FileId file_id = 0;
    std::string path;
    bool is_directory = false;
    std::uint64_t file_revision = 1;
    std::string version;
    std::string content_sha256;
    std::uint64_t size = 0;
    std::uint64_t allocated = 0;
    std::uint32_t attributes = 0;
    WorkspaceBackend::Times times{};
};

struct HistoricalContentResult {
    Status status = Status::not_found;
    FileId file_id = 0;
    std::uint64_t revision_id = 0;
    std::string path;
    std::string version;
    std::string content_sha256;
    Bytes bytes;
    std::string error;
};

struct DiffEntry {
    std::string path;
    std::string old_path;
    std::string change_type; // added, removed, modified, renamed
    FileId before_file_id = 0;
    FileId after_file_id = 0;
    std::string before_version;
    std::string after_version;
    std::string before_sha256;
    std::string after_sha256;
    std::uint64_t before_size = 0;
    std::uint64_t after_size = 0;
    bool is_binary = false;
    std::string unified_diff;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> changed_ranges; // [offset, length)
};

struct DiffResult {
    Status status = Status::ok;
    std::uint64_t from_revision = 0;
    std::uint64_t to_revision = 0;
    std::vector<DiffEntry> entries;
    std::string error;
};

struct CheckpointInfo {
    std::string name;
    std::string branch;
    std::uint64_t target_revision = 0;
    std::uint64_t sequence = 0;
    std::int64_t utc_time_ns = 0;
    bool durable = false;
    bool wal_checkpointed = false;
    std::string durability_level; // wal_full_checkpointed, wal_full_committed, non_durable_test
    std::optional<std::string> request_id;
    std::optional<std::string> git_head;
};

struct CheckpointResult {
    Status status = Status::ok;
    bool committed = false;
    bool idempotent_replay = false;
    CheckpointInfo checkpoint;
    std::string error;
};

struct RestoredFileTransition {
    FileId file_id = 0;
    std::string path;
    std::string before_version;
    std::string after_version;
    std::string after_sha256;
};

struct RestoreResult {
    Status status = Status::ok;
    bool committed = false;
    bool idempotent_replay = false;
    std::string branch;
    std::uint64_t previous_revision = 0;
    std::uint64_t target_revision = 0;
    std::uint64_t new_revision = 0;
    std::uint64_t sequence = 0;
    std::uint64_t event_id = 0;
    bool durable = false;
    bool wal_checkpointed = false;
    std::string durability_level;
    std::vector<RestoredFileTransition> file_transitions;
    std::string error;
};

struct ForkResult {
    Status status = Status::ok;
    bool committed = false;
    bool idempotent_replay = false;
    std::string source_branch;
    std::uint64_t source_revision = 0;
    std::string new_branch;
    std::uint64_t new_head_revision = 0;
    std::uint64_t copied_entries = 0;
    std::uint64_t copy_cost_ns = 0;
    bool durable = false;
    bool wal_checkpointed = false;
    std::string durability_level;
    std::string error;
};

struct BranchInfo {
    std::string name;
    std::uint64_t head_revision = 0;
    std::optional<std::string> parent_branch;
    std::optional<std::uint64_t> fork_revision;
    std::int64_t created_utc_ns = 0;
    std::optional<std::string> git_head;
};

struct ReadSetEntry {
    std::uint64_t read_id = 0;
    std::string session;
    std::string task_id;
    std::uint64_t event_id = 0;
    std::uint64_t event_sequence = 0;
    std::string branch;
    FileId file_id = 0;
    std::string path;
    std::string file_version;
    std::string content_sha256;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    std::uint64_t file_size = 0;
    std::string observation_level;
    std::string tool;
    std::optional<std::uint32_t> pid;
    std::string evidence;
    std::int64_t utc_time_ns = 0;
};

struct KnowledgeDependency {
    FileId file_id = 0;
    std::string path;
    std::string file_version;
    std::string content_sha256;
    std::uint64_t observed_bytes = 0;
    std::uint64_t file_size = 0;
    std::string observation_level = "backend_exact";
    bool mixed_versions = false;
    std::vector<std::string> observed_versions;
    std::vector<std::pair<std::string, std::uint64_t>> version_byte_traces;
};

struct KnowledgeInput {
    std::string knowledge_id;
    std::string kind = "test_report";
    std::string session;
    std::string task_id;
    std::string branch = "main";
    std::string command;
    std::string tool_version;
    int exit_code = 0;
    std::string summary;
    bool coverage_complete = true;
    std::string coverage_note;
    std::vector<KnowledgeDependency> explicit_dependencies;
};

struct KnowledgeRecord {
    std::string knowledge_id;
    std::string kind;
    std::string session;
    std::string task_id;
    std::string branch;
    std::uint64_t created_revision = 0;
    std::uint64_t watermark_event_id = 0;
    std::string command;
    std::string tool_version;
    int exit_code = 0;
    std::string summary;
    bool coverage_complete = true;
    std::string coverage_note;
    std::int64_t utc_time_ns = 0;
    std::vector<KnowledgeDependency> dependencies;
};

enum class FreshnessState {
    fresh,
    stale,
    mixed_versions,
    incomplete_coverage
};

struct DependencyChange {
    FileId file_id = 0;
    std::string path;
    std::string reason; // content_changed, file_deleted, file_replaced, path_renamed, path_renamed_and_content_changed, branch_missing
    std::string recorded_version;
    std::string current_version;
    std::string recorded_sha256;
    std::string current_sha256;
    FileId current_file_id = 0;
    std::string current_path;
};

struct KnowledgeEvaluation {
    Status status = Status::ok;
    KnowledgeRecord record;
    std::string target_branch;
    std::uint64_t target_revision = 0;
    FreshnessState state = FreshnessState::fresh;
    std::string state_label;
    std::vector<DependencyChange> changes;
    std::vector<std::string> mixed_version_paths;
    std::string coverage_note;
    std::string error;
};

struct VerifyReport {
    bool ok = false;
    bool sqlite_integrity_ok = false;
    bool foreign_keys_ok = false;
    bool branch_trees_consistent = false;
    std::uint64_t branches_checked = 0;
    std::uint64_t revisions_checked = 0;
    std::uint64_t checkpoints_checked = 0;
    std::uint64_t objects_checked = 0;
    std::uint64_t readset_checked = 0;
    std::uint64_t knowledge_checked = 0;
    std::uint64_t missing_objects = 0;
    std::uint64_t corrupt_objects = 0;
    std::uint64_t broken_references = 0;
    std::uint64_t quarantined_temp_ops = 0;
    std::uint64_t duration_ns = 0;
    std::vector<std::string> errors;
};

struct RecoveryStartupReport {
    bool clean_previous_shutdown = true;
    std::string owner_state = "clean"; // clean, active_owner, unclean_needs_recovery, recovered_from_unclean, unknown
    std::string path_fold_scheme;
    std::uint64_t quarantined_ops = 0;
    std::uint64_t unresolved_delete_faults = 0;
    std::uint64_t startup_verify_ns = 0;
    bool integrity_ok = true;
    std::string actual_journal_mode;
    int actual_synchronous = 0;
    bool durable_storage = false;
    std::string instance_id;
    std::vector<std::string> notes;
};

struct StorageStats {
    std::uint64_t logical_bytes = 0;
    std::uint64_t unique_content_bytes = 0;
    std::uint64_t live_allocated_bytes = 0;
    std::uint64_t content_object_count = 0;
    std::uint64_t revision_count = 0;
    std::uint64_t event_count = 0;
    std::uint64_t branch_count = 0;
    std::uint64_t checkpoint_count = 0;
    std::uint64_t readset_count = 0;
    std::uint64_t knowledge_count = 0;
    std::uint64_t db_file_bytes = 0;
    std::uint64_t wal_file_bytes = 0;
    std::uint64_t shm_file_bytes = 0;
};

struct HistoryQuery {
    std::optional<std::string> branch;
    std::optional<std::string> path;
    std::optional<FileId> file_id;
    std::optional<std::string> session;
    std::optional<std::string> op;
    std::size_t limit = 500;
};

struct TreeResult {
    Status status = Status::ok;
    std::uint64_t revision_id = 0;
    std::vector<FileSnapshotEntry> entries;
    std::string error;
};

// C <-> B management, query, ReadSet, knowledge, and verification contract.
class WorkspaceAdmin {
public:
    virtual ~WorkspaceAdmin() = default;

    virtual std::string branch_name() const = 0;
    virtual std::uint64_t head_revision() = 0;
    virtual RecoveryStartupReport startup_recovery_report() const = 0;

    virtual std::vector<BranchInfo> list_branches() = 0;
    virtual std::vector<RevisionInfo> list_revisions(const std::optional<std::string>& branch = {},
                                                     std::size_t limit = 200) = 0;
    virtual std::vector<EventRecord> query_history(const HistoryQuery& query) = 0;
    virtual std::vector<FileSnapshotEntry> list_tree(std::uint64_t revision_id) = 0;
    virtual TreeResult list_tree_checked(std::uint64_t revision_id) = 0;
    virtual HistoricalContentResult get_content_at_revision(std::uint64_t revision_id,
                                                            const std::string& path) = 0;
    virtual HistoricalContentResult get_file_version_content(const std::string& branch,
                                                             FileId file_id,
                                                             std::uint64_t file_revision) = 0;
    virtual DiffResult diff_revisions(std::uint64_t from_revision, std::uint64_t to_revision) = 0;

    virtual std::optional<std::uint64_t> resolve_target(const std::string& target,
                                                        const std::optional<std::string>& branch = {}) = 0;

    virtual CheckpointResult create_checkpoint(const std::string& name,
                                               const std::string& request_id = "",
                                               const Actor& actor = {},
                                               const std::optional<std::string>& git_head = {}) = 0;
    virtual std::vector<CheckpointInfo> list_checkpoints(const std::optional<std::string>& branch = {}) = 0;
    virtual RestoreResult restore_to(const std::string& target,
                                     const std::string& request_id = "",
                                     const Actor& actor = {}) = 0;
    virtual ForkResult fork_branch(const std::string& target,
                                   const std::string& new_branch,
                                   const std::string& request_id = "",
                                   const Actor& actor = {},
                                   const std::optional<std::string>& git_head = {}) = 0;

    virtual std::vector<ReadSetEntry> query_readset(const std::optional<std::string>& session = {},
                                                    const std::optional<std::string>& task_id = {},
                                                    const std::optional<std::string>& branch = {}) = 0;
    virtual Status record_explicit_read(const std::string& session,
                                        const std::string& task_id,
                                        FileId file_id,
                                        const std::string& path,
                                        const std::string& file_version,
                                        const std::string& content_sha256,
                                        std::uint64_t offset,
                                        std::uint64_t length,
                                        std::uint64_t file_size,
                                        const std::string& observation_level,
                                        const Actor& actor = {}) = 0;
    virtual Status record_knowledge(const KnowledgeInput& input,
                                    KnowledgeRecord* out_record = nullptr) = 0;
    virtual KnowledgeEvaluation evaluate_knowledge(const std::string& knowledge_id,
                                                   const std::optional<std::string>& target_branch = {}) = 0;
    virtual std::vector<KnowledgeRecord> list_knowledge(const std::optional<std::string>& session = {}) = 0;

    virtual VerifyReport verify_integrity() = 0;
    virtual StorageStats storage_stats() = 0;

    virtual void set_fault_hook(FaultHook hook) = 0;
};

} // namespace proj62
