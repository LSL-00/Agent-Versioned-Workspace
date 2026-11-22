#include "../src/core/core_json.hpp"
#include "../src/core/diff_engine.hpp"
#include "../src/core/path_utils.hpp"
#include "../src/core/rpc_dispatch.hpp"
#include "../src/core/sha256.hpp"
#include "../src/core/sqlite_workspace.hpp"
#include "../third_party/sqlite/sqlite3.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

using namespace proj62;

namespace {

void require(bool condition, const std::string& message) {
    if (!condition) {
        throw std::runtime_error("ASSERTION FAILED: " + message);
    }
}

Bytes to_bytes(std::string_view s) {
    return Bytes(s.begin(), s.end());
}

std::string to_str(const Bytes& b) {
    return std::string(b.begin(), b.end());
}

std::string make_temp_db(const std::string& label) {
    const auto dir = std::filesystem::temp_directory_path() / "proj62_core_tests";
    std::filesystem::create_directories(dir);
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = dir / (label + "_" + std::to_string(stamp) + ".db");
    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(path.string() + "-wal", ec);
    std::filesystem::remove(path.string() + "-shm", ec);
    return core::wide_to_utf8(path.wstring());
}

void cleanup_db(const std::string& db_path) {
    std::error_code ec;
    const auto fs_db = core::host_fs_path(db_path);
    std::filesystem::remove(fs_db, ec);
    std::filesystem::remove(core::host_fs_path(db_path + "-wal"), ec);
    std::filesystem::remove(core::host_fs_path(db_path + "-shm"), ec);
    // Clean any branch lock files in same directory matching prefix.
    const auto parent = fs_db.parent_path();
    const auto prefix = fs_db.filename().wstring() + L".";
    for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
        const auto fname = entry.path().filename().wstring();
        if (fname.rfind(prefix, 0) == 0 && fname.ends_with(L".lock")) {
            std::filesystem::remove(entry.path(), ec);
        }
    }
}

void test_sha256_and_path_validation() {
    require(Sha256::hash_hex("") ==
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
            "SHA-256 empty string");
    require(Sha256::hash_hex("abc") ==
                "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
            "SHA-256 abc");

    // P0-2: strict path validation (component <= 255, no reserved chars, no .., no unpaired surrogates).
    require(core::validate_relative_wide_path(L"normal\\file.txt", false), "valid path");
    require(!core::validate_relative_wide_path(std::wstring(256, L'a'), false),
            "256-char component rejected");
    require(!core::validate_relative_wide_path(L"folder:stream", false), "colon stream rejected");
    require(!core::validate_relative_wide_path(L"a\\..\\b", false), "dotdot rejected");
    require(!core::validate_relative_wide_path(L"\\leading", false), "leading slash rejected");
    if constexpr (sizeof(wchar_t) == 2) {
        std::wstring bad_surrogate;
        bad_surrogate.push_back(static_cast<wchar_t>(0xD800));
        require(!core::wide_to_utf8_checked(bad_surrogate).has_value(),
                "unpaired UTF-16 high surrogate rejected");
        require(!core::validate_relative_wide_path(bad_surrogate, false),
                "unpaired surrogate path rejected");
    }

    // P1-3: Windows CompareStringOrdinal ordering: 'Z' (0x5A) < '_' (0x5F), and é == É!
    const core::WidePathLess less;
    require(less(L"z.txt", L"_.txt"), "uppercase folding orders z before _");
    require(!less(L"\u00e9.txt", L"\u00c9.txt") && !less(L"\u00c9.txt", L"\u00e9.txt"),
            "non-ASCII Latin é and É compare equal");
    require(core::make_path_key_utf8("\xc3\xa9.txt") == core::make_path_key_utf8("\xc3\x89.txt"),
            "UTF-8 path keys for é.txt and É.txt match");

    // P2-2: CRLF vs LF and trailing newline differences produce non-empty unified diffs.
    const auto crlf_diff = core::build_unified_text_diff("a/f", "b/f", to_bytes("hi\n"), to_bytes("hi\r\n"));
    require(!crlf_diff.empty() && crlf_diff.find("\\r") != std::string::npos,
            "CRLF vs LF change produces visible diff");
    const auto eol_diff = core::build_unified_text_diff("a/f", "b/f", to_bytes("hi"), to_bytes("hi\n"));
    require(!eol_diff.empty() && eol_diff.find("No newline") != std::string::npos,
            "trailing newline change produces visible diff");

    std::cout << "[PASS] test_sha256_and_path_validation\n";
}

