#pragma once

#include "../../contracts/workspace_admin.hpp"
#include "../../contracts/workspace_backend.hpp"
#include "path_utils.hpp"

#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <unordered_map>

struct sqlite3;

namespace proj62 {

class SqliteWorkspace final : public WorkspaceBackend, public WorkspaceAdmin {
public:
    explicit SqliteWorkspace(CoreOptions options);
    ~SqliteWorkspace() override;

    SqliteWorkspace(const SqliteWorkspace&) = delete;
    SqliteWorkspace& operator=(const SqliteWorkspace&) = delete;

    // --- WorkspaceIo ---
    OpenResult open(const std::string& branch, const std::string& path,
                    bool writable, const Actor& actor) override;
    ReadResult read(OpenId open, std::uint64_t offset, std::uint64_t length,
                    const Actor& actor) override;
    WriteResult write(OpenId open, std::uint64_t offset, const Bytes& bytes,
                      const Actor& actor) override;
    Status close(OpenId open) override;

    // --- WorkspaceBackend ---
    OpenResult open_file(std::wstring_view path, bool writable, FileInfo* info = nullptr,
                         const Actor& actor = {}) override;
    OpenResult create(std::wstring_view path, bool writable, bool directory,
                      std::uint32_t attributes, const Actor& actor = {}) override;
    std::optional<FileInfo> lookup(std::wstring_view path) override;
    FileInfo info(OpenId open) override;
    FileInfo set_basic_info(OpenId open, std::uint32_t attributes, const Times& times) override;
    std::vector<std::pair<std::wstring, FileInfo>> directory(OpenId open,
                                                             const wchar_t* marker) override;
    std::optional<std::pair<std::wstring, FileInfo>> directory_entry(
        OpenId open, std::wstring_view name) override;
    WriteResult write_file(OpenId open, std::uint64_t offset, const Bytes& bytes,
                           bool append, bool constrained,
                           std::uint64_t* written_at = nullptr, const Actor& actor = {}) override;
    WriteResult truncate(OpenId open) override;
    WriteResult resize(OpenId open, std::uint64_t size, bool allocation_only) override;
    NamespaceResult rename(OpenId open, std::wstring_view old_name, std::wstring new_name,
                           bool replace, std::size_t max_path_length) override;
    Status set_directory_delete(OpenId open, std::wstring_view name, bool enabled) override;
    NamespaceResult unlink(OpenId open, std::wstring_view name) override;
    Status flush(OpenId open) override;
    std::size_t free_space() override;

    // Atomic single-transaction write/replace for CLI and service callers (fixes P0-4).
    WriteResult atomic_write_path(const std::string& path,
                                  std::uint64_t offset,
                                  const Bytes& bytes,
                                  bool append,
                                  bool truncate_first,
                                  bool create_parents,
                                  bool flush_after,
                                  const Actor& actor,
                                  FileId* out_file_id = nullptr,
                                  std::uint64_t* out_written_at = nullptr,
                                  bool* out_committed = nullptr,
                                  bool* out_wal_checkpointed = nullptr);

    // --- WorkspaceAdmin ---
    std::string branch_name() const override { return options_.branch; }
    std::uint64_t head_revision() override;
    RecoveryStartupReport startup_recovery_report() const override { return startup_report_; }

    std::vector<BranchInfo> list_branches() override;
    std::vector<RevisionInfo> list_revisions(const std::optional<std::string>& branch = {},
                                             std::size_t limit = 200) override;
    std::vector<EventRecord> query_history(const HistoryQuery& query) override;
    std::vector<FileSnapshotEntry> list_tree(std::uint64_t revision_id) override;
    TreeResult list_tree_checked(std::uint64_t revision_id) override;
    HistoricalContentResult get_content_at_revision(std::uint64_t revision_id,
                                                    const std::string& path) override;
    HistoricalContentResult get_file_version_content(const std::string& branch,
                                                     FileId file_id,
                                                     std::uint64_t file_revision) override;
    DiffResult diff_revisions(std::uint64_t from_revision, std::uint64_t to_revision) override;

    std::optional<std::uint64_t> resolve_target(const std::string& target,
                                                const std::optional<std::string>& branch = {}) override;

    CheckpointResult create_checkpoint(const std::string& name,
                                       const std::string& request_id = "",
                                       const Actor& actor = {},
                                       const std::optional<std::string>& git_head = {}) override;
    std::vector<CheckpointInfo> list_checkpoints(const std::optional<std::string>& branch = {}) override;
    RestoreResult restore_to(const std::string& target,
                             const std::string& request_id = "",
                             const Actor& actor = {}) override;
    ForkResult fork_branch(const std::string& target,
                           const std::string& new_branch,
                           const std::string& request_id = "",
                           const Actor& actor = {},
                           const std::optional<std::string>& git_head = {}) override;

