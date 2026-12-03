# Persistence, recovery, and delivery evidence

Project `proj62`, integrated revision `a698881778c7db84d4b8aab730488c678a64012a`.

## Second Windows reproduction

On 2026-11-29, the integrated revision was reproduced on Windows 11 build 26100 with NTFS, Intel Core i5-12400, GCC 16.2.0, Python 3.12.4, PowerShell 7.7.0, and WinFsp 2.1.25156. The previous integrated report used a Ryzen 7 8845H host. The Git bundle passed SHA-256 verification. The second checkout was clean, with `build` and `results` absent before compilation. Both build scripts completed, and the six steps of `integrated-acceptance.ps1` exited successfully: 8 core suites, 3 CLI tests, 8 dashboard groups, 5 persistent-mount groups, 6 fault and ownership cases, and `git fsck`. W: and X: were free after the run. See the [environment](../evidence/windows/b-second-machine-20261129/environment.json), [run status](../evidence/windows/b-second-machine-20261129/status.txt), and [acceptance summary](../evidence/windows/b-second-machine-20261129/summary.json).

The initial test launch exited with Windows status `0xC0000139` before the core suite ran. An older Anaconda `libwinpthread-1.dll` appeared before the matching WinLibs DLL on `PATH`. Putting the compiler's own directory first for the test process resolved startup. The successful rerun used the binaries from the clean build.

```powershell
$compilerBin = Split-Path (Get-Command g++).Source
$winFspBin = Join-Path ${env:ProgramFiles(x86)} 'WinFsp\bin'
$env:Path = "$compilerBin;$winFspBin;$env:Path"
.\src\core\build.ps1 -Toolchain MinGW
.\src\windows-fs\build.ps1
.\scripts\integrated-acceptance.ps1
```

## Registered repair and recovery

The follow-up test uses the same compiled backend and adds a synthetic repair fixture. In the root-only registration probe, the WinFsp ReadSet captured the test child's read of the repaired version, with empty session and task fields for that child. The registered root read carried both fields. For the full scripted check, the C launcher registered the root and the fixture explicitly registered the test child using its live process ID and creation time. The two processes shared the same task ID. See the [root-only probe](../evidence/windows/b-second-machine-20261129/unregistered-child.json).

The scripted run independently reproduced the original failing test and the repaired passing tests. WinFsp callbacks and the ReadSet matched the source hashes before and after repair, and the repaired read matched the test child's PID. The knowledge evaluation reported `mixed_versions` after repair and `stale` after rollback. A new mount process opened the same database, verified the original file bytes and the persisted `stale` result, and passed integrity verification. See the [scripted result](../evidence/windows/b-second-machine-20261129/registered-repair-summary.json) and [test source hashes](../evidence/windows/b-second-machine-20261129/fixture-source-hashes.json).

The scripted mode passed. The real Codex mode is `NOT_RUN` on this host because a signed-in standalone Windows Codex CLI was unavailable. To reproduce the scripted result or run the pending mode after signing in, use the [registered repair test](../tests/c_registered_repair_truth.py) with an unused W: drive.

```powershell
python -B .\tests\c_registered_repair_truth.py --scripted
python -B .\tests\c_registered_repair_truth.py --codex C:\path\to\codex.exe
```

## Persistence model