void test_ab_backend_contract_and_unicode_and_unlinked_versions() {
    const auto db = make_temp_db("ab_contract");
    FileId unlinked_fid = 0;
    {
        CoreOptions opts;
        opts.db_path = db;
        opts.seed_sample = true;
        SqliteWorkspace ws(opts);

        const auto rep = ws.startup_recovery_report();
        require(rep.actual_journal_mode == "wal" && rep.actual_synchronous >= 2 && rep.durable_storage,
                "WAL + FULL verified on disk DB");

        // 1. Original WorkspaceIo contract assertions.
        WorkspaceIo& io = ws;
        const Actor alpha{"alpha", 1001, 123456, "python.exe", Evidence::opening_process};
        const Actor beta{"beta", 1002, 123457, "git.exe", Evidence::opening_process};
        const auto writer = io.open("main", "sample.bin", true, alpha);
        const auto reader = io.open("main", "sample.bin", false, beta);
        require(writer.status == Status::ok && reader.status == Status::ok &&
                    writer.file == reader.file && writer.open != reader.open,
                "same file must have distinct opens");

        const auto old = io.read(reader.open, 1, 2, beta);
        const auto change = io.write(writer.open, 0, {'W', 'X', 'Y', 'Z'}, alpha);
        const auto current = io.read(reader.open, 1, 2, beta);
        require(old.status == Status::ok && old.bytes == Bytes{'B', 'C'} && old.version == "v1" &&
                    old.sequence,
                "old read BC@v1");
        require(change.status == Status::ok && change.transferred == 4 &&
                    change.before == "v1" && change.after == "v2" &&
                    change.sequence && *change.sequence > *old.sequence,
                "write v1->v2");
        require(current.status == Status::ok && current.bytes == Bytes{'X', 'Y'} &&
                    current.version == "v2" && current.sequence &&
                    *current.sequence > *change.sequence,
                "new read XY@v2");
        require(io.write(reader.open, 0, {'!'}, beta).status == Status::access_denied, "read-only");
        require(io.close(writer.open) == Status::ok && io.close(reader.open) == Status::ok &&
                    io.read(reader.open, 0, 1, beta).status == Status::invalid_open,
                "close invalidates");

        // 2. Extended WorkspaceBackend contract + invalid path rejection + create open_id audit.
        WorkspaceBackend& backend = ws;
        require(backend.create(std::wstring(256, L'x'), true, false, core::attr::kNormal, alpha)
                        .status == Status::access_denied,
                "backend rejects 256-char name");
        require(backend.create(L"bad:stream", true, false, core::attr::kNormal, alpha).status ==
                    Status::access_denied,
                "backend rejects colon stream");

        const auto folder = backend.create(L"nested", false, true, core::attr::kDirectory, alpha);
        const auto created = backend.create(L"nested\\data.bin", true, false, core::attr::kNormal, alpha);
        require(folder.status == Status::ok && created.status == Status::ok, "backend create");
        // Verify P1-10: create event stores real open_id (not 0).
        const auto hist = ws.query_history({"main", "nested\\data.bin", std::nullopt, std::nullopt, "create", 10});
        require(hist.size() == 1 && hist[0].open_id == created.open, "create event records actual open_id");

        // Non-ASCII case-insensitive collision check (P1-3): é.txt vs É.txt.
        const auto accent = backend.create(L"nested\\\u00e9.txt", true, false, core::attr::kNormal, alpha);
        require(accent.status == Status::ok, "create é.txt");
        require(backend.create(L"nested\\\u00c9.txt", true, false, core::attr::kNormal, alpha).status ==
                    Status::conflict,
                "É.txt collides case-insensitively with é.txt");
        require(backend.lookup(L"nested\\\u00c9.txt")->id == accent.file, "lookup É.txt finds é.txt");
        require(ws.query_history({"main", "nested\\\xc3\x89.txt", std::nullopt, std::nullopt, std::nullopt, 10})
                        .size() == 1,
                "history path filter matches non-ASCII case variant");
        backend.close(accent.open);

        std::uint64_t offset = 99;
        require(backend.write_file(created.open, 0, {'a'}, false, false, &offset, alpha).status ==
                        Status::ok &&
                    offset == 0,
                "backend write");
        require(backend.write_file(created.open, 0, {'b'}, true, false, &offset, alpha).status ==
                        Status::ok &&
                    offset == 1,
                "atomic append");
        require(backend.read(created.open, 0, 10, beta).version == "v3", "read v3");

        // EOF/zero-length read -> no version/sequence.
        const auto eof = backend.read(created.open, 100, 10, beta);
        require(eof.status == Status::ok && eof.bytes.empty() && !eof.version && !eof.sequence, "EOF");

        // Allocation accounting & resize.
        const auto free_before = backend.free_space();
        const auto reserve = backend.resize(created.open, 8192, true);
        require(reserve.status == Status::ok && !reserve.sequence &&
                    backend.info(created.open).allocated == 8192 &&
                    backend.free_space() + 4096 == free_before,
                "allocation without version bump");
        require(backend.resize(created.open, 2, false).status == Status::ok &&
                    backend.free_space() == free_before,
                "release reserved allocation");
        const auto exp = backend.resize(created.open, 6, false);
        require(exp.before == "v3" && exp.after == "v4" &&
                    backend.read(created.open, 0, 10, beta).bytes == Bytes{'a', 'b', 0, 0, 0, 0},
                "resize zero fills");

        // P1-6: unlinked open handle continues writing AND new version is retrievable via get_file_version_content!
        unlinked_fid = created.file;
        require(backend.unlink(created.open, L"nested\\data.bin").status == Status::ok, "unlink open file");
        const auto uw = backend.write_file(created.open, 0, to_bytes("UNLINKED_V5"), false, false,
                                           nullptr, alpha);
        require(uw.status == Status::ok && uw.after == "v5", "write on unlinked open handle");
        const auto fetched = ws.get_file_version_content("main", unlinked_fid, 5);
        require(fetched.status == Status::ok && to_str(fetched.bytes) == "UNLINKED_V5",
                "detached handle version v5 retrievable via get_file_version_content");
        require(backend.close(created.open) == Status::ok, "close detached handle");
        require(backend.close(folder.open) == Status::ok, "close folder");

        // P0-4: atomic_write_path fails cleanly on invalid offset without truncating existing file!
        const auto pre_head = ws.head_revision();
        const auto bad = ws.atomic_write_path("sample.bin", WorkspaceBackend::max_file_size + 1,
                                              to_bytes("!"), false, true, true, false, alpha);
        require(bad.status == Status::io_error && ws.head_revision() == pre_head,
                "failed atomic_write_path --truncate does not advance head");
        require(to_str(ws.get_content_at_revision(pre_head, "sample.bin").bytes) == "WXYZ",
                "failed atomic_write_path --truncate preserves original bytes");

        require(ws.verify_integrity().ok, "verify after contract test");
    }

    // Reopen and confirm clean shutdown + persistence.
    {
        CoreOptions opts;
        opts.db_path = db;
        SqliteWorkspace ws(opts);
        require(ws.startup_recovery_report().clean_previous_shutdown, "clean shutdown");
        require(to_str(ws.get_file_version_content("main", unlinked_fid, 5).bytes) == "UNLINKED_V5",
                "detached handle version persisted across restart");
        require(ws.verify_integrity().ok, "verify after reopen");
    }
    cleanup_db(db);
    std::cout << "[PASS] test_ab_backend_contract_and_unicode_and_unlinked_versions\n";
}

void test_branch_ownership_and_multi_branch_lifecycle() {
    const auto db = make_temp_db("branch_ownership");
    {
        CoreOptions opts_main;
        opts_main.db_path = db;
        opts_main.branch = "main";
        SqliteWorkspace ws_main(opts_main);
        const Actor user{"user", 10, 1, "cli", Evidence::request_process};
        ws_main.atomic_write_path("a.txt", 0, to_bytes("MAIN_0"), false, true, true, false, user);
        require(ws_main.fork_branch("HEAD", "idea-b", "req-fk-own", user).status == Status::ok,
                "fork idea-b");

        // P0-1: Opening a SECOND writable instance on the SAME branch MUST be rejected!
        bool second_main_rejected = false;
        try {
            CoreOptions dup_opts;
            dup_opts.db_path = db;
            dup_opts.branch = "main";
            SqliteWorkspace ws_dup(dup_opts);
        } catch (const std::exception&) {
            second_main_rejected = true;
        }
        require(second_main_rejected, "second writable instance on same branch rejected");

        // P1-4: Opening a DIFFERENT branch concurrently MUST succeed AND NOT misdiagnose main as crashed!
        {
            CoreOptions opts_b;
            opts_b.db_path = db;
            opts_b.branch = "idea-b";
            SqliteWorkspace ws_b(opts_b);
            require(ws_b.startup_recovery_report().clean_previous_shutdown,
                    "opening idea-b while main is mounted does NOT false-alarm crash");
            ws_b.atomic_write_path("a.txt", 0, to_bytes("IDEA_B_1"), false, true, true, false, user);
            require(to_str(ws_b.get_content_at_revision(ws_b.head_revision(), "a.txt").bytes) ==
                        "IDEA_B_1",
                    "idea-b write isolated");
        }

        // Read-only inspector while main is mounted MUST succeed.
        {
            CoreOptions ro_opts;
            ro_opts.db_path = db;
            ro_opts.branch = "main";
            ro_opts.read_only = true;
            SqliteWorkspace ws_ro(ro_opts);
            require(ws_ro.verify_integrity().ok, "read-only verify while main is mounted");
        }

        // main is untouched and still clean.
        require(to_str(ws_main.get_content_at_revision(ws_main.head_revision(), "a.txt").bytes) ==
                    "MAIN_0",
                "main unaffected by idea-b");
    }
    cleanup_db(db);
    std::cout << "[PASS] test_branch_ownership_and_multi_branch_lifecycle\n";
}

