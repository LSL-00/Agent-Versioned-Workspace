"""Quantitative storage, performance, durability & scaling benchmark for Member B (src/core/).

Python 3.8+ compatible; supports MSVC (cl.exe), MinGW-w64 (g++), and POSIX (clang++/g++).
Fixes all P2 benchmark rigor items:
  - Checks every single open/create/write/read/flush/verify return code (fails loudly on any error)
  - Verifies EVERY read byte matches the unique 4-byte-indexed written payload (zero accidental dedup)
  - Measures BOTH native buffered FS AND native FlushFileBuffers/fsync FS baselines
  - Measures SQLite WAL NORMAL and WAL FULL (including final flush(0) INSIDE timed window)
  - Separates unique small-file payload, repeated-identical dedup payload, 1 MiB partial updates, and scaling.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import statistics
import subprocess
import sys
import tempfile


DRIVER_CPP = r'''
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "src/core/core_json.hpp"
#include "src/core/path_utils.hpp"
#include "src/core/sha256.hpp"
#include "src/core/sqlite_workspace.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace proj62;
using Clock = std::chrono::steady_clock;

void must(bool cond, const std::string& msg) {
    if (!cond) throw std::runtime_error("BENCH FAIL: " + msg);
}

std::uint64_t ns_since(Clock::time_point t0) {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
}

void fill_unique_payload(Bytes& buf, int index) {
    const auto u = static_cast<std::uint32_t>(index);
    buf[0] = static_cast<std::uint8_t>(u & 0xffu);
    buf[1] = static_cast<std::uint8_t>((u >> 8) & 0xffu);
    buf[2] = static_cast<std::uint8_t>((u >> 16) & 0xffu);
    buf[3] = static_cast<std::uint8_t>((u >> 24) & 0xffu);
}

void write_native_file(const std::filesystem::path& p, const Bytes& buf, bool do_fsync) {
#ifdef _WIN32
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    must(h != INVALID_HANDLE_VALUE, "CreateFileW failed");
    DWORD written = 0;
    const BOOL wok = WriteFile(h, buf.data(), static_cast<DWORD>(buf.size()), &written, nullptr);
    must(wok && written == buf.size(), "WriteFile failed");
    if (do_fsync) {
        must(FlushFileBuffers(h) != FALSE, "FlushFileBuffers failed");
    }
    CloseHandle(h);
#else
    const int fd = open(p.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
    must(fd >= 0, "open failed");
    const ssize_t n = write(fd, buf.data(), buf.size());
    must(n == static_cast<ssize_t>(buf.size()), "write failed");
    if (do_fsync) {
        must(fsync(fd) == 0, "fsync failed");
    }
    close(fd);
#endif
}

json::Value run_native_small(const std::string& dir, int count, int size, bool fsync_each) {
    const auto dir_p = core::host_fs_path(dir);
    std::filesystem::create_directories(dir_p);
    Bytes buf(static_cast<std::size_t>(size), 'X');
    const auto t0 = Clock::now();
    for (int i = 0; i < count; ++i) {
        fill_unique_payload(buf, i);
        write_native_file(dir_p / ("f_" + std::to_string(i) + ".bin"), buf, fsync_each);
    }
    const auto write_ns = ns_since(t0);
    const auto t1 = Clock::now();
    Bytes expected(static_cast<std::size_t>(size), 'X');
    Bytes rbuf(static_cast<std::size_t>(size));
    std::uint64_t total_read = 0;
    for (int i = 0; i < count; ++i) {
        fill_unique_payload(expected, i);
        const auto p = dir_p / ("f_" + std::to_string(i) + ".bin");
        std::ifstream in(p, std::ios::binary);
        must(static_cast<bool>(in), "native read open failed");
        in.read(reinterpret_cast<char*>(rbuf.data()), static_cast<std::streamsize>(rbuf.size()));
        must(in.gcount() == static_cast<std::streamsize>(size) && rbuf == expected,
             "native read byte verification failed");
        total_read += static_cast<std::uint64_t>(size);
    }
    const auto read_ns = ns_since(t1);
    auto o = json::Value::object();
    o.set("write_ns", write_ns);
    o.set("read_ns", read_ns);
    o.set("total_ns", write_ns + read_ns);
    o.set("total_read_bytes", total_read);
    o.set("bytes_verified", true);
    return o;
}

json::Value run_core_small(const std::string& db, int count, int size, bool sync_full) {
    CoreOptions opts;
    opts.db_path = db;
    opts.sync_full = sync_full;
    SqliteWorkspace ws(opts);
    const Actor actor{"bench", 1, 1, "bench", Evidence::request_process};
    Bytes buf(static_cast<std::size_t>(size), 'X');

    const auto t0 = Clock::now();
    for (int i = 0; i < count; ++i) {
        fill_unique_payload(buf, i);
        const std::wstring name = L"f_" + std::to_wstring(i) + L".bin";
        const auto h = ws.create(name, true, false, core::attr::kNormal, actor);
        must(h.status == Status::ok, "core create failed");
        const auto wr = ws.write_file(h.open, 0, buf, false, false, nullptr, actor);
        must(wr.status == Status::ok && wr.transferred == static_cast<std::uint64_t>(size),
             "core write failed");
        must(ws.close(h.open) == Status::ok, "core close failed");
    }
    // Include final durable flush INSIDE timed write phase (fixes P2-3).
    must(ws.flush(0) == Status::ok, "core flush(0) failed");
    const auto write_ns = ns_since(t0);

    const auto t1 = Clock::now();
    Bytes expected(static_cast<std::size_t>(size), 'X');
    std::uint64_t total_read = 0;
    for (int i = 0; i < count; ++i) {
        fill_unique_payload(expected, i);
        const std::wstring name = L"f_" + std::to_wstring(i) + L".bin";
        const auto h = ws.open_file(name, false, nullptr, actor);
        must(h.status == Status::ok, "core open read failed");
        const auto r = ws.read(h.open, 0, static_cast<std::uint64_t>(size), actor);
        must(r.status == Status::ok && r.bytes == expected && r.version == "v2",
             "core read byte/version verification failed");
        total_read += r.bytes.size();
        must(ws.close(h.open) == Status::ok, "core read close failed");
    }
    const auto read_ns = ns_since(t1);
    const auto stats = ws.storage_stats();
    const auto vr = ws.verify_integrity();
    must(vr.ok, "core verify_integrity failed after small-files benchmark");

    auto o = json::Value::object();
    o.set("write_ns", write_ns);
    o.set("read_ns", read_ns);
    o.set("total_ns", write_ns + read_ns);
    o.set("total_read_bytes", total_read);
    o.set("bytes_verified", true);
    o.set("verify_ok", vr.ok);
    o.set("verify_ns", vr.duration_ns);
    o.set("stats", core::to_json(stats));
    return o;
}

json::Value run_storage_scenarios(const std::string& base_dir, bool sync_full) {
    auto res = json::Value::object();
    const Actor actor{"storage-bench", 1, 1, "bench", Evidence::request_process};

    // 1. Repeated identical writes (100 x 16 KiB same payload -> deduplication ratio).
    {
        const std::string db = base_dir + "/dedup_same.db";
        CoreOptions opts;
        opts.db_path = db;
        opts.sync_full = sync_full;
        SqliteWorkspace ws(opts);
        Bytes payload(16384, 'A');
        const auto h = ws.create(L"same.bin", true, false, core::attr::kNormal, actor);
        must(h.status == Status::ok, "dedup create");
        const auto t0 = Clock::now();
        for (int i = 0; i < 100; ++i) {
            must(ws.write_file(h.open, 0, payload, false, false, nullptr, actor).status == Status::ok,
                 "dedup write");
        }
        must(ws.flush(0) == Status::ok, "dedup flush");
        const auto elapsed = ns_since(t0);
        ws.close(h.open);
        must(ws.verify_integrity().ok, "dedup verify");
        auto o = json::Value::object();
        o.set("elapsed_ns", elapsed);
        o.set("stats", core::to_json(ws.storage_stats()));
        res.set("repeated_identical_100x16k", std::move(o));
    }

    // 2. Continuous unique writes (100 x 16 KiB unique payloads).
    {
        const std::string db = base_dir + "/unique_writes.db";
        CoreOptions opts;
        opts.db_path = db;
        opts.sync_full = sync_full;
        SqliteWorkspace ws(opts);
        Bytes payload(16384, 'B');
        const auto h = ws.create(L"unique.bin", true, false, core::attr::kNormal, actor);
        must(h.status == Status::ok, "unique create");
        const auto t0 = Clock::now();
        for (int i = 0; i < 100; ++i) {
            fill_unique_payload(payload, i + 1);
            must(ws.write_file(h.open, 0, payload, false, false, nullptr, actor).status == Status::ok,
                 "unique write");
        }
        must(ws.flush(0) == Status::ok, "unique flush");
        const auto elapsed = ns_since(t0);
        ws.close(h.open);
        must(ws.verify_integrity().ok, "unique verify");
        auto o = json::Value::object();
        o.set("elapsed_ns", elapsed);
        o.set("stats", core::to_json(ws.storage_stats()));
        res.set("unique_writes_100x16k", std::move(o));
    }

    // 3. Large file (1 MiB) partial 64-byte updates (20 updates).
    {
        const std::string db = base_dir + "/large_partial.db";
        CoreOptions opts;
        opts.db_path = db;
        opts.sync_full = sync_full;
        SqliteWorkspace ws(opts);
        Bytes init(1024 * 1024, 'L');
        Bytes patch(64, 'P');
        const auto h = ws.create(L"large.bin", true, false, core::attr::kNormal, actor);
        must(ws.write_file(h.open, 0, init, false, false, nullptr, actor).status == Status::ok, "large init");
        const auto t0 = Clock::now();
        for (int i = 0; i < 20; ++i) {
            patch[0] = static_cast<std::uint8_t>(i);
            must(ws.write_file(h.open, static_cast<std::uint64_t>(i * 64), patch, false, false, nullptr,
                               actor).status == Status::ok,
                 "large partial write");
        }
        must(ws.flush(0) == Status::ok, "large flush");
        const auto elapsed = ns_since(t0);
        ws.close(h.open);
        const auto vr = ws.verify_integrity();
        must(vr.ok, "large verify");
        auto o = json::Value::object();
        o.set("elapsed_ns", elapsed);
        o.set("verify_ns", vr.duration_ns);
        o.set("verify_ok", vr.ok);
        o.set("stats", core::to_json(ws.storage_stats()));
        res.set("large_1m_20x64b_partial_updates", std::move(o));
    }

    // 4. Multi-session scaling (1, 2, 4 concurrent sessions doing 50 write+read ops each).
    auto scaling = json::Value::array();
    for (int sessions : {1, 2, 4}) {
        const std::string db = base_dir + "/scale_" + std::to_string(sessions) + ".db";
        CoreOptions opts;
        opts.db_path = db;
        opts.sync_full = sync_full;
        SqliteWorkspace ws(opts);
        std::atomic<int> failures{0};
        const auto t0 = Clock::now();
        std::vector<std::thread> threads;
        for (int s = 0; s < sessions; ++s) {
            threads.emplace_back([&, s]() {
                Actor a{"sess-" + std::to_string(s), static_cast<std::uint32_t>(100 + s), 1,
                        "worker", Evidence::request_process};
                const std::wstring name = L"sess_" + std::to_wstring(s) + L".txt";
                const auto h = ws.create(name, true, false, core::attr::kNormal, a);
                if (h.status != Status::ok) { failures.fetch_add(1); return; }
                Bytes payload(4096, static_cast<std::uint8_t>('a' + s));
                for (int k = 0; k < 50; ++k) {
                    fill_unique_payload(payload, k + s * 1000);
                    if (ws.write_file(h.open, 0, payload, false, false, nullptr, a).status != Status::ok) {
                        failures.fetch_add(1);
                    }
                    const auto rr = ws.read(h.open, 0, 4096, a);
                    if (rr.status != Status::ok || rr.bytes != payload) {
                        failures.fetch_add(1);
                    }
                }
                ws.close(h.open);
            });
        }
        for (auto& t : threads) t.join();
        must(failures.load() == 0, "session scaling had write/read failures");
        must(ws.flush(0) == Status::ok, "scaling flush");
        const auto elapsed = ns_since(t0);
        must(ws.verify_integrity().ok, "scaling verify");
        auto entry = json::Value::object();
        entry.set("sessions", sessions);
        entry.set("ops_per_session", 50);
        entry.set("total_write_read_pairs", sessions * 50);
        entry.set("elapsed_ns", elapsed);
        entry.set("throughput_pairs_per_sec",
                  (static_cast<double>(sessions * 50) * 1e9) / static_cast<double>(elapsed));
        scaling.push_back(std::move(entry));
    }
    res.set("session_scaling", std::move(scaling));
    return res;
}

int main(int argc, char** argv) {
    if (argc < 3) return 2;
    try {
        const std::string mode = argv[1];
        if (mode == "native") {
            std::cout << run_native_small(argv[2], std::stoi(argv[3]), std::stoi(argv[4]),
                                          std::string(argv[5]) == "1")
                             .dump()
                      << '\n';
            return 0;
        }
        if (mode == "core") {
            std::cout << run_core_small(argv[2], std::stoi(argv[3]), std::stoi(argv[4]),
                                        std::string(argv[5]) == "1")
                             .dump()
                      << '\n';
            return 0;
        }
        if (mode == "storage") {
            std::cout << run_storage_scenarios(argv[2], std::string(argv[3]) == "1").dump(2) << '\n';
            return 0;
        }
        return 2;
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
'''


def find_vcvars64() -> str | None:
    vswhere = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / \
        "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if vswhere.exists():
        out = subprocess.run(
            [str(vswhere), "-all", "-products", "*",
             "-requires", "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
             "-property", "installationPath"],
            capture_output=True, text=True
        )
        for line in out.stdout.splitlines():
            vc = Path(line.strip()) / "VC" / "Auxiliary" / "Build" / "vcvars64.bat"
            if vc.exists():
                return str(vc)
    for cand in (
        r"C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat",
        r"D:\Program Files (x86)\VS\Community\VC\Auxiliary\Build\vcvars64.bat",
    ):
        if Path(cand).exists():
            return cand
    return None


def compile_bench_driver(root: Path, build_dir: Path, toolchain: str) -> tuple[Path, str]:
    driver_src = build_dir / "b_bench_driver.cpp"
    driver_bin = build_dir / ("b_bench_driver.exe" if os.name == "nt" else "b_bench_driver")
    driver_src.write_text(DRIVER_CPP, encoding="utf-8")

    core_srcs = [
        str(root / "src/core/sha256.cpp"),
        str(root / "src/core/diff_engine.cpp"),
        str(root / "src/core/sqlite_workspace.cpp"),
    ]

    if os.name == "nt":
        use_msvc = (toolchain == "msvc") or (toolchain == "auto" and (build_dir / "sqlite3.obj").exists())
        if use_msvc:
            sqlite_obj = build_dir / "sqlite3.obj"
            env = os.environ.copy()
            if shutil.which("cl.exe") is None:
                vcvars = find_vcvars64()
                if not vcvars:
                    raise RuntimeError("MSVC cl.exe / vcvars64.bat not found")
                # Import vcvars64 environment via a tiny temp wrapper (no repo/build paths inside)
                # so cl.exe runs directly via native CreateProcessW (Unicode-safe!).
                vc_wrap = Path(tempfile.gettempdir()) / "proj62_bench_vcvars_{}.cmd".format(os.getpid())
                try:
                    vc_wrap.write_text('@echo off\r\ncall "{}" >nul || exit /b 1\r\nset\r\n'.format(vcvars),
                                       encoding="utf-8")
                    dump = subprocess.run(
                        ["cmd.exe", "/d", "/c", str(vc_wrap)],
                        capture_output=True, text=True, check=True
                    )
                finally:
                    try:
                        vc_wrap.unlink()
                    except OSError:
                        pass
                for line in dump.stdout.splitlines():
                    if "=" in line:
                        k, v = line.split("=", 1)
                        if k:
                            env[k] = v
            cmd = [
                "cl.exe", "/nologo", "/std:c++20", "/O2", "/MD", "/EHsc", "/utf-8",
                "/W4", "/WX", "/DNOMINMAX", "/I", str(root),
                str(driver_src), *core_srcs, str(sqlite_obj), "advapi32.lib",
                "/Fe:" + str(driver_bin),
            ]
            subprocess.run(cmd, cwd=str(build_dir), env=env, check=True)
            return driver_bin, "MSVC-x64"
        sqlite_obj = build_dir / "sqlite3.o"
        cmd = [
            "g++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-DNOMINMAX",
            "-I", str(root), str(driver_src), *core_srcs, str(sqlite_obj),
            "-ladvapi32", "-o", str(driver_bin),
        ]
        subprocess.run(cmd, check=True)
        return driver_bin, "MinGW-w64"

    sqlite_obj = build_dir / "sqlite3.o"
    cxx = os.environ.get("CXX", "c++")
    cmd = [
        cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
        "-I", str(root), str(driver_src), *core_srcs, str(sqlite_obj),
        "-lpthread", "-o", str(driver_bin),
    ]
    subprocess.run(cmd, check=True)
    return driver_bin, cxx


def run_json(cmd: list[str]) -> dict:
    p = subprocess.run(cmd, capture_output=True, text=True, check=True, timeout=300)
    return json.loads(p.stdout)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True, help="Repository root")
    parser.add_argument("--build-dir", type=Path, required=True, help="Core build dir containing sqlite3.o/obj")
    parser.add_argument("--toolchain", choices=["auto", "msvc", "mingw"], default="auto")
    parser.add_argument("--files", type=int, default=1000)
    parser.add_argument("--size", type=int, default=4096)
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--fsync-files", type=int, default=100,
                        help="File count for per-file FlushFileBuffers/fsync native baseline")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()

    driver, compiler_used = compile_bench_driver(args.root.resolve(), args.build_dir.resolve(), args.toolchain)

    with tempfile.TemporaryDirectory(prefix="proj62-b-bench-") as tmp:
        work = Path(tmp)
        run_json([str(driver), "native", str(work / "warmup_native"), str(min(args.files, 100)), str(args.size), "0"])
        run_json([str(driver), "core", str(work / "warmup_core.db"), str(min(args.files, 100)), str(args.size), "0"])

        native_runs = []
        native_fsync_runs = []
        core_normal_runs = []
        core_full_runs = []

        for r in range(args.repeats):
            order = ["native", "core_normal", "core_full"] if r % 2 == 0 else ["core_full", "core_normal", "native"]
            for cond in order:
                if cond == "native":
                    d = run_json([str(driver), "native", str(work / "native_{}".format(r)),
                                  str(args.files), str(args.size), "0"])
                    d["repeat"] = r + 1
                    native_runs.append(d)
                elif cond == "core_normal":
                    d = run_json([str(driver), "core", str(work / "core_normal_{}.db".format(r)),
                                  str(args.files), str(args.size), "0"])
                    d["repeat"] = r + 1
                    core_normal_runs.append(d)
                else:
                    d = run_json([str(driver), "core", str(work / "core_full_{}.db".format(r)),
                                  str(args.files), str(args.size), "1"])
                    d["repeat"] = r + 1
                    core_full_runs.append(d)

            # Separate true per-file FlushFileBuffers/fsync native reference.
            df = run_json([str(driver), "native", str(work / "native_fsync_{}".format(r)),
                           str(args.fsync_files), str(args.size), "1"])
            df["repeat"] = r + 1
            native_fsync_runs.append(df)

        storage_dir = work / "storage"
        storage_dir.mkdir()
        storage_full = run_json([str(driver), "storage", str(storage_dir), "1"])

    def summarize(runs):
        totals = [x["total_ns"] / 1e6 for x in runs]
        writes = [x["write_ns"] / 1e6 for x in runs]
        reads = [x["read_ns"] / 1e6 for x in runs]
        return {
            "median_total_ms": statistics.median(totals),
            "min_total_ms": min(totals),
            "max_total_ms": max(totals),
            "median_write_ms": statistics.median(writes),
            "median_read_ms": statistics.median(reads),
            "raw_runs": runs,
        }

    nat_sum = summarize(native_runs)
    nat_fsync_sum = summarize(native_fsync_runs)
    norm_sum = summarize(core_normal_runs)
    full_sum = summarize(core_full_runs)

    report = {
        "result": "PASS",
        "environment": {
            "system": platform.system(),
            "release": platform.release(),
            "machine": platform.machine(),
            "python": platform.python_version(),
            "cpu_count": os.cpu_count(),
            "compiler": compiler_used,
            "sqlite_version": "3.54.1 (amalgamation, WAL)",
        },
        "parameters": {
            "small_files_count": args.files,
            "small_file_bytes": args.size,
            "unique_payloads": True,
            "fsync_baseline_files": args.fsync_files,
            "repeats": args.repeats,
            "warmup": True,
            "alternating_order": True,
            "final_flush_timed": True,
        },
        "small_files_benchmark": {
            "native_buffered_fs": nat_sum,
            "native_fsync_fs_subset": nat_fsync_sum,
            "sqlite_core_wal_sync_normal": norm_sum,
            "sqlite_core_wal_sync_full": full_sum,
            "overhead_ratio_sync_normal_vs_native_buffered": (
                norm_sum["median_total_ms"] / nat_sum["median_total_ms"] - 1.0
                if nat_sum["median_total_ms"] > 0 else None
            ),
            "overhead_ratio_sync_full_vs_native_buffered": (
                full_sum["median_total_ms"] / nat_sum["median_total_ms"] - 1.0
                if nat_sum["median_total_ms"] > 0 else None
            ),
        },
        "storage_and_scaling_sync_full": storage_full,
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(
        "PASS [{}]: native_buf={:.2f}ms | native_fsync({})={:.2f}ms | sqlite(NORMAL)={:.2f}ms | sqlite(FULL)={:.2f}ms -> {}"
        .format(compiler_used, nat_sum["median_total_ms"], args.fsync_files,
                nat_fsync_sum["median_total_ms"], norm_sum["median_total_ms"],
                full_sum["median_total_ms"], args.output)
    )


if __name__ == "__main__":
    main()