    std::vector<ReadSetEntry> query_readset(const std::optional<std::string>& session = {},
                                            const std::optional<std::string>& task_id = {},
                                            const std::optional<std::string>& branch = {}) override;
    Status record_explicit_read(const std::string& session,
                                const std::string& task_id,
                                FileId file_id,
                                const std::string& path,
                                const std::string& file_version,
                                const std::string& content_sha256,
                                std::uint64_t offset,
                                std::uint64_t length,
                                std::uint64_t file_size,
                                const std::string& observation_level,
                                const Actor& actor = {}) override;
    Status record_knowledge(const KnowledgeInput& input,
                            KnowledgeRecord* out_record = nullptr) override;
    KnowledgeEvaluation evaluate_knowledge(const std::string& knowledge_id,
                                           const std::optional<std::string>& target_branch = {}) override;
    std::vector<KnowledgeRecord> list_knowledge(const std::optional<std::string>& session = {}) override;

    VerifyReport verify_integrity() override;
    StorageStats storage_stats() override;

    void set_fault_hook(FaultHook hook) override;

    void set_active_task_id(const std::string& session, const std::string& task_id);
    void set_process_task_id(std::uint32_t pid, std::uint64_t created_filetime,
                             const std::string& session, const std::string& task_id);
    std::size_t active_handle_count();

    // Staging trackers for multi-step operations (quarantined automatically on crash recovery).
    void register_pending_operation(const std::string& op_id, const std::string& op,
                                    const std::string& detail = "");
    void complete_pending_operation(const std::string& op_id, const std::string& detail = "");
    // Fallible pre-delete intent persistence (distinct op_ids for SetDelete disposition vs
    // FILE_DELETE_ON_CLOSE so SetDelete(false) can NEVER clear an active FILE_DELETE_ON_CLOSE intent!).
    OpenResult create_with_delete_intent(std::wstring_view path, bool writable, bool directory,
                                         std::uint32_t attributes, const Actor& actor);
    Status persist_delete_intent(FileId file_id, const std::string& path, bool enabled,
                                 bool delete_on_close = false);
    Status set_directory_delete_persistent(OpenId open, std::wstring_view name, bool enabled);
    std::uint64_t acknowledge_delete_faults();
    void record_faulted_delete_best_effort(const std::string& path) noexcept;

private:
    struct LiveNode {
        FileId id = 0;
        bool directory = false;
        std::uint64_t file_revision = 1;
        std::string content_sha256;
        std::size_t size = 0;
        std::size_t allocation = 0;
        std::uint32_t attributes = core::attr::kNormal;
        Times times{};
        bool directory_delete_pending = false;
        bool unlinked = false;
        std::wstring wide_path;
        std::string utf8_path;
    };

    struct OpenHandle {
        std::shared_ptr<LiveNode> node;
        bool writable = false;
        Actor opener;
    };

    struct BranchLockGuard;

    // Bounded LRU cache for immutable content blobs (keyed by SHA-256).
    class ObjectCache {
    public:
        static constexpr std::size_t kMaxBytes = 16 * 1024 * 1024;
        static constexpr std::size_t kMaxEntries = 512;

        std::optional<Bytes> get(const std::string& sha256);
        void put(const std::string& sha256, const Bytes& data);

    private:
        std::list<std::pair<std::string, Bytes>> lru_;
        std::unordered_map<std::string, decltype(lru_)::iterator> index_;
        std::size_t total_bytes_ = 0;
    };

    using FileMap = std::map<std::wstring, std::shared_ptr<LiveNode>, core::WidePathLess>;

    void exec_sql(const char* sql);
    void resolve_canonical_db_path();
    void acquire_branch_lock();
    void release_branch_lock();
    bool probe_branch_lock_held() const;
    void init_schema_and_recover();
    void load_branch_state_locked();
    bool checkpoint_wal_full_locked();
    bool validate_tree_for_commit_locked(const std::map<std::string, FileSnapshotEntry>& tree,
                                         std::string* error_out);
    void trigger_fault(FaultPoint point, const std::string& op);
    bool is_durable_storage() const { return durable_storage_; }
    std::string durability_label(bool wal_checkpointed) const;