void test_metadata_immutability_time_travel_and_idempotency() {
    const auto db = make_temp_db("metadata_time_travel");
    {
        CoreOptions opts;
        opts.db_path = db;
        SqliteWorkspace ws(opts);
        const Actor user{"user", 500, 1000, "pwsh.exe", Evidence::request_process};

        // P2-1: reserved checkpoint names rejected; tree --rev on nonexistent returns not_found.
        require(ws.create_checkpoint("HEAD", "", user).status == Status::access_denied, "HEAD rejected");
        require(ws.create_checkpoint("r3", "", user).status == Status::access_denied, "r3 rejected");
        require(ws.list_tree_checked(999999).status == Status::not_found, "missing rev returns not_found");

        // P1-5: tree -> checkpoint -> set_basic_info & allocation -> verify old revision metadata immutable!
        const auto h = ws.create(L"meta.txt", true, false, core::attr::kNormal, user);
        ws.write_file(h.open, 0, to_bytes("hello"), false, false, nullptr, user);
        const auto rev_before_meta = ws.head_revision();
        const auto orig_tree = ws.list_tree(rev_before_meta);
        require(orig_tree.size() == 1 && orig_tree[0].attributes == core::attr::kNormal,
                "initial attributes normal");

        const auto cp = ws.create_checkpoint("before-meta", "req-cp-meta", user, "git-sha-1");
        require(cp.status == Status::ok && cp.checkpoint.durable && cp.checkpoint.wal_checkpointed,
                "durable checkpoint created");

        // P1-8: replaying same request_id with DIFFERENT git_head MUST conflict!
        require(ws.create_checkpoint("before-meta", "req-cp-meta", user, "git-sha-OTHER").status ==
                    Status::conflict,
                "request_id replay detects git_head mismatch");
        // Replaying with EXACT same params returns idempotent_replay = true!
        const auto cp_replay = ws.create_checkpoint("before-meta", "req-cp-meta", user, "git-sha-1");
        require(cp_replay.status == Status::ok && cp_replay.idempotent_replay, "exact replay ok");

        // Change attributes & timestamps & allocation only (content version stays v2).
        ws.set_basic_info(h.open, core::attr::kReadOnly | core::attr::kHidden, {111, 222, 333, 444});
        ws.resize(h.open, 16384, true);
        const auto after_meta_tree = ws.list_tree(ws.head_revision());
        require(after_meta_tree[0].attributes == (core::attr::kReadOnly | core::attr::kHidden) &&
                    after_meta_tree[0].allocated == 16384 && after_meta_tree[0].version == "v2",
                "metadata updated without bumping content version");

        // Historical tree at rev_before_meta MUST STILL have original normal attributes & 4096 alloc!
        const auto rechecked_orig = ws.list_tree(rev_before_meta);
        require(rechecked_orig[0].attributes == core::attr::kNormal &&
                    rechecked_orig[0].allocated == 4096,
                "historical revision metadata remained immutable");

        // Restore back to before-meta MUST restore attributes & allocation too!
        ws.close(h.open);
        const auto rest = ws.restore_to("before-meta", "req-rest-meta", user);
        require(rest.status == Status::ok, "restore before-meta");
        const auto restored_info = ws.lookup(L"meta.txt");
        require(restored_info && restored_info->attributes == core::attr::kNormal &&
                    restored_info->allocated == 4096,
                "restore restored original attributes and allocation");

        // P1-7: :memory: workspace MUST NOT claim durable=true!
        {
            CoreOptions mem_opts;
            mem_opts.db_path = ":memory:";
            SqliteWorkspace mem_ws(mem_opts);
            const auto mcp = mem_ws.create_checkpoint("mem-cp", "", user);
            require(mcp.status == Status::ok && !mcp.checkpoint.durable &&
                        mcp.checkpoint.durability_level == "non_durable_test",
                    "in-memory DB honestly reports durable=false");
        }

        require(ws.verify_integrity().ok, "verify after metadata & time travel");
    }
    cleanup_db(db);
    std::cout << "[PASS] test_metadata_immutability_time_travel_and_idempotency\n";
}

