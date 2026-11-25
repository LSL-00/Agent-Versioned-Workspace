#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "win_pipe_server.hpp"
#endif

#include "core_json.hpp"
#include "path_utils.hpp"
#include "rpc_dispatch.hpp"
#include "sha256.hpp"
#include "sqlite_workspace.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace {

using namespace proj62;

std::string bytes_to_hex(const Bytes& data) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(data.size() * 2);
    for (std::uint8_t b : data) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0fu]);
    }
    return out;
}

std::optional<Bytes> hex_to_bytes(std::string_view hex) {
    if (hex.size() % 2 != 0) return std::nullopt;
    Bytes out;
    out.reserve(hex.size() / 2);
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < hex.size(); i += 2) {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
    }
    return out;
}

struct ArgMap {
    std::unordered_map<std::string, std::string> values;
    std::unordered_map<std::string, bool> flags;

    bool has(const std::string& key) const {
        return values.contains(key) || flags.contains(key);
    }
    std::string get(const std::string& key, const std::string& def = "") const {
        const auto it = values.find(key);
        return it == values.end() ? def : it->second;
    }
    std::optional<std::string> opt(const std::string& key) const {
        const auto it = values.find(key);
        if (it == values.end() || it->second.empty()) return std::nullopt;
        return it->second;
    }
    std::uint64_t get_u64(const std::string& key, std::uint64_t def = 0) const {
        const auto it = values.find(key);
        if (it == values.end() || it->second.empty()) return def;
        return std::stoull(it->second);
    }
    int get_int(const std::string& key, int def = 0) const {
        const auto it = values.find(key);
        if (it == values.end() || it->second.empty()) return def;
        return std::stoi(it->second);
    }
};

ArgMap parse_args(const std::vector<std::string>& argv, std::size_t start_idx) {
    ArgMap args;
    for (std::size_t i = start_idx; i < argv.size(); ++i) {
        const std::string& token = argv[i];
        if (token.rfind("--", 0) == 0) {
            const std::string key = token.substr(2);
            if (i + 1 < argv.size() && argv[i + 1].rfind("--", 0) != 0) {
                args.values[key] = argv[++i];
            } else {
                args.flags[key] = true;
            }
        }
    }
    return args;
}

Actor parse_actor(const ArgMap& args) {
    Actor a;
    a.session = args.get("session");
    a.tool = args.get("tool");
    if (const auto pid = args.opt("pid")) {
        a.pid = static_cast<std::uint32_t>(std::stoul(*pid));
        a.evidence = Evidence::request_process;
    }
    if (const auto ev = args.opt("evidence")) {
        a.evidence = core::evidence_from_string(*ev);
    }
    return a;
}

CoreOptions parse_options(const ArgMap& args, bool read_only) {
    CoreOptions opt;
    opt.db_path = args.get("db");
    if (opt.db_path.empty()) {
        throw std::runtime_error("missing required --db <sqlite-path>");
    }
    opt.branch = args.get("branch", "main");
    opt.seed_sample = args.has("seed-sample");
    opt.sync_full = !args.has("sync-normal");
    opt.wal_mode = !args.has("no-wal");
    opt.read_only = read_only;
    return opt;
}

FaultPoint parse_fault_point(const std::string& name) {
    if (name == "before_commit") return FaultPoint::before_commit;
    if (name == "after_commit_before_reply") return FaultPoint::after_commit_before_reply;
    if (name == "after_durable_confirm") return FaultPoint::after_durable_confirm;
    return FaultPoint::none;
}

void write_ready_marker(const std::string& ready_file, const json::Value& payload) {
    if (ready_file.empty()) return;
    const auto rp = core::host_fs_path(ready_file);
    if (rp.has_parent_path() && !rp.parent_path().empty()) {
        std::filesystem::create_directories(rp.parent_path());
    }
    const auto tmp = core::host_fs_path(ready_file + ".tmp");
    {
        std::ofstream out(tmp, std::ios::out | std::ios::trunc | std::ios::binary);
        out << payload.dump() << '\n' << std::flush;
    }
    std::error_code ec;
    std::filesystem::rename(tmp, rp, ec);
    if (ec) {
        std::filesystem::remove(rp, ec);
        std::filesystem::rename(tmp, rp);
    }
}