    std::string read_meta_locked(const std::string& key, const std::string& def = "");
    void write_meta_locked(const std::string& key, const std::string& value);
    std::uint64_t next_sequence_locked();
    FileId allocate_file_id_locked();
    std::uint64_t branch_head_locked(const std::string& branch);
    void assert_expected_head_locked(std::uint64_t actual_head) const;
    void advance_branch_head_locked(const std::string& branch, std::uint64_t new_rev,
                                    bool force_snapshot);

    void ensure_content_object_locked(const std::string& sha256, const Bytes& data, std::int64_t utc_ns);
    std::optional<Bytes> load_content_object_locked(const std::string& sha256);

    std::uint64_t insert_revision_locked(std::optional<std::uint64_t> parent_rev,
                                         const std::string& branch,
                                         const std::string& op,
                                         std::uint64_t sequence,
                                         std::int64_t utc_ns,
                                         const Actor& actor,
                                         const std::string& summary,
                                         const std::optional<std::string>& request_id);
    void insert_revision_change_locked(std::uint64_t rev_id,
                                       const std::string& change_type,
                                       const FileSnapshotEntry& entry);
    void save_snapshot_entries_locked(std::uint64_t rev_id,
                                      const std::map<std::string, FileSnapshotEntry>& entries);
    void save_snapshot_for_revision_locked(std::uint64_t rev_id);
    bool snapshot_exists_locked(std::uint64_t rev_id);
    void upsert_branch_entry_locked(const std::string& branch, const FileSnapshotEntry& entry);
    void delete_branch_entry_locked(const std::string& branch, const std::string& path_key);
    void insert_file_version_locked(const std::string& branch,
                                    std::optional<std::uint64_t> workspace_rev,
                                    const FileSnapshotEntry& entry,
                                    std::int64_t utc_ns);
    std::uint64_t max_file_revision_locked(const std::string& branch, FileId file_id);
    std::uint64_t insert_event_locked(std::uint64_t sequence,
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
                                      const std::optional<std::string>& request_id);
    void insert_readset_locked(const std::string& session,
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
                               std::int64_t utc_ns);
    std::optional<std::tuple<std::string, std::string, std::string, std::string>>
    find_management_request_locked(const std::string& request_id);
    void save_management_request_locked(const std::string& request_id,
                                        const std::string& op,
                                        const std::string& branch,
                                        const std::string& params_json,
                                        const std::string& status_str,
                                        const std::string& result_json,
                                        std::uint64_t event_id,
                                        std::int64_t utc_ns);

    std::optional<std::map<std::string, FileSnapshotEntry>> reconstruct_tree_locked(std::uint64_t revision_id);
    std::optional<std::uint64_t> resolve_target_locked(const std::string& target,
                                                       const std::optional<std::string>& branch);
    std::optional<std::string> revision_branch_locked(std::uint64_t revision_id);
    bool branch_exists_locked(const std::string& branch);
    static bool is_reserved_checkpoint_name(const std::string& name);

    static FileInfo to_file_info(const LiveNode& node);
    static FileSnapshotEntry to_snapshot_entry(const LiveNode& node);
    static std::string version_string(std::uint64_t rev) { return "v" + std::to_string(rev); }
    static Actor merge_actor(const Actor& call_actor, const Actor& opener);
    bool parent_exists_locked(std::wstring_view path) const;
    bool has_children_locked(std::wstring_view path) const;
    OpenResult add_handle_locked(const std::shared_ptr<LiveNode>& node, bool writable, const Actor& actor);
    NamespaceResult rename_directory_locked(FileMap::iterator source,
                                            std::wstring target,
                                            std::size_t max_path_length,
                                            OpenId open,
                                            const Actor& actor);

    CoreOptions options_;
    std::string canonical_db_path_;
    sqlite3* db_ = nullptr;
    std::unique_ptr<BranchLockGuard> branch_lock_;
    mutable std::mutex mutex_;
    FileMap files_;
    std::unordered_map<OpenId, OpenHandle> handles_;
    std::unordered_map<std::string, std::string> session_tasks_;
    std::unordered_map<std::string, std::pair<std::string, std::string>> process_tasks_;
    ObjectCache object_cache_;
    std::size_t allocated_ = 0;
    std::uint64_t expected_head_revision_ = 0;
    OpenId next_handle_ = 1;
    std::string empty_sha256_;
    std::string instance_id_;
    std::string actual_journal_mode_;
    int actual_synchronous_ = 0;
    bool durable_storage_ = false;
    RecoveryStartupReport startup_report_;
    FaultHook fault_hook_;
};

} // namespace proj62