void test_readset_interval_union_and_knowledge_staleness() {
    const auto db = make_temp_db("readset_knowledge");
    {
        CoreOptions opts;
        opts.db_path = db;
        SqliteWorkspace ws(opts);
        const Actor user{"user", 100, 1, "pwsh.exe", Evidence::request_process};
        const Actor beta{"beta", 200, 2, "python.exe", Evidence::request_process};
        const Actor gamma{"gamma", 300, 3, "python.exe", Evidence::request_process};

        FileId parser_id = 0;
        ws.atomic_write_path("parser.py", 0, to_bytes("0123456789abcdef"), false, true, true, false,
                             user, &parser_id);
        ws.atomic_write_path("test_parser.py", 0, to_bytes("assert True\n"), false, true, true, false,
                             user);
        ws.create_checkpoint("green", "", user);

        // P1-12: Repeated overlapping reads [0..10) and [4..12) must union to 12 bytes (NOT 18!).
        ws.set_active_task_id("beta", "task-1");
        const auto rp = ws.open("main", "parser.py", false, beta);
        ws.read(rp.open, 0, 10, beta);
        ws.read(rp.open, 4, 8, beta);
        ws.read(rp.open, 0, 10, beta); // duplicate range
        ws.close(rp.open);

        // P1-12: record_explicit_read rejects mismatched version or out-of-range offset!
        const auto cur_sha = ws.get_content_at_revision(ws.head_revision(), "parser.py").content_sha256;
        require(ws.record_explicit_read("beta", "task-1", parser_id, "parser.py", "v99", cur_sha,
                                        0, 4, 16, "explicit_adapter", beta) == Status::not_found,
                "explicit read rejects nonexistent file version");
        require(ws.record_explicit_read("beta", "task-1", parser_id, "parser.py", "v2", cur_sha,
                                        10, 10, 16, "explicit_adapter", beta) == Status::access_denied,
                "explicit read rejects out-of-range length");
        require(ws.record_explicit_read("beta", "task-1", parser_id, "parser.py", "v2", cur_sha,
                                        12, 4, 16, "explicit_adapter", beta) == Status::ok,
                "explicit read accepts valid range");

        KnowledgeInput kin;
        kin.knowledge_id = "k-1";
        kin.session = "beta";
        kin.task_id = "task-1";
        kin.summary = "tests passed";
        KnowledgeRecord rec;
        require(ws.record_knowledge(kin, &rec) == Status::ok && rec.dependencies.size() == 1 &&
                    rec.dependencies[0].observed_bytes == 16,
                "interval union merged [0,10)+[4,12)+[0,10)+[12,16) == 16 bytes");
        require(ws.evaluate_knowledge("k-1").state == FreshnessState::fresh, "initially fresh");

        // Modify parser.py -> stale with exact content_changed.
        ws.atomic_write_path("parser.py", 0, to_bytes("MODIFIED_CONTENT"), false, true, true, false, user);
        const auto e_stale = ws.evaluate_knowledge("k-1");
        require(e_stale.state == FreshnessState::stale && e_stale.changes.size() == 1 &&
                    e_stale.changes[0].reason == "content_changed",
                "modified dependency flagged stale");

        // P1-12: Same-SHA distinct versions (v2 -> write same bytes -> v3) still flagged as mixed_versions!
        ws.restore_to("green", "", user);
        ws.set_active_task_id("gamma", "task-mixed");
        const auto gp = ws.open("main", "parser.py", false, gamma);
        ws.read(gp.open, 0, 16, gamma); // reads v4
        ws.atomic_write_path("parser.py", 0, to_bytes("0123456789abcdef"), false, true, true, false, user); // v5 same bytes!
        ws.read(gp.open, 0, 16, gamma); // reads v5
        ws.close(gp.open);
        KnowledgeInput km;
        km.knowledge_id = "k-mixed-same-sha";
        km.session = "gamma";
        km.task_id = "task-mixed";
        require(ws.record_knowledge(km) == Status::ok, "record mixed same-sha knowledge");
        require(ws.evaluate_knowledge("k-mixed-same-sha").state == FreshnessState::mixed_versions,
                "distinct file_versions (v4 vs v5) flagged mixed_versions even with same SHA");
    }
    cleanup_db(db);
    std::cout << "[PASS] test_readset_interval_union_and_knowledge_staleness\n";
}

void test_multithreaded_exact_version_consistency() {
    const auto db = make_temp_db("concurrency_exact");
    {
        CoreOptions opts;
        opts.db_path = db;
        opts.sync_full = false;
        SqliteWorkspace ws(opts);
        const Actor writer_actor{"writer", 10, 1, "writer", Evidence::request_process};
        const auto wh = ws.create(L"shared.txt", true, false, core::attr::kNormal, writer_actor);
        ws.write_file(wh.open, 0, to_bytes("VERSION_0000"), false, false, nullptr, writer_actor);
        const FileId shared_fid = wh.file;

        std::atomic<bool> done{false};
        std::atomic<int> errors{0};
        std::atomic<int> reads_checked{0};
        std::vector<std::pair<std::uint64_t, std::string>> observed[3];

        std::thread writer([&]() {
            for (int i = 1; i <= 40; ++i) {
                const std::string payload = "VERSION_" + std::to_string(1000 + i);
                if (ws.write_file(wh.open, 0, to_bytes(payload), false, false, nullptr, writer_actor)
                        .status != Status::ok) {
                    errors.fetch_add(1);
                }
            }
            done.store(true);
        });

        std::vector<std::thread> readers;
        for (int r = 0; r < 3; ++r) {
            readers.emplace_back([&, r]() {
                Actor ra{"reader-" + std::to_string(r), static_cast<std::uint32_t>(20 + r), 2,
                         "reader", Evidence::request_process};
                const auto rh = ws.open("main", "shared.txt", false, ra);
                while (!done.load() || observed[r].size() < 25) {
                    const auto res = ws.read(rh.open, 0, 64, ra);
                    if (res.status != Status::ok || !res.version || !res.sequence ||
                        res.version->size() < 2) {
                        errors.fetch_add(1);
                        break;
                    }
                    const auto fver = std::stoull(res.version->substr(1));
                    observed[r].emplace_back(fver, to_str(res.bytes));
                    reads_checked.fetch_add(1);
                    if (done.load() && observed[r].size() >= 25) break;
                }
                ws.close(rh.open);
            });
        }
        writer.join();
        for (auto& t : readers) t.join();
        ws.close(wh.open);

        // P1-14: Verify EVERY SINGLE observed (vN, bytes) pair byte-for-byte against historical file_versions!
        for (int r = 0; r < 3; ++r) {
            for (const auto& [fver, text] : observed[r]) {
                const auto hist = ws.get_file_version_content("main", shared_fid, fver);
                if (hist.status != Status::ok || to_str(hist.bytes) != text) {
                    errors.fetch_add(1);
                }
            }
        }
        require(errors.load() == 0 && reads_checked.load() >= 75,
                "every concurrent read matched exact historical bytes for its reported vN");
        require(ws.verify_integrity().ok, "verify after concurrency");
    }
    cleanup_db(db);
    std::cout << "[PASS] test_multithreaded_exact_version_consistency\n";
}