void install_fault_barrier(SqliteWorkspace& ws,
                           FaultPoint target_point,
                           const std::string& target_op_filter,
                           const std::string& ready_file,
                           const std::string& release_file,
                           std::uint64_t timeout_ms) {
    if (target_point == FaultPoint::none) return;
    ws.set_fault_hook([=](FaultPoint point, const std::string& op) {
        if (point != target_point) return;
        if (!target_op_filter.empty() && op != target_op_filter) return;
        auto j = json::Value::object();
        j.set("stage", op);
        j.set("fault_point", static_cast<int>(point));
        j.set("utc_time_ns", core::current_utc_ns());
        write_ready_marker(ready_file, j);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            if (!release_file.empty() && std::filesystem::exists(core::host_fs_path(release_file))) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });
}

Bytes load_payload(const ArgMap& args) {
    if (args.has("text")) {
        const auto s = args.get("text");
        return Bytes(s.begin(), s.end());
    }
    if (args.has("hex")) {
        const auto b = hex_to_bytes(args.get("hex"));
        if (!b) throw std::runtime_error("invalid --hex payload");
        return *b;
    }
    if (args.has("file")) {
        std::ifstream in(core::host_fs_path(args.get("file")), std::ios::binary);
        if (!in) throw std::runtime_error("could not open input file");
        return Bytes(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    throw std::runtime_error("supply one of --text, --hex, or --file");
}

void attach_payload_fields(json::Value& out, const Bytes& bytes) {
    out.set("hex", bytes_to_hex(bytes));
    const std::string_view sv(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    const bool valid_utf8 = core::is_valid_utf8(sv);
    out.set("is_valid_utf8", valid_utf8);
    if (valid_utf8) {
        out.set("encoding", "utf8+hex");
        out.set("text", std::string(sv));
    } else {
        out.set("encoding", "hex");
    }
}

void print_usage() {
    std::cerr
        << "proj62_core - Agent Versioned Workspace Core CLI (Member B)\n"
        << "Commands:\n"
        << "  init             --db <path> [--seed-sample] [--sync-normal] [--no-wal]\n"
        << "  status           --db <path> [--branch main] [--recover]\n"
        << "  write            --db <path> --path <p> (--text t | --hex h | --file f) [--branch main] [--offset N] [--append] [--truncate] [--session s] [--tool t] [--pid p] [--flush]\n"
        << "  read             --db <path> --path <p> [--branch main] [--offset N] [--length L] [--session s] [--task t] [--tool t] [--pid p]\n"
        << "  delete           --db <path> --path <p> [--branch main] [--session s] [--tool t]\n"
        << "  rename           --db <path> --from <old> --to <new> [--replace] [--branch main] [--session s] [--tool t]\n"
        << "  tree             --db <path> [--rev R | --target T] [--branch main]\n"
        << "  content          --db <path> --path <p> (--rev R | --target T) [--branch main]\n"
        << "  history          --db <path> [--branch main] [--path p] [--file-id N] [--session s] [--op o] [--limit N]\n"
        << "  revisions        --db <path> [--branch main] [--limit N]\n"
        << "  diff             --db <path> --from <rev|cp> --to <rev|cp> [--branch main]\n"
        << "  checkpoint       --db <path> --name <name> [--branch main] [--request-id id] [--git-head sha] [--session s] [--tool t]\n"
        << "  checkpoints      --db <path> [--branch main]\n"
        << "  restore          --db <path> --target <rev|cp> [--branch main] [--request-id id] [--session s] [--tool t]\n"
        << "  fork             --db <path> --source <rev|cp> --new-branch <b2> [--branch main] [--request-id id] [--git-head sha] [--session s] [--tool t]\n"
        << "  branches         --db <path>\n"
        << "  readset          --db <path> [--session s] [--task t] [--branch main]\n"
        << "  knowledge-record --db <path> --id <kid> --session <s> [--kind test_report] [--task t] [--branch main] [--command c] [--tool-version v] [--exit-code N] [--summary txt] [--incomplete-coverage] [--coverage-note n]\n"
        << "  knowledge-show   --db <path> --id <kid> [--branch main]\n"
        << "  verify           --db <path> [--branch main] [--recover]\n"
        << "  stats            --db <path> [--branch main]\n"
        << "  fault-op         --db <path> --op <write|checkpoint|restore|fork|pending-only> --fault-point <before_commit|after_commit_before_reply|after_durable_confirm> --fault-ready <file> [--fault-release <file>] [--fault-timeout-ms 15000] ...\n"
#ifdef _WIN32
        << "  pipe-serve       --db <path> --pipe <name> [--branch main] [--ready-file <file>] [--stop-file <file>] [--duration-ms 30000]\n"
        << "  pipe-call        --pipe <name> (--json <json-request> | --op <op> [--name N] [--target T] [--req-id ID] [--git-head SHA] ...)\n"
#endif
        ;
}

int run_main(const std::vector<std::string>& argv) {
    if (argv.size() < 2) {
        print_usage();
        return 2;
    }
    const std::string& cmd = argv[1];
    const auto args = parse_args(argv, 2);

    try {
        if (cmd == "init") {
            SqliteWorkspace ws(parse_options(args, false));
            auto out = json::Value::object();
            out.set("status", "ok");
            out.set("branch", ws.branch_name());
            out.set("head_revision", ws.head_revision());
            out.set("startup_recovery", core::to_json(ws.startup_recovery_report()));
            out.set("stats", core::to_json(ws.storage_stats()));
            std::cout << out.dump(2) << '\n';
            return 0;
        }

        if (cmd == "status") {
            // Default read-only so status never triggers recovery or contends with active mounts (fixes P1-4).
            const bool ro = !args.has("recover");
            SqliteWorkspace ws(parse_options(args, ro));
            auto out = json::Value::object();
            out.set("status", "ok");
            out.set("branch", ws.branch_name());
            out.set("head_revision", ws.head_revision());
            out.set("startup_recovery", core::to_json(ws.startup_recovery_report()));
            auto branches = json::Value::array();
            for (const auto& b : ws.list_branches()) branches.push_back(core::to_json(b));
            out.set("branches", std::move(branches));
            out.set("stats", core::to_json(ws.storage_stats()));
            std::cout << out.dump(2) << '\n';
            return 0;
        }

        if (cmd == "write") {
            SqliteWorkspace ws(parse_options(args, false));
            const auto actor = parse_actor(args);
            const auto rel = core::normalize_utf8_relpath(args.get("path"));
            if (rel.empty()) throw std::runtime_error("missing --path");
            const auto payload = load_payload(args);
            const bool flush_req = args.has("flush");
            FileId fid = 0;
            std::uint64_t written_at = 0;
            bool committed = false;
            bool wal_checkpointed = false;
            // Single atomic transaction: validates path/offset/capacity BEFORE any mutation (fixes P0-4).
            const auto wr = ws.atomic_write_path(rel, args.get_u64("offset", 0), payload,
                                                 args.has("append"), args.has("truncate"), true,
                                                 flush_req, actor, &fid, &written_at,
                                                 &committed, &wal_checkpointed);
            const std::string flush_status = !flush_req ? "not_requested"
                                                        : (wal_checkpointed ? "ok" : "busy");
            const bool overall_ok = (wr.status == Status::ok) && (!flush_req || wal_checkpointed);
            auto out = json::Value::object();
            out.set("status", wr.status != Status::ok ? core::status_to_string(wr.status)
                                                      : (overall_ok ? "ok" : "flush_busy"));
            out.set("write_status", core::status_to_string(wr.status));
            out.set("committed", committed);
            out.set("flush_status", flush_status);
            out.set("wal_checkpointed", wal_checkpointed);
            out.set("file_id", fid);
            out.set("path", rel);
            out.set("written_at", written_at);
            out.set("transferred", wr.transferred);
            out.set("before_version", wr.before.value_or(""));
            out.set("after_version", wr.after.value_or(""));
            out.set("sequence", wr.sequence.value_or(0));
            out.set("head_revision", ws.head_revision());
            if (wr.status == Status::ok) {
                const auto info = ws.get_content_at_revision(ws.head_revision(), rel);
                if (info.status == Status::ok) out.set("content_sha256", info.content_sha256);
            }
            std::cout << out.dump(2) << '\n';
            return overall_ok ? 0 : 1;
        }

        if (cmd == "read") {
            SqliteWorkspace ws(parse_options(args, false));
            const auto actor = parse_actor(args);
            if (!actor.session.empty() && args.has("task")) {
                ws.set_active_task_id(actor.session, args.get("task"));
            }
            const auto rel = core::normalize_utf8_relpath(args.get("path"));
            if (rel.empty()) throw std::runtime_error("missing --path");
            const auto wide = core::utf8_to_wide(rel);
            if (!wide) throw std::runtime_error("invalid UTF-8 --path");
            WorkspaceBackend::FileInfo finfo{};
            const auto opened = ws.open_file(*wide, false, &finfo, actor);
            if (opened.status != Status::ok) {
                auto out = json::Value::object();
                out.set("status", core::status_to_string(opened.status));
                std::cout << out.dump(2) << '\n';
                return 1;
            }
            const auto offset = args.get_u64("offset", 0);
            const auto length = args.has("length") ? args.get_u64("length", 0)
                                                   : static_cast<std::uint64_t>(finfo.size);
            const auto rr = ws.read(opened.open, offset, length, actor);
            ws.close(opened.open);

            auto out = json::Value::object();
            out.set("status", core::status_to_string(rr.status));
            out.set("file_id", opened.file);
            out.set("path", rel);
            out.set("offset", offset);
            out.set("length", static_cast<std::uint64_t>(rr.bytes.size()));
            out.set("version", rr.version.value_or(""));
            out.set("sequence", rr.sequence.value_or(0));
            out.set("sha256", Sha256::hash_hex(rr.bytes));
            attach_payload_fields(out, rr.bytes);
            std::cout << out.dump(2) << '\n';
            return rr.status == Status::ok ? 0 : 1;
        }

        if (cmd == "delete") {
            SqliteWorkspace ws(parse_options(args, false));
            const auto actor = parse_actor(args);
            const auto rel = core::normalize_utf8_relpath(args.get("path"));
            const auto wide = core::utf8_to_wide(rel);
            if (!wide || wide->empty()) throw std::runtime_error("missing --path");
            const auto opened = ws.open_file(*wide, true, nullptr, actor);
            if (opened.status != Status::ok) {
                auto out = json::Value::object();
                out.set("status", core::status_to_string(opened.status));
                std::cout << out.dump(2) << '\n';
                return 1;
            }
            const auto res = ws.unlink(opened.open, *wide);
            ws.close(opened.open);
            auto out = json::Value::object();
            out.set("status", core::status_to_string(res.status));
            out.set("file_id", opened.file);
            out.set("sequence", res.sequence);
            out.set("head_revision", ws.head_revision());
            std::cout << out.dump(2) << '\n';
            return res.status == Status::ok ? 0 : 1;
        }

        if (cmd == "rename") {
            SqliteWorkspace ws(parse_options(args, false));
            const auto actor = parse_actor(args);
            const auto old_rel = core::normalize_utf8_relpath(args.get("from"));
            const auto new_rel = core::normalize_utf8_relpath(args.get("to"));
            const auto old_w = core::utf8_to_wide(old_rel);
            const auto new_w = core::utf8_to_wide(new_rel);
            if (!old_w || !new_w || old_w->empty() || new_w->empty()) {
                throw std::runtime_error("missing --from or --to");
            }
            const auto opened = ws.open_file(*old_w, true, nullptr, actor);
            if (opened.status != Status::ok) {
                auto out = json::Value::object();
                out.set("status", core::status_to_string(opened.status));
                std::cout << out.dump(2) << '\n';
                return 1;
            }
            const auto res = ws.rename(opened.open, *old_w, *new_w, args.has("replace"),
                                       core::kMaxRelativePathLength);
            ws.close(opened.open);
            auto out = json::Value::object();
            out.set("status", core::status_to_string(res.status));
            out.set("file_id", opened.file);
            out.set("replaced_file_id", res.replaced);
            out.set("sequence", res.sequence);
            out.set("head_revision", ws.head_revision());
            std::cout << out.dump(2) << '\n';
            return res.status == Status::ok ? 0 : 1;
        }

        if (cmd == "tree") {
            SqliteWorkspace ws(parse_options(args, true));
            std::uint64_t rev = ws.head_revision();
            if (const auto t = args.opt("target")) {
                const auto resolved = ws.resolve_target(*t, ws.branch_name());
                if (!resolved) {
                    auto out = json::Value::object();
                    out.set("status", "not_found");
                    out.set("error", "target not found: " + *t);
                    std::cout << out.dump(2) << '\n';
                    return 1;
                }
                rev = *resolved;
            } else if (args.has("rev")) {
                rev = args.get_u64("rev");
            }
            const auto res = ws.list_tree_checked(rev);
            auto arr = json::Value::array();
            for (const auto& e : res.entries) arr.push_back(core::to_json(e));
            auto out = json::Value::object();
            out.set("status", core::status_to_string(res.status));
            out.set("revision_id", rev);
            out.set("entries", std::move(arr));
            if (!res.error.empty()) out.set("error", res.error);
            std::cout << out.dump(2) << '\n';
            return res.status == Status::ok ? 0 : 1;
        }

        if (cmd == "content") {
            SqliteWorkspace ws(parse_options(args, true));
            std::uint64_t rev = ws.head_revision();
            if (const auto t = args.opt("target")) {
                const auto resolved = ws.resolve_target(*t, ws.branch_name());
                if (!resolved) throw std::runtime_error("target not found: " + *t);
                rev = *resolved;
            } else if (args.has("rev")) {
                rev = args.get_u64("rev");
            }
            const auto rel = core::normalize_utf8_relpath(args.get("path"));
            const auto res = ws.get_content_at_revision(rev, rel);
            auto out = json::Value::object();
            out.set("status", core::status_to_string(res.status));
            out.set("file_id", res.file_id);
            out.set("revision_id", res.revision_id);
            out.set("path", res.path);
            out.set("version", res.version);
            out.set("content_sha256", res.content_sha256);
            out.set("size", static_cast<std::uint64_t>(res.bytes.size()));
            attach_payload_fields(out, res.bytes);
            if (!res.error.empty()) out.set("error", res.error);
            std::cout << out.dump(2) << '\n';
            return res.status == Status::ok ? 0 : 1;
        }

        if (cmd == "history") {
            SqliteWorkspace ws(parse_options(args, true));
            HistoryQuery q;
            q.branch = args.opt("branch");
            q.path = args.opt("path");
            if (args.has("file-id")) q.file_id = args.get_u64("file-id");
            q.session = args.opt("session");
            q.op = args.opt("op");
            q.limit = static_cast<std::size_t>(args.get_u64("limit", 500));
            auto arr = json::Value::array();
            for (const auto& e : ws.query_history(q)) arr.push_back(core::to_json(e));
            auto out = json::Value::object();
            out.set("status", "ok");
            out.set("events", std::move(arr));
            std::cout << out.dump(2) << '\n';
            return 0;
        }

        if (cmd == "revisions") {
            SqliteWorkspace ws(parse_options(args, true));
            auto arr = json::Value::array();
            for (const auto& r : ws.list_revisions(args.opt("branch"),
                                                   static_cast<std::size_t>(args.get_u64("limit", 200)))) {
                arr.push_back(core::to_json(r));
            }
            auto out = json::Value::object();
            out.set("status", "ok");
            out.set("revisions", std::move(arr));
            std::cout << out.dump(2) << '\n';
            return 0;
        }

        if (cmd == "diff") {
            SqliteWorkspace ws(parse_options(args, true));
            const auto from_rev = ws.resolve_target(args.get("from"), ws.branch_name());
            const auto to_rev = ws.resolve_target(args.get("to"), ws.branch_name());
            if (!from_rev || !to_rev) {
                throw std::runtime_error("invalid --from or --to revision/checkpoint");
            }
            const auto res = ws.diff_revisions(*from_rev, *to_rev);
            std::cout << core::to_json(res).dump(2) << '\n';
            return res.status == Status::ok ? 0 : 1;
        }

        if (cmd == "checkpoint") {
            SqliteWorkspace ws(parse_options(args, false));
            const auto res = ws.create_checkpoint(args.get("name"), args.get("request-id"),
                                                  parse_actor(args), args.opt("git-head"));
            std::cout << core::to_json(res).dump(2) << '\n';
            return res.status == Status::ok ? 0 : 1;
        }

        if (cmd == "checkpoints") {
            SqliteWorkspace ws(parse_options(args, true));
            auto arr = json::Value::array();
            for (const auto& c : ws.list_checkpoints(args.opt("branch"))) {
                arr.push_back(core::to_json(c));
            }
            auto out = json::Value::object();
            out.set("status", "ok");
            out.set("checkpoints", std::move(arr));
            std::cout << out.dump(2) << '\n';
            return 0;
        }

        if (cmd == "restore") {
            SqliteWorkspace ws(parse_options(args, false));
            const auto res = ws.restore_to(args.get("target"), args.get("request-id"),
                                           parse_actor(args));
            std::cout << core::to_json(res).dump(2) << '\n';
            return res.status == Status::ok ? 0 : 1;
        }

        if (cmd == "fork") {
            SqliteWorkspace ws(parse_options(args, false));
            const auto res = ws.fork_branch(args.get("source"), args.get("new-branch"),
                                            args.get("request-id"), parse_actor(args),
                                            args.opt("git-head"));
            std::cout << core::to_json(res).dump(2) << '\n';
            return res.status == Status::ok ? 0 : 1;
        }

        if (cmd == "branches") {
            SqliteWorkspace ws(parse_options(args, true));
            auto arr = json::Value::array();
            for (const auto& b : ws.list_branches()) arr.push_back(core::to_json(b));
            auto out = json::Value::object();
            out.set("status", "ok");
            out.set("branches", std::move(arr));
            std::cout << out.dump(2) << '\n';
            return 0;
        }

        if (cmd == "readset") {
            SqliteWorkspace ws(parse_options(args, true));
            auto arr = json::Value::array();
            for (const auto& e : ws.query_readset(args.opt("session"), args.opt("task"),
                                                  args.opt("branch"))) {
                arr.push_back(core::to_json(e));
            }
            auto out = json::Value::object();
            out.set("status", "ok");
            out.set("entries", std::move(arr));
            std::cout << out.dump(2) << '\n';
            return 0;
        }

        if (cmd == "knowledge-record") {
            SqliteWorkspace ws(parse_options(args, false));
            KnowledgeInput in;
            in.knowledge_id = args.get("id");
            in.kind = args.get("kind", "test_report");
            in.session = args.get("session");
            in.task_id = args.get("task");
            in.branch = args.get("branch", "main");
            in.command = args.get("command");
            in.tool_version = args.get("tool-version");
            in.exit_code = args.get_int("exit-code", 0);
            in.summary = args.get("summary");
            in.coverage_complete = !args.has("incomplete-coverage");
            in.coverage_note = args.get("coverage-note");
            KnowledgeRecord rec;
            const auto st = ws.record_knowledge(in, &rec);
            auto out = json::Value::object();
            out.set("status", core::status_to_string(st));
            if (st == Status::ok) out.set("record", core::to_json(rec));
            std::cout << out.dump(2) << '\n';
            return st == Status::ok ? 0 : 1;
        }

        if (cmd == "knowledge-show") {
            SqliteWorkspace ws(parse_options(args, true));
            const auto eval = ws.evaluate_knowledge(args.get("id"), args.opt("branch"));
            std::cout << core::to_json(eval).dump(2) << '\n';
            return eval.status == Status::ok ? 0 : 1;
        }

        if (cmd == "verify") {
            SqliteWorkspace ws(parse_options(args, !args.has("recover")));
            const auto rep = ws.verify_integrity();
            auto out = core::to_json(rep);
            out.set("startup_recovery", core::to_json(ws.startup_recovery_report()));
            std::cout << out.dump(2) << '\n';
            return rep.ok ? 0 : 1;
        }

        if (cmd == "stats") {
            SqliteWorkspace ws(parse_options(args, true));
            std::cout << core::to_json(ws.storage_stats()).dump(2) << '\n';
            return 0;
        }

        if (cmd == "fault-op") {
            SqliteWorkspace ws(parse_options(args, false));
            const auto op = args.get("op");
            const auto fp = parse_fault_point(args.get("fault-point"));
            const auto ready_file = args.get("fault-ready");
            const auto release_file = args.get("fault-release");
            const auto timeout_ms = args.get_u64("fault-timeout-ms", 15000);
            const auto stage_filter = args.get("fault-stage");
            install_fault_barrier(ws, fp, stage_filter, ready_file, release_file, timeout_ms);
            const auto actor = parse_actor(args);

            if (op == "pending-only") {
                const auto op_id = args.get("op-id", "temp-op-1");
                ws.register_pending_operation(op_id, "staging_export", "test incomplete staging op");
                auto j = json::Value::object();
                j.set("stage", "pending_registered");
                j.set("op_id", op_id);
                write_ready_marker(ready_file, j);
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
                while (std::chrono::steady_clock::now() < deadline) {
                    if (!release_file.empty() && std::filesystem::exists(core::host_fs_path(release_file))) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                ws.complete_pending_operation(op_id, "completed");
                std::cout << "{\"status\":\"ok\",\"op\":\"pending-only\"}\n";
                return 0;
            }
            if (op == "hold-lock") {
                auto j = json::Value::object();
                j.set("stage", "lock_held");
                j.set("branch", ws.branch_name());
                write_ready_marker(ready_file, j);
                const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
                while (std::chrono::steady_clock::now() < deadline) {
                    if (!release_file.empty() && std::filesystem::exists(core::host_fs_path(release_file))) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                }
                std::cout << "{\"status\":\"ok\",\"op\":\"hold-lock\"}\n";
                return 0;
            }
            if (op == "write") {
                const auto rel = core::normalize_utf8_relpath(args.get("path"));
                const auto payload = load_payload(args);
                FileId fid = 0;
                const auto wr = ws.atomic_write_path(rel, args.get_u64("offset", 0), payload,
                                                     args.has("append"), args.has("truncate"), true,
                                                     args.has("flush"), actor, &fid, nullptr);
                auto out = json::Value::object();
                out.set("status", core::status_to_string(wr.status));
                out.set("file_id", fid);
                out.set("after_version", wr.after.value_or(""));
                out.set("sequence", wr.sequence.value_or(0));
                std::cout << out.dump(2) << '\n';
                return wr.status == Status::ok ? 0 : 1;
            }
            if (op == "checkpoint") {
                const auto res = ws.create_checkpoint(args.get("name"), args.get("request-id"),
                                                      actor, args.opt("git-head"));
                std::cout << core::to_json(res).dump(2) << '\n' << std::flush;
                if (args.has("hold-after-reply")) {
                    auto j = json::Value::object();
                    j.set("stage", "after_reply_sent");
                    j.set("checkpoint", res.checkpoint.name);
                    write_ready_marker(ready_file, j);
                    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
                    while (std::chrono::steady_clock::now() < deadline) {
                        if (!release_file.empty() && std::filesystem::exists(core::host_fs_path(release_file))) break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    }
                }
                return res.status == Status::ok ? 0 : 1;
            }
            if (op == "restore") {
                const auto res = ws.restore_to(args.get("target"), args.get("request-id"), actor);
                std::cout << core::to_json(res).dump(2) << '\n';
                return res.status == Status::ok ? 0 : 1;
            }
            if (op == "fork") {
                const auto res = ws.fork_branch(args.get("source"), args.get("new-branch"),
                                                args.get("request-id"), actor, args.opt("git-head"));
                std::cout << core::to_json(res).dump(2) << '\n';
                return res.status == Status::ok ? 0 : 1;
            }
            throw std::runtime_error("unknown fault-op: " + op);
        }

#ifdef _WIN32
        if (cmd == "pipe-serve") {
            SqliteWorkspace ws(parse_options(args, false));
            const auto pipe_short = args.get("pipe");
            if (pipe_short.empty()) throw std::runtime_error("missing --pipe <name>");
            const auto pipe_wide = core::utf8_to_wide("\\\\.\\pipe\\" + pipe_short);
            if (!pipe_wide) throw std::runtime_error("invalid --pipe name");
            const auto ready_file = args.get("ready-file");
            const auto stop_file = args.get("stop-file");
            const auto duration_ms = args.get_u64("duration-ms", 30000);
            std::atomic<bool> stop_requested{false};
            core::TrustedSessionRegistry sessions;

            core::RpcHooks hooks;
            hooks.sessions = &sessions;
            hooks.on_shutdown_requested = [&]() { stop_requested.store(true); };

            core::WinNamedPipeServer server(
                *pipe_wide, [&](const json::Value& req, std::uint32_t client_pid) {
                    return core::dispatch_admin_rpc(ws, req, client_pid, hooks);
                });

            std::string serr;
            if (!server.start(&serr)) throw std::runtime_error(serr);
            if (!ready_file.empty()) {
                auto rj = json::Value::object();
                rj.set("pipe", pipe_short);
                rj.set("branch", ws.branch_name());
                write_ready_marker(ready_file, rj);
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(duration_ms);
            while (!stop_requested.load() && std::chrono::steady_clock::now() < deadline) {
                if (!stop_file.empty() && std::filesystem::exists(core::host_fs_path(stop_file))) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            server.stop();
            std::cout << "{\"status\":\"ok\",\"pipe_stopped\":true}\n";
            return 0;
        }

        if (cmd == "pipe-call") {
            const auto pipe_short = args.get("pipe");
            const auto pipe_wide = core::utf8_to_wide("\\\\.\\pipe\\" + pipe_short);
            if (!pipe_wide || pipe_short.empty()) throw std::runtime_error("invalid or missing --pipe");

            json::Value req = json::Value::object();
            if (args.has("json")) {
                const auto parsed = json::Value::parse(args.get("json"));
                if (!parsed || !parsed->is_object()) throw std::runtime_error("invalid --json");
                req = *parsed;
            } else if (args.has("op")) {
                req.set("protocol_version", 1);
                req.set("op", args.get("op"));
                if (const auto v = args.opt("name")) req.set("name", *v);
                if (const auto v = args.opt("target")) req.set("target", *v);
                if (const auto v = args.opt("source")) req.set("source", *v);
                if (const auto v = args.opt("new-branch")) req.set("new_branch", *v);
                if (const auto v = args.opt("request-id")) req.set("request_id", *v);
                if (const auto v = args.opt("req-id")) req.set("request_id", *v);
                if (const auto v = args.opt("git-head")) req.set("git_head", *v);
                if (const auto v = args.opt("branch")) req.set("branch", *v);
                if (const auto v = args.opt("path")) req.set("path", *v);
                if (const auto v = args.opt("from")) req.set("from", *v);
                if (const auto v = args.opt("to")) req.set("to", *v);
                if (const auto v = args.opt("session")) req.set("session", *v);
                if (const auto v = args.opt("task")) req.set("task_id", *v);
                if (const auto v = args.opt("id")) req.set("knowledge_id", *v);
                if (const auto v = args.opt("tool")) req.set("tool", *v);
                if (args.has("pid")) req.set("pid", args.get_u64("pid"));
                if (args.has("rev")) req.set("rev", args.get_u64("rev"));
                if (args.has("limit")) req.set("limit", args.get_u64("limit"));
            } else {
                throw std::runtime_error("supply either --json '{...}' or --op <op>");
            }

            std::string err;
            const auto timeout_ms = static_cast<std::uint32_t>(args.get_u64("timeout-ms", 5000));
            const auto resp = core::WinNamedPipeServer::send_request(*pipe_wide, req, timeout_ms, &err);
            if (!resp) throw std::runtime_error(err);
            std::cout << resp->dump(2) << '\n';
            bool ok = true;
            if (const auto* st = resp->get("status"); st && st->is_string()) {
                ok = (st->as_string() == "ok");
            }
            if (const auto* okf = resp->get("ok"); okf && okf->is_bool()) {
                ok = ok && okf->as_bool(false);
            }
            return ok ? 0 : 1;
        }
#endif

        print_usage();
        return 2;
    } catch (const std::exception& ex) {
        auto err = json::Value::object();
        err.set("status", "error");
        err.set("error", ex.what());
        std::cerr << err.dump(2) << '\n';
        return 1;
    }
}

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    std::vector<std::string> utf8_args;
    utf8_args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) {
        const auto conv = core::wide_to_utf8_checked(argv[i]);
        if (!conv) {
            std::cerr << "{\"status\":\"error\",\"error\":\"invalid UTF-16 command line argument\"}\n";
            return 2;
        }
        utf8_args.push_back(*conv);
    }
    return run_main(utf8_args);
}
#else
int main(int argc, char** argv) {
    std::vector<std::string> args;
    args.reserve(static_cast<std::size_t>(argc));
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    return run_main(args);
}
#endif