A WinFsp mount forwards file operations to `SqliteWorkspace`. The workspace stores immutable, SHA-256-addressed whole-file objects, file versions, the current tree, and the audit and revision records in SQLite. A successful data-changing transaction publishes its object, version, tree update, and audit records together. Checkpoints bind a branch revision. Restore appends a new revision and audit records, and a fork creates a separate branch that can reuse existing immutable objects. The named-pipe interface sends online operations to the writable branch owner. See [`sqlite_workspace.cpp`](../src/core/sqlite_workspace.cpp), [`workspace_admin.hpp`](../contracts/workspace_admin.hpp), and the [B handoff](proj62-B-阶段工作总结与任务交接.md#23-提交边界wal-回填与诚实持久化口径).

With SQLite WAL and `synchronous=FULL`, a successful commit acknowledges a synchronized WAL transaction. Copying the committed pages into the main database is a separate checkpoint operation. The RPC reports `committed`, `durable`, and `wal_checkpointed` separately. Restore uses a maintenance gate to reject active handles and a request ID to make replay safe. ReadSet entries carry the observed path, version, hash, byte range, and evidence level. The knowledge evaluation uses those recorded observations and reports stale, mixed-version, or incomplete-coverage results when applicable. See [`rpc_dispatch.hpp`](../src/core/rpc_dispatch.hpp) and the [挂载层与版本核心 integration truth suite](../tests/ab_persistent_mount_truth.py).

## Measured cost and recovery

| Test scope | Workload | Measured result |
| --- | --- | --- |
| Historical B core, MinGW, WAL FULL | 100 writes of identical 16 KiB content | 1,638,400 logical historical bytes, 16,384 unique content bytes. Main DB 270,336 B, WAL 4,177,712 B at measurement time. |
| Historical B core, MinGW, WAL FULL | 100 writes of distinct 16 KiB content | 1,638,400 logical and unique content bytes. Main DB 1,953,792 B, WAL 4,194,192 B. |
| Historical B core, MinGW, WAL FULL | One 1 MiB file and twenty 64 B partial updates | 22,020,096 unique content bytes across 22 content objects. Live allocation was 1,048,576 B. Whole-file versioning accounts for the difference. |
| Historical B core, MinGW, WAL FULL | 1, 2, and 4 sessions, 50 write/read pairs per session | 433.7, 635.8, and 635.9 pairs/s. This measures the core without WinFsp or a model. |
| Integrated WinFsp mount, Ryzen 7 host | 1,000 × 4 KiB files, one warmup and three alternating measured runs per group, per-file `fsync`, identical payloads | Median 767.97 ms on NTFS and 4,894.80 ms on WinFsp + SQLite WAL FULL, or 6.37× the NTFS time. The measured interval includes writing and read-back verification. |

Sources are the [MinGW storage and scaling JSON](../evidence/windows/b-mingw-and-ab-mount/mingw_benchmark.json) and the [WinFsp benchmark JSON](../evidence/windows/dashboard-20261125/persistent-benchmark.json). Treat database, WAL, and live allocation as distinct measurements. The mount benchmark describes this small-file workload with logging and dashboard polling enabled.

Recovery evidence includes six core process-termination windows and five persistent-mount test groups. The groups cover online maintenance and idempotent replay, two simultaneously mounted branches, process termination followed by verified remount, delete-on-close intent handling, and registered ReadSet evidence and clean unmount. The historical B run measured 112.02 ms for its three-file termination and remount sequence. These tests exercise process termination and ordinary remount with the backing data available. See the [historical B integration JSON](../evidence/windows/b-mingw-and-ab-mount/ab_integration.json), the [integrated persistent suite](../evidence/windows/local-delivery-20261129/persistent.json), and the [integrated fault suite](../evidence/windows/local-delivery-20261129/fault.json).

## Third-party components and team contributions

| Component | Use and distribution in this revision | Provenance |
| --- | --- | --- |
| SQLite 3.54.1 (`3540100`) | Vendored source amalgamation, linked into the CLI and mount. SHA-256 of the official archive and of both vendored files was checked against the upstream archive. | Public-domain dedication and file hashes in the [SQLite notice](../third_party/sqlite/THIRD_PARTY_NOTICE.md) and [upstream copyright statement](https://www.sqlite.org/copyright.html). |
| WinFsp 2025 v2.1 (`2.1.25156`, `ddca7bd`) | External Windows driver, DLL, and developer headers. The build generates an import library for the installed DLL. The tracked source tree contains the project's adapter, with the driver and SDK supplied by the upstream installer. | GPLv3 with a conditional FLOSS exception. The release text requires the WinFsp copyright notice and upstream link for use of that exception. See the [v2.1 release](https://github.com/winfsp/winfsp/releases/tag/v2.1) and [v2.1 license](https://github.com/winfsp/winfsp/blob/v2.1/License.txt). |
| MinGW-w64/GCC, PowerShell, CPython, and Git for Windows | External build and test environment. The compiled Windows executables in this reproduction also use the matching compiler runtime DLLs. Review the runtime's notices if packaging binaries. | The [core build](../src/core/build.ps1), [mount build](../src/windows-fs/build.ps1), and [acceptance script](../scripts/integrated-acceptance.ps1) identify the interfaces used. |
| Codex CLI and AgentFS | Codex CLI is an external compatibility and repair-test client. AgentFS is related work mentioned in the design. | [Agent test workload](../tests/agent_repair_truth.py) and [design references](proj62-实施计划与三人分工.md). |

> WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos. [WinFsp upstream](https://github.com/winfsp/winfsp).

The source snapshot has a SQLite notice. Selection and publication of the team project's own license and any binary distribution terms remain team decisions.

| Member | Team-authored contribution | Representative commits |
| --- | --- | --- |
| 刘松凌 | WinFsp adapter and operation attribution, Windows file-semantics tests, maintenance gating, and the integrated browser dashboard and regression entry point. | [`77f4f0c`](https://github.com/LSL-00/Agent-Versioned-Workspace/commit/77f4f0c), [`ace7419`](https://github.com/LSL-00/Agent-Versioned-Workspace/commit/ace7419) |
| 朱思思 | Transactional workspace model on SQLite, immutable history, checkpoint/restore/fork, SHA-256 objects and ReadSet dependency evaluation, named-pipe control, branch ownership, and fault-recovery and storage measurements. | [`ad53ce9`](https://github.com/LSL-00/Agent-Versioned-Workspace/commit/ad53ce9), [`abb12f6`](https://github.com/LSL-00/Agent-Versioned-Workspace/commit/abb12f6) |
| 宋嘉桐 | Verified session launcher and CLI, registration and attribution ground truth, native NTFS and Agent baselines, and the repair evaluator. | [`5c4271f`](https://github.com/LSL-00/Agent-Versioned-Workspace/commit/5c4271f) |