void test_structural_corruption_detection_and_pending_quarantine() {
    const auto db = make_temp_db("structural_verify");
    std::string target_sha;
    {
        CoreOptions opts;
        opts.db_path = db;
        SqliteWorkspace ws(opts);
        ws.atomic_write_path("important.txt", 0, to_bytes("TRUSTED_DATA"), false, true, true, true, {});
        target_sha = Sha256::hash_hex("TRUSTED_DATA");
        ws.register_pending_operation("export-99", "export_staging", "simulated crash mid-export");
    }

    // Simulate dead previous owner still in branch_owners -> reopen quarantines pending op!
    {
        sqlite3* raw = nullptr;
        require(sqlite3_open(db.c_str(), &raw) == SQLITE_OK, "open raw sqlite");
        require(sqlite3_exec(raw,
                             "INSERT OR REPLACE INTO branch_owners(branch, owner_id, pid, started_utc_ns) "
                             "VALUES('main', 'dead-owner-1', 99999, 1);",
                             nullptr, nullptr, nullptr) == SQLITE_OK,
                "simulate dead branch owner");
        sqlite3_close(raw);
    }
    {
        CoreOptions opts;
        opts.db_path = db;
        SqliteWorkspace ws(opts);
        const auto rep = ws.startup_recovery_report();
        require(!rep.clean_previous_shutdown && rep.quarantined_ops == 1 && rep.integrity_ok,
                "dead branch owner detected and pending op quarantined");
        require(ws.verify_integrity().ok, "healthy verify after quarantine");
    }

    // P1-9 Negative 1: Delete a revision_changes row -> verify_integrity MUST fail (branch_trees_consistent=false)!
    {
        const auto db_neg1 = make_temp_db("neg_rev_changes");
        {
            CoreOptions opts;
            opts.db_path = db_neg1;
            SqliteWorkspace ws(opts);
            ws.atomic_write_path("x.txt", 0, to_bytes("hello"), false, true, true, true, {});
        }
        sqlite3* raw = nullptr;
        require(sqlite3_open(db_neg1.c_str(), &raw) == SQLITE_OK, "open neg1");
        require(sqlite3_exec(raw, "DELETE FROM revision_changes;", nullptr, nullptr, nullptr) == SQLITE_OK,
                "delete revision_changes");
        sqlite3_close(raw);
        CoreOptions ro;
        ro.db_path = db_neg1;
        ro.read_only = true;
        SqliteWorkspace ws(ro);
        const auto vr = ws.verify_integrity();
        require(!vr.ok && !vr.branch_trees_consistent,
                "verify detects missing revision_changes diverging from live branch_entries");
        cleanup_db(db_neg1);
    }

    // P1-9 Negative 2: Tamper content_objects blob -> verify_integrity MUST catch bitrot!
    {
        sqlite3* raw = nullptr;
        require(sqlite3_open(db.c_str(), &raw) == SQLITE_OK, "open raw for tamper");
        const std::string sql =
            "UPDATE content_objects SET data = CAST('CORRUPT_DATA' AS BLOB) WHERE sha256 = '" +
            target_sha + "';";
        require(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, "tamper blob");
        sqlite3_close(raw);
    }
    {
        CoreOptions ro;
        ro.db_path = db;
        ro.read_only = true;
        SqliteWorkspace ws(ro);
        const auto vr = ws.verify_integrity();
        require(!vr.ok && vr.corrupt_objects == 1 && !vr.errors.empty() &&
                    vr.errors[0].find(target_sha) != std::string::npos,
                "verify catches bitrot and identifies sha256");
    }
    cleanup_db(db);
    std::cout << "[PASS] test_structural_corruption_detection_and_pending_quarantine\n";
}

void test_round2_hardening_edges() {
    // 1. P0-4 empty-write semantics (new file offset 4 empty, existing file no-op, explicit truncate).
    {
        const auto db = make_temp_db("empty_writes");
        CoreOptions opts;
        opts.db_path = db;
        SqliteWorkspace ws(opts);

        FileId fid1 = 0;
        bool committed = false;
        const auto r1 = ws.atomic_write_path("empty_at_4.bin", 4, {}, false, false, true, false, {},
                                             &fid1, nullptr, &committed, nullptr);
        require(r1.status == Status::ok && r1.transferred == 0 && r1.after == std::optional<std::string>("v1") &&
                    committed,
                "new file empty write at offset 4 creates 0-byte v1");
        const auto c1 = ws.get_content_at_revision(ws.head_revision(), "empty_at_4.bin");
        const auto fv1 = ws.get_file_version_content("main", fid1, 1);
        require(c1.status == Status::ok && c1.bytes.empty() && fv1.status == Status::ok &&
                    fv1.bytes.empty() && c1.content_sha256 == fv1.content_sha256,
                "tree and file_versions agree on empty v1");

        const auto head_before_noop = ws.head_revision();
        committed = true;
        const auto r_noop = ws.atomic_write_path("empty_at_4.bin", 4, {}, false, false, true, false, {},
                                                 nullptr, nullptr, &committed, nullptr);
        require(r_noop.status == Status::ok && !committed && ws.head_revision() == head_before_noop &&
                    r_noop.after == std::optional<std::string>("v1"),
                "existing file empty write without truncate is a strict no-op");

        FileId fid2 = 0;
        ws.atomic_write_path("data.bin", 0, to_bytes("HELLO"), false, true, true, false, {}, &fid2);
        const auto head_data = ws.head_revision();
        const auto r_noop2 = ws.atomic_write_path("data.bin", 2, {}, false, false, true, false, {});
        require(r_noop2.status == Status::ok && ws.head_revision() == head_data,
                "non-empty file empty write without truncate preserves bytes & head");
        const auto r_trunc = ws.atomic_write_path("data.bin", 0, {}, false, true, true, false, {});
        require(r_trunc.status == Status::ok && r_trunc.after == std::optional<std::string>("v3"),
                "explicit truncate with empty payload creates empty v3");
        const auto c3 = ws.get_content_at_revision(ws.head_revision(), "data.bin");
        const auto fv3 = ws.get_file_version_content("main", fid2, 3);
        require(c3.bytes.empty() && fv3.bytes.empty(), "truncated v3 empty in tree and file_versions");
        require(ws.verify_integrity().ok, "verify passes after empty-write edge cases");
        cleanup_db(db);
    }

    // 2. P0-1 symlink alias lock + P1-4 read-only active_owner state + P1-1 WAL busy & replay!
    {
        const auto db = make_temp_db("symlink_wal_busy");
        const auto sym = db + ".symlink.sqlite";
        std::error_code ec;
        std::filesystem::remove(core::host_fs_path(sym), ec);
        {
            CoreOptions opts;
            opts.db_path = db;
            opts.seed_sample = true;
            SqliteWorkspace ws(opts);
            ws.atomic_write_path("sample.bin", 0, to_bytes("V2_VAL"), false, true, true, true, {});

            // Read-only open while active writer holds lock MUST report owner_state="active_owner"!
            {
                CoreOptions ro;
                ro.db_path = db;
                ro.read_only = true;
                SqliteWorkspace ro_ws(ro);
                const auto srep = ro_ws.startup_recovery_report();
                require(srep.owner_state == "active_owner" && srep.clean_previous_shutdown,
                        "read-only status distinguishes active_owner from unclean crash");
            }

            // Symlink alias to the same DB MUST be blocked by canonical lock!
            ec.clear();
            std::filesystem::create_symlink(core::host_fs_path(db), core::host_fs_path(sym), ec);
            if (!ec) {
                bool threw = false;
                try {
                    CoreOptions alias_opts;
                    alias_opts.db_path = sym;
                    SqliteWorkspace alias_ws(alias_opts);
                } catch (const std::exception&) {
                    threw = true;
                }
                require(threw, "symlink alias to active DB branch MUST be rejected");
            }

            // Hold a real SQLite WAL reader snapshot on a second connection to trigger SQLITE_BUSY on checkpoint!
            sqlite3* reader = nullptr;
            require(sqlite3_open_v2(db.c_str(), &reader, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK,
                    "open WAL reader");
            require(sqlite3_exec(reader, "BEGIN DEFERRED;", nullptr, nullptr, nullptr) == SQLITE_OK,
                    "begin reader tx");
            {
                sqlite3_stmt* st = nullptr;
                require(sqlite3_prepare_v2(reader, "SELECT COUNT(*) FROM branches;", -1, &st, nullptr) == SQLITE_OK,
                        "prepare reader");
                require(sqlite3_step(st) == SQLITE_ROW, "step reader to pin WAL snapshot");
                sqlite3_finalize(st);
            }

            // Write new data so WAL has uncheckpointed frames, then checkpoint + restore while reader pins WAL!
            ws.atomic_write_path("sample.bin", 0, to_bytes("V3_FOR_BUSY"), false, true, true, false, {});
            const auto cp_busy = ws.create_checkpoint("cp-while-busy", "req-busy-cp-1");
            require(cp_busy.status == Status::ok && cp_busy.committed &&
                        !cp_busy.checkpoint.wal_checkpointed &&
                        cp_busy.checkpoint.durability_level == "wal_full_committed",
                    "checkpoint reports committed + wal_checkpointed=false when reader pins WAL");

            ws.atomic_write_path("sample.bin", 0, to_bytes("V4_BEFORE_RESTORE"), false, true, true, false, {});
            const auto rest_busy = ws.restore_to("cp-while-busy", "req-busy-rest-1");
            require(rest_busy.status == Status::ok && rest_busy.committed &&
                        !rest_busy.wal_checkpointed && !rest_busy.file_transitions.empty(),
                    "restore reports committed + transitions even when WAL compaction is busy");

            // Release WAL reader -> idempotent replay MUST complete WAL checkpoint AND preserve transitions!
            sqlite3_exec(reader, "COMMIT;", nullptr, nullptr, nullptr);
            sqlite3_close(reader);

            const auto cp_replay = ws.create_checkpoint("cp-while-busy", "req-busy-cp-1");
            require(cp_replay.status == Status::ok && cp_replay.idempotent_replay &&
                        cp_replay.checkpoint.wal_checkpointed &&
                        cp_replay.checkpoint.durability_level == "wal_full_checkpointed",
                    "checkpoint replay completes WAL compaction cleanly");

            const auto rest_replay = ws.restore_to("cp-while-busy", "req-busy-rest-1");
            require(rest_replay.status == Status::ok && rest_replay.idempotent_replay &&
                        rest_replay.wal_checkpointed &&
                        rest_replay.file_transitions.size() == rest_busy.file_transitions.size() &&
                        rest_replay.file_transitions[0].after_version == rest_busy.file_transitions[0].after_version,
                    "restore replay completes WAL compaction and preserves file_transitions");
            require(ws.verify_integrity().ok, "verify passes after WAL busy & replay");
        }
        std::filesystem::remove(core::host_fs_path(sym), ec);
        cleanup_db(db);
    }

    // 3. P1-8 ReadSet per-version interval union (observed_bytes MUST NOT exceed listed version file_size!).
    {
        const auto db = make_temp_db("readset_per_version");
        CoreOptions opts;
        opts.db_path = db;
        SqliteWorkspace ws(opts);
        Actor a{"s-mix", 42, 100, "py", Evidence::request_process};
        ws.set_active_task_id("s-mix", "t-mix");

        ws.atomic_write_path("m.txt", 0, to_bytes("0123456789"), false, true, true, false, a); // 10 bytes v2
        const auto h1 = ws.open("main", "m.txt", false, a);
        const auto r1 = ws.read(h1.open, 6, 4, a); // read [6..10) = 4 bytes of v2
        require(r1.status == Status::ok && r1.bytes.size() == 4, "read tail of 10-byte v2");
        ws.close(h1.open);

        ws.atomic_write_path("m.txt", 0, to_bytes("ABCD"), false, true, true, false, a); // 4 bytes v3
        const auto h2 = ws.open("main", "m.txt", false, a);
        const auto r2 = ws.read(h2.open, 0, 2, a); // read [0..2) = 2 bytes of v3
        require(r2.status == Status::ok && r2.bytes.size() == 2, "read head of 4-byte v3");
        ws.close(h2.open);

        KnowledgeInput ki;
        ki.knowledge_id = "k-per-ver";
        ki.session = "s-mix";
        ki.task_id = "t-mix";
        KnowledgeRecord rec;
        require(ws.record_knowledge(ki, &rec) == Status::ok, "record per-version knowledge");
        require(rec.watermark_event_id > 0 && rec.dependencies.size() == 1, "watermark frozen");
        const auto& dep = rec.dependencies[0];
        require(dep.mixed_versions && dep.file_size == 4 && dep.observed_bytes == 2 &&
                    dep.observed_bytes <= dep.file_size && dep.version_byte_traces.size() == 2 &&
                    dep.version_byte_traces[0].second == 4 && dep.version_byte_traces[1].second == 2,
                "per-version interval union keeps observed_bytes <= file_size and preserves both traces");
        cleanup_db(db);
    }

    // 4. P1-3 Extended verify_integrity negative tests (timestamp drift, file_versions swap,
    //    readset->event offset mismatch, empty {} management_requests, corrupt historical snapshot).
    {
        auto run_neg = [&](const std::string& tag, const std::string& sql_tamper) {
            const auto db = make_temp_db("neg_" + tag);
            {
                CoreOptions opts;
                opts.db_path = db;
                SqliteWorkspace ws(opts);
                Actor a{"s1", 7, 1, "t", Evidence::request_process};
                ws.atomic_write_path("a.txt", 0, to_bytes("AAAA"), false, true, true, true, a);
                ws.atomic_write_path("b.txt", 0, to_bytes("BBBB"), false, true, true, true, a);
                const auto h = ws.open("main", "a.txt", false, a);
                ws.read(h.open, 0, 4, a);
                ws.close(h.open);
                ws.create_checkpoint("cp1", "req-neg-1", a);
            }
            sqlite3* raw = nullptr;
            require(sqlite3_open(db.c_str(), &raw) == SQLITE_OK, "open raw for " + tag);
            require(sqlite3_exec(raw, sql_tamper.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
                    "apply tamper for " + tag);
            sqlite3_close(raw);

            CoreOptions ro;
            ro.db_path = db;
            ro.read_only = true;
            SqliteWorkspace ws(ro);
            const auto vr = ws.verify_integrity();
            require(!vr.ok && !vr.errors.empty(), "verify_integrity MUST catch " + tag);
            cleanup_db(db);
        };

        run_neg("timestamp_drift",
                "UPDATE branch_entries SET written_ft = written_ft + 12345 WHERE path = 'a.txt';");
        run_neg("file_versions_same_len_sha_swap",
                "UPDATE file_versions SET content_sha256 = "
                "(SELECT content_sha256 FROM branch_entries WHERE path = 'b.txt') "
                "WHERE path = 'a.txt' AND file_revision = 2;");
        run_neg("readset_event_offset_mismatch",
                "UPDATE readset SET offset = 1;");
        run_neg("mgmt_empty_json",
                "UPDATE management_requests SET result_json = '{}' WHERE request_id = 'req-neg-1';");
        run_neg("corrupt_snapshot_path",
                "UPDATE revision_snapshots SET path = 'bad:stream.txt' WHERE path = 'a.txt';");
        run_neg("missing_snapshot_root",
                "DELETE FROM revision_snapshots WHERE path_key = '';");
        // Superseded historical file_version deletion: write a.txt v3, then delete v2 from file_versions!
        {
            const auto db_fv = make_temp_db("neg_superseded_fv");
            {
                CoreOptions opts;
                opts.db_path = db_fv;
                SqliteWorkspace ws(opts);
                ws.atomic_write_path("a.txt", 0, to_bytes("AAAA"), false, true, true, true, {});
                ws.atomic_write_path("a.txt", 0, to_bytes("CCCC"), false, true, true, true, {});
            }
            sqlite3* raw = nullptr;
            require(sqlite3_open(db_fv.c_str(), &raw) == SQLITE_OK, "open superseded_fv");
            require(sqlite3_exec(raw, "DELETE FROM file_versions WHERE path = 'a.txt' AND file_revision = 2;",
                                 nullptr, nullptr, nullptr) == SQLITE_OK,
                    "delete superseded v2");
            sqlite3_close(raw);
            CoreOptions ro;
            ro.db_path = db_fv;
            ro.read_only = true;
            SqliteWorkspace ws(ro);
            const auto vr = ws.verify_integrity();
            require(!vr.ok && !vr.errors.empty(),
                    "verify_integrity catches deleted superseded historical file_version v2");
            cleanup_db(db_fv);
        }
    }

    // 4b. Interleaved two tasks under ONE session on two distinct PIDs keep distinct task_id in ReadSet!
    {
        const auto db = make_temp_db("interleaved_tasks");
        CoreOptions opts;
        opts.db_path = db;
        SqliteWorkspace ws(opts);
        ws.atomic_write_path("x.txt", 0, to_bytes("SHARED_SRC"), false, true, true, true, {});
        ws.set_process_task_id(101, 1000, "sess-same", "task-A");
        ws.set_process_task_id(102, 2000, "sess-same", "task-B");
        Actor pA{"sess-same", 101, 1000, "py", Evidence::opening_process};
        Actor pB{"sess-same", 102, 2000, "py", Evidence::opening_process};
        const auto hA = ws.open("main", "x.txt", false, pA);
        const auto hB = ws.open("main", "x.txt", false, pB);
        require(ws.read(hA.open, 0, 5, pA).status == Status::ok, "read A1");
        require(ws.read(hB.open, 5, 5, pB).status == Status::ok, "read B1");
        require(ws.read(hA.open, 0, 10, pA).status == Status::ok, "read A2");
        ws.close(hA.open);
        ws.close(hB.open);
        const auto rsA = ws.query_readset("sess-same", "task-A", "main");
        const auto rsB = ws.query_readset("sess-same", "task-B", "main");
        require(rsA.size() == 2 && rsB.size() == 1,
                "interleaved processes under one session preserve independent ReadSet task_ids");
        cleanup_db(db);
    }

    // 4c. Pre-delete intent persistence + remount unresolved_delete_faults + acknowledge_delete_faults,
    //     and normal unlink atomically clearing delete intent!
    {
        const auto db = make_temp_db("delete_fault_remount");
        FileId fid_ok = 0;
        FileId fid_crash = 0;
        {
            CoreOptions opts;
            opts.db_path = db;
            SqliteWorkspace ws(opts);
            ws.atomic_write_path("clean_del.txt", 0, to_bytes("DEL_ME"), false, true, true, true, {}, &fid_ok);
            ws.atomic_write_path("crash_del.txt", 0, to_bytes("STUCK"), false, true, true, true, {}, &fid_crash);

            // Normal delete path: persist_delete_intent -> unlink -> intent atomically cleared!
            const auto h1 = ws.open("main", "clean_del.txt", true, {});
            require(ws.persist_delete_intent(fid_ok, "clean_del.txt", true) == Status::ok, "persist intent ok");
            require(ws.unlink(h1.open, L"clean_del.txt").status == Status::ok, "unlink ok");
            ws.close(h1.open);

            // Overlapping FILE_DELETE_ON_CLOSE + SetDelete(false): cancelling disposition MUST NOT
            // clear the active FILE_DELETE_ON_CLOSE intent!
            require(ws.persist_delete_intent(fid_crash, "crash_del.txt", true, true) == Status::ok,
                    "persist delete-on-close intent");
            require(ws.persist_delete_intent(fid_crash, "crash_del.txt", true, false) == Status::ok,
                    "persist disposition intent");
            require(ws.persist_delete_intent(fid_crash, "crash_del.txt", false, false) == Status::ok,
                    "cancel disposition intent leaves delete-on-close intact");
            // Live in-process pending_delete (in_progress) MUST NOT be cleared by acknowledge_delete_faults!
            require(ws.acknowledge_delete_faults() == 0,
                    "acknowledge_delete_faults refuses to clear live in_progress delete intent");

            // Directory persistent SetDelete keeps prior flag cleanly and clears on cancel.
            const auto dh = ws.create(L"deldir", true, true, 0, {});
            require(dh.status == Status::ok, "create deldir");
            require(ws.set_directory_delete_persistent(dh.open, L"deldir", true) == Status::ok,
                    "set_directory_delete_persistent(true)");
            require(ws.set_directory_delete_persistent(dh.open, L"deldir", false) == Status::ok,
                    "set_directory_delete_persistent(false)");
            ws.close(dh.open);

            // Atomic create_with_delete_intent creates file + intent together, and unlink clears it!
            const auto dc = ws.create_with_delete_intent(L"doc_temp.txt", true, false, 0, {});
            require(dc.status == Status::ok, "create_with_delete_intent succeeds");
            require(ws.unlink(dc.open, L"doc_temp.txt").status == Status::ok, "unlink clears atomic intent");
            ws.close(dc.open);
        }
        // Simulate dead owner remaining in branch_owners (unclean crash before Cleanup completed).
        {
            sqlite3* raw = nullptr;
            require(sqlite3_open(db.c_str(), &raw) == SQLITE_OK, "open raw delete fault");
            require(sqlite3_exec(raw,
                                 "INSERT OR REPLACE INTO branch_owners(branch, owner_id, pid, started_utc_ns) "
                                 "VALUES('main', 'dead-del-owner', 88888, 1);",
                                 nullptr, nullptr, nullptr) == SQLITE_OK,
                    "inject dead owner");
            sqlite3_close(raw);
        }
        {
            CoreOptions opts;
            opts.db_path = db;
            SqliteWorkspace ws(opts);
            const auto srep = ws.startup_recovery_report();
            require(!srep.clean_previous_shutdown && srep.unresolved_delete_faults == 1,
                    "remount detects unresolved delete fault (clean_del cleared, crash_del flagged)");
            require(ws.acknowledge_delete_faults() == 1, "operator acknowledges 1 delete fault");
        }
        {
            CoreOptions opts;
            opts.db_path = db;
            SqliteWorkspace ws(opts);
            require(ws.startup_recovery_report().unresolved_delete_faults == 0,
                    "reopen after acknowledgement starts cleanly with 0 unresolved delete faults");
        }
        cleanup_db(db);
    }

    // 4d. TrustedSessionRegistry rejects third-party PID overwrite even with SAME session string!
    {
        core::TrustedSessionRegistry reg;
        std::string err;
        require(reg.register_process_checked(500, 1000, 600, 2000, "sess-1", "task-1", "py", &err),
                "initial registration by launcher 500 succeeds");
        require(!reg.register_process_checked(777, 3000, 600, 2000, "sess-1", "task-hijack", "evil", &err),
                "third-party PID 777 rejected even when passing identical session string");
        require(reg.register_process_checked(500, 1000, 600, 2000, "sess-1", "task-2", "py", &err),
                "original registrar (500, 1000) may update its registration");
        require(reg.register_process_checked(600, 2000, 600, 2000, "sess-1", "task-3", "py", &err),
                "target process itself (600, 2000) may update its own registration");
    }

    // 5. P1-5 Path comparator vs key consistency check.
    {
        const core::WidePathLess less;
        const std::vector<std::pair<std::wstring, std::wstring>> eq_pairs = {
            {L"alpha.txt", L"ALPHA.TXT"},
            {L"caf\u00E9.txt", L"CAF\u00C9.TXT"},
            {L"\u00E4\u00F6\u00FC.txt", L"\u00C4\u00D6\u00DC.TXT"},
        };
        for (const auto& [a, b] : eq_pairs) {
            const bool cmp_eq = !less(a, b) && !less(b, a);
            const bool key_eq = core::make_path_key_utf8(core::wide_to_utf8(a)) ==
                                core::make_path_key_utf8(core::wide_to_utf8(b));
            require(cmp_eq && key_eq, "WidePathLess and make_path_key_utf8 agree on Unicode case pairs");
        }
        require(less(L"Z", L"_") && !less(L"_", L"Z"), "Windows uppercase ordinal ordering Z < _");
    }

    // 6. Strict host DB path canonicalization & multi-link rejection (both writable and read-only).
    {
        const std::string db_base_str = make_temp_db("path_guard");
        const auto db_base = std::filesystem::path(db_base_str);
        const auto guard_dir = db_base.parent_path();
        const auto db_hl = guard_dir / (db_base.stem().string() + "_hl.db");
        {
            CoreOptions o;
            o.db_path = db_base_str;
            o.seed_sample = true;
            SqliteWorkspace ws(o);
        }
        std::error_code hlec;
        std::filesystem::remove(db_hl, hlec);
        hlec.clear();
        std::filesystem::create_hard_link(db_base, db_hl, hlec);
        require(!hlec, "create_hard_link must succeed on local NTFS/APFS temp directory: " + hlec.message());
        {
            std::string rw_err;
            try {
                CoreOptions o;
                o.db_path = db_base_str;
                SqliteWorkspace ws(o);
            } catch (const std::exception& ex) {
                rw_err = ex.what();
            }
            std::string ro_err;
            try {
                CoreOptions o;
                o.db_path = core::wide_to_utf8(db_hl.wstring());
                o.read_only = true;
                SqliteWorkspace ws(o);
            } catch (const std::exception& ex) {
                ro_err = ex.what();
            }
            std::filesystem::remove(db_hl, hlec);
            require(rw_err.find("hard link") != std::string::npos &&
                        ro_err.find("hard link") != std::string::npos,
                    "hard-linked SQLite DB must be rejected with explicit hard-link error on RW & RO: rw='" +
                        rw_err + "' ro='" + ro_err + "'");
        }
#ifdef _WIN32
        const std::vector<std::tuple<std::string, bool, std::string>> bad_win_paths = {
            {core::wide_to_utf8((guard_dir / "trailing_dot.db.").wstring()), false, "trailing dot or space"},
            {core::wide_to_utf8((guard_dir / "trailing_space.db ").wstring()), false, "trailing dot or space"},
            {std::string("\\\\?\\") + db_base_str, false, "extended, device, or UNC"},
            {"\\\\127.0.0.1\\c$\\proj62_unc.db", false, "extended, device, or UNC"},
            {core::wide_to_utf8((guard_dir / (std::string(220, 'a') + ".db")).wstring()), false, "MAX_PATH"},
            {core::wide_to_utf8((db_base / "child.db").wstring()), true, "not a directory"},
        };
        for (const auto& [bp, ro, expected_substr] : bad_win_paths) {
            std::string got_err;
            try {
                CoreOptions o;
                o.db_path = bp;
                o.read_only = ro;
                SqliteWorkspace ws(o);
            } catch (const std::exception& ex) {
                got_err = ex.what();
            }
            require(got_err.find(expected_substr) != std::string::npos,
                    "Windows bad host DB path '" + bp + "' expected error containing '" +
                        expected_substr + "', got '" + got_err + "'");
        }
#endif
    }

    std::cout << "[PASS] test_round2_hardening_edges\n";
}

} // namespace

int main() {
    try {
        test_sha256_and_path_validation();
        test_ab_backend_contract_and_unicode_and_unlinked_versions();
        test_branch_ownership_and_multi_branch_lifecycle();
        test_metadata_immutability_time_travel_and_idempotency();
        test_readset_interval_union_and_knowledge_staleness();
        test_multithreaded_exact_version_consistency();
        test_structural_corruption_detection_and_pending_quarantine();
        test_round2_hardening_edges();
        std::cout << "ALL CORE UNIT & CONTRACT TESTS PASSED (8/8 suites)\n";
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "FAIL: " << ex.what() << '\n';
        return 1;
    }
}
