# proj62 成员 B 阶段工作总结与任务交接

更新日期：2026 年 11 月 22 日。本文面向项目成员、指导教师和后续复现人员，记录成员 B 在分支 `b/version-core`（基于 `origin/main` `90049ec`）交付的持久化版本核心、C ↔ B 管理与 RPC 契约、Windows 本机命名管道控制面、A/B 接入改动、Codex 两轮对抗审查的整改结果、Windows 11 原生实测证据及后续联调交接清单。

**截至 2026-11-22，成员 B 版本核心已在原生 Windows 11（Build 26100，NTFS，MSVC 14.41.34120 x64 `/W4 /WX`）及 macOS arm64 完成独立验收。** Windows 端覆盖零告警构建（含中文与空格构建目录）、8 组 C++ 单元与 `WorkspaceBackend` 契约测试、6 窗口外部 `TerminateProcess` 强杀/符号链接跨进程分支锁/Windows Named Pipe 边界验证、非 ASCII `wmain` 宿主路径实测，以及逐字节校验的 NTFS 性能与存储基准。**MinGW-w64 核心构建与真实 WinFsp 2.1 挂载联调（`proj62_mount.exe --db`）因本机未安装 WinFsp 驱动与 MSYS2 仍为 `NOT_RUN`，需在队友 A 的 WinFsp Windows 机器或安装驱动后的第二台 Windows 主机完成。** [Windows 实测环境](../evidence/windows/b-core-msvc-delivery/environment.json) · [源码校验索引](../evidence/windows/b-core-msvc-delivery/source-index.json) · [单元测试](../evidence/windows/b-core-msvc-delivery/unit_tests.txt) · [故障恢复与命名管道](../evidence/windows/b-core-msvc-delivery/fault_recovery.json) · [性能与存储基准](../evidence/windows/b-core-msvc-delivery/benchmark.json)

## 1 职责范围与交接关系

成员 B 负责 proj62 的**持久化版本核心与事务完整性**，承上连接 A 的 `WorkspaceBackend` 文件语义，启下为 C 提供在线 Named Pipe 与离线 CLI 管理查询、ReadSet、派生知识失效判定及故障测试入口。

| 交接线 | 交付物 | 核心语义约定 |
| --- | --- | --- |
| **A ↔ B 文件后端** | `src/core/sqlite_workspace.{hpp,cpp}` 实现 `contracts/workspace_backend.hpp`；`src/windows-fs/mount.cpp` 新增可选 `--db` / `--branch` / `--pipe` / `--seed-sample` | 省略 `--db` 时默认仍构造 A 的 `MemoryWorkspace`（待在队友 A 的 WinFsp 机器执行 A 24 项回归验证）；传入 `--db` 时切换为 `SqliteWorkspace`，在 A/B 接口维持单调 `v1, v2, ...` 内容版本，在内部精确绑定 SHA-256 内容对象与全局修订 `rN` |
| **C ↔ B 管理与查询** | `contracts/workspace_admin.hpp`、`src/core/win_pipe_server.hpp`、`src/core/rpc_dispatch.hpp`、`src/core/core_cli.cpp`（`proj62_core.exe`） | 在线 Named Pipe 与离线 CLI 共用统一 `dispatch_admin_rpc` 契约，提供 `status / prepare / resume / checkpoint / restore / fork / verify / stats / tree / history / diff / content / readset / knowledge_record / knowledge_eval / register_session` 等接口，均返回确定性 UTF-8 JSON |
| **第三方存储引擎披露** | `third_party/sqlite/`（官方 SQLite `3.54.1` Amalgamation，`Public Domain`，零修改） | `THIRD_PARTY_NOTICE.md` 记录上游 URL、许可证与 `sqlite3.c` / `sqlite3.h` / 官方压缩包的完整 SHA-256 校验值，支持 MSVC 与 MinGW-w64 零外置库构建 |

## 2 总体架构与持久化事务设计

~~~mermaid
flowchart TD
    Apps["用户 / Python / Git / Agent"] --> WinFsp["A: WinFsp 回调、维护门控与卷故障门控 (mount.cpp)"]
    C["C: ws CLI / 会话启动器"] --> Pipe["本机 Named Pipe (win_pipe_server.hpp)\n显式所有者+DACL / 拒绝远程 / 可取消重叠 I/O"]
    C -. 离线维护 / 只读查询 .-> CLI["proj62_core.exe (wmain UTF-8)"]
    WinFsp -->|"WorkspaceBackend\n(UTF-16 相对路径)"| Core["B: SqliteWorkspace 单分支唯一可写所有者"]
    Pipe -->|"UTF-8 JSON RPC (双向 ≤64 KiB, v1)"| Dispatch["rpc_dispatch.hpp + TrustedSessionRegistry"]
    Dispatch --> Core
    CLI -->|"受规范路径 OS 排他分支锁保护"| Core
    Core --> Lock["规范路径 OS 排他分支锁\n弱规范化解析符号链接 + 拒绝多硬链接"]
    Core --> Cache["不可变 SHA-256 LRU 缓存\n上限 16 MiB / 512 项"]
    Core --> SQLite["SQLite 3.54.1 Amalgamation\nWAL + synchronous=FULL + foreign_keys=ON"]
    SQLite --> DB["工作区外宿主 NTFS 文件\nws.db + ws.db-wal + ws.db-shm"]
~~~

### 2.1 规范路径单写者与多分支所有权

1. **规范路径统一与多链接防护**：启动时对 `db_path` 先解析为统一的 `canonical_db_path_`（`weakly_canonical` 解析目录与文件符号链接，并在可写打开前拒绝 `hard_link_count() > 1` 的多硬链接库）。进程内登记表、OS 伴随锁文件（Windows `CreateFileW(dwShareMode=0)`，POSIX `flock(LOCK_EX|LOCK_NB)`）以及 `sqlite3_open_v2` 全部使用同一 `canonical_db_path_`，阻断经由符号链接或大小写别名绕过同分支排他锁。
2. **多分支隔离与在线控制**：不同分支持有独立锁文件与句柄表，共享不可变 `content_objects`；同一已挂载分支的在线检查点、恢复、派生、查询与会话登记经由挂载进程内置的 Named Pipe 路由到唯一所有者。
3. **只读打开精确区分 `owner_state`**：`CoreOptions.read_only = true` 不写库、不触发恢复，而是通过非阻塞探测 OS 分支锁区分 `clean`、`active_owner`（活跃挂载正常运行，不误报异常退出）与 `unclean_needs_recovery`。

### 2.2 SQLite 17 张表与关键事务边界

数据库位于挂载卷之外，启动时核验 `PRAGMA foreign_keys = ON`、实际 `journal_mode`（默认 `WAL`，`--no-wal` 显式切 `DELETE`）、实际 `synchronous`（默认 `FULL`）以及 `path_fold_scheme`（跨平台方案不一致时拒绝可写打开），并执行 `PRAGMA quick_check`（失败则拒绝可写挂载）：

| 表组 | 表名 | 作用与不变量 |
| --- | --- | --- |
| 元数据与所有权 | `meta`, `branch_owners`, `branches` | 单调 `next_file_id` / `next_sequence`、`path_fold_scheme`；按分支记录活跃所有者实例与 PID；记录分支头 `head_revision`、每分支 `revs_since_snapshot`、`parent_branch`、`fork_revision` 与可选 `git_head` |
| 内容与版本 | `content_objects`, `file_versions` | `content_objects(sha256 PRIMARY KEY)` 不可变整文件去重；`file_versions` 使用严格 `INSERT`（禁止 `OR REPLACE`），`workspace_revision` 允许为 `NULL` 以保留脱离目录树的旧句柄续写版本 |
| 工作树与历史 | `branch_entries`, `revisions`, `revision_changes`, `snapshot_index`, `revision_snapshots` | `branch_entries` 维护实时目录树与大小写折叠键 `path_key`；内容写入与纯元数据修改（`set_basic_info` / 纯预分配 `resize`）均记不可变修订（纯元数据修订保持原 `vN`）；按每分支 64 步及 `init/checkpoint/restore/fork` 固化不可变快照；`restore` 与 `fork` 提交前校验历史重建树完整性 |
| 审计与 ReadSet | `events`, `readset` | 全量事件含 `branch`, `mount_instance`, `open_id`, `path_key`, `new_path_key`, 前后版本与 SHA-256、打开者进程证据与观察层级；`readset` 仅记录实际交付非零字节的读取，WinFsp 挂载默认标为 `winfsp_callback` |
| 知识与管理幂等 | `checkpoints`, `knowledge_entries`, `knowledge_dependencies`, `management_requests`, `pending_operations` | `checkpoints` 禁止保留名（`HEAD`、`r<数字>`、纯数字）；`knowledge_entries` 固化任务结束 `watermark_event_id`，`knowledge_dependencies` 按 `(file_version, content_sha256)` 独立计算区间并集并保留 `version_byte_traces`；`management_requests` 在写事务内查重并保存规范化 `params_json` 及逐文件恢复转换；`pending_operations` 以 `(branch, op_id)` 为复合主键严格 `INSERT`，仅隔离已确认失主的未完成操作 |

### 2.3 提交边界、WAL 回填与诚实持久化口径

- 在 `WAL + synchronous=FULL` 下，SQLite `COMMIT` 即完成 WAL 帧同步提交（`committed = true`, `durable = true`）；后续 `checkpoint_wal_full_locked()` 在有界总期限（≤ 1.5 秒，临时收敛 `busy_timeout`）内尝试 `SQLITE_CHECKPOINT_FULL`。
- `checkpoint` / `restore` / `fork` 首次调用与同 `request_id` 幂等重放采用统一语义：均返回 `committed`、`durable`、`wal_checkpointed` 与 `durability_level`（`wal_full_checkpointed` 或活动读者阻塞回填时的 `wal_full_committed`），重放时再次尝试完成 WAL 回填并完整还原 `file_transitions`。
- CLI `write --flush` 在输出 JSON 中显式分离 `committed`、`write_status`、`flush_status`（`not_requested` / `ok` / `busy`）与 `wal_checkpointed`，避免写入已提交但仅回填忙碌时误导调用方盲目重试追加。
- `:memory:` 内存库或非 `FULL` 同步模式明确返回 `durable_storage = false`。

## 3 交付文件清单

| 文件路径 | 改动类型 | 职责说明 |
| --- | --- | --- |
| [`third_party/sqlite/sqlite3.{c,h}`](../third_party/sqlite/THIRD_PARTY_NOTICE.md) | 新增 | 官方 SQLite 3.54.1 Amalgamation 及合规披露清单 |
| [`contracts/workspace_admin.hpp`](../contracts/workspace_admin.hpp) | 新增 | C ↔ B 纯 C++20 公共契约（管理、查询、ReadSet、知识失效、完整性校验、故障注入） |
| [`src/core/sqlite_workspace.{hpp,cpp}`](../src/core/sqlite_workspace.hpp) | 新增 | `SqliteWorkspace` 主实现（实现 `WorkspaceBackend` 与 `WorkspaceAdmin`） |
| [`src/core/path_utils.hpp`](../src/core/path_utils.hpp) | 新增 | 严格 UTF-16/UTF-8 校验、非法代理项拒绝、Win32 `CompareStringOrdinal` / `LCMapStringEx` 对齐、原生宽宿主路径转换 |
| [`src/core/sha256.{hpp,cpp}`](../src/core/sha256.hpp) | 新增 | 零依赖 FIPS 180-4 SHA-256 |
| [`src/core/diff_engine.{hpp,cpp}`](../src/core/diff_engine.hpp) | 新增 | 保留 `\r\n`/`\n` 与末尾换行差异的文本 Unified Diff + 二进制字节区间差异 |
| [`src/core/json_utils.hpp`](../src/core/json_utils.hpp) & [`src/core/core_json.hpp`](../src/core/core_json.hpp) | 新增 | 零依赖确定性 UTF-8 JSON 编解码与契约结构序列化 |
| [`src/core/win_pipe_server.hpp`](../src/core/win_pipe_server.hpp) | 新增 | Windows 本机 Named Pipe 服务端与客户端（显式所有者 + 当前用户/SYSTEM DACL、`FILE_FLAG_FIRST_PIPE_INSTANCE`、`PIPE_REJECT_REMOTE_CLIENTS`、可取消重叠 I/O 与读写期限、双向 64 KiB 帧上限、客户端核验服务端进程/所有者 SID） |
| [`src/core/rpc_dispatch.hpp`](../src/core/rpc_dispatch.hpp) | 新增 | `proj62_mount.exe` 与 `proj62_core.exe pipe-serve` 共用的完整 C ↔ B 在线 RPC 分派与 `TrustedSessionRegistry` |
| [`src/core/core_cli.cpp`](../src/core/core_cli.cpp) | 新增 | 独立 CLI（Windows `wmain` UTF-8、原子 `write`、默认只读查询、Named Pipe `--op`/`--json` 控制与真实退出码、故障注入入口） |
| [`src/core/build.ps1`](../src/core/build.ps1) & [`src/core/build.sh`](../src/core/build.sh) | 新增 | Windows（MSVC 直接导入 `vcvars64` 环境支持 Unicode 构建路径 + MinGW-w64 隔离产物目录）与 POSIX 构建脚本 |
| [`src/windows-fs/mount.cpp`](../src/windows-fs/mount.cpp) & [`build.ps1`](../src/windows-fs/build.ps1) | 增强 | `NOMINMAX`、枚举长度守卫、共享/独占 `fault_mutex` 统一卷故障变更门控、`noexcept` `Cleanup`、`restore_file` TSV 输出、可选 `--db/--branch/--pipe/--seed-sample` 接入（默认保持 A 内存后端） |
| [`src/windows-fs/memory_workspace.hpp`](../src/windows-fs/memory_workspace.hpp) | 微调 | 补齐 `<windows.h>` `NOMINMAX` 防护 |
| [`tests/check_audit_log.py`](../tests/check_audit_log.py) & [`tests/run_m1_mount.ps1`](../tests/run_m1_mount.ps1) | 增强 | 支持 `--branch`（默认 `main`）、`restore_file` 审计链及可选 `--db` 数据库对账；新增 `-PersistentDb` / `-Branch` 挂载开关与持久化重启预期 |
| [`tests/core_unit_tests.cpp`](../tests/core_unit_tests.cpp) | 新增 | 8 组 C++ 单元、契约、并发精确版本、WAL 忙碌重放、符号链接锁、ReadSet 按版本区间及多项结构损坏负例测试 |
| [`tests/b_fault_recovery_truth.py`](../tests/b_fault_recovery_truth.py) | 新增 | 6 窗口外部强杀（Windows `TerminateProcess` / POSIX `SIGKILL`）、符号链接跨进程锁、原子截断与 Windows Named Pipe 边界测试（含 Python 3.8 延迟注解语法兼容） |
| [`tests/b_storage_and_perf_bench.py`](../tests/b_storage_and_perf_bench.py) | 新增 | 逐字节校验的 NTFS vs `SqliteWorkspace` 性能（含真实 `FlushFileBuffers` 对照）、去重、1 MiB 局部更新与多线程吞吐基准 |
| [`tests/run_b_acceptance.{ps1,sh}`](../tests/run_b_acceptance.ps1) | 新增 | Windows（MSVC/MinGW）与 POSIX 一键 B 核心验收入口 |

## 4 Codex 多轮对抗审查与最终复核结论

本分支经 Codex 多轮只读对抗审查并完成全部阻断与高风险边界整改，**最终代码级复核结论为 `APPROVE_WITH_NOTES`（全部代码级 P0/P1 已闭环，可提交当前代码；MinGW-w64 核心构建与 WinFsp 2.1 真挂载留待装有驱动的 Windows 机器实测）**：

| 类别 | 关键问题 | 整改落地与当前验证状态 |
| --- | --- | --- |
| **P0-1** | 同分支多写者丢写、符号链接路径别名绕过锁 | 统一 `canonical_db_path_` 供 SQLite、进程登记表和 OS 锁使用，拒绝多硬链接并对规范化/链接探测失败采用 fail-closed，严格 `INSERT INTO file_versions`；Windows 11 与 macOS 均实测跨进程真实符号链接别名拒绝 |
| **P0-2** | 非法/超长路径写入与枚举越界、非法 UTF-16 代理项 | 全入口共用 `validate_relative_wide_path` + `wide_to_utf8_checked`；`mount.cpp` 两个枚举入口独立守卫长度（WinFsp 真实分页待真挂载验证） |
| **P0-3** | WinFsp `Cleanup` 异常边界、故障卷线性化准入与重挂后未完成删除处置 | 将 `FILE_DELETE_ON_CLOSE`（`delete-on-close-<FileId>`）与 `SetDelete`（`delete-disposition-<FileId>`）拆分为独立持久化意图键；`Create + FILE_DELETE_ON_CLOSE` 在同一 SQLite 事务原子建文件并写意图，目录 `SetDelete` 先校验并提交 SQLite 再改内存标志，`SetDelete(FALSE)` 仅清 disposition 不清 `delete-on-close`，`unlink()` 在删除提交事务内同时清除两者；`cleanup_file` 完整异常兜底并持独占 `mutation_mutex`（全路径统一锁序 `access_mutex -> mutation_mutex`）同步发布 `live_delete_fault` + `faulted`；在线 `ack_delete_faults` 拒绝解除本进程 `live_delete_fault` 或零条确认，重挂检出 `unresolved_delete_faults > 0` 直接以 `faulted = true` 启动拒写（核心与单测在 Windows/macOS 已验，真挂载待 A 实测） |
| **P0-4** | CLI `write --truncate` 越界损坏与空载荷版本不一致 | 单事务 `atomic_write_path` 先校验再落盘；已有文件空写无 `--truncate` 为严格无副作用；新建空文件 `v1` 在树与 `file_versions` 严格一致；CLI 显式拆分 `committed / write_status / flush_status / wal_checkpointed` |
| **P1 收敛项** | WAL 回填阻塞、历史版本与快照 `verify` 缺口、跨重挂恢复重放与 DB/TSV 对账、Named Pipe 首实例复用与回执不丢弃、同会话登记防覆盖、Unicode 构建路径 | 1）有界 1.5s WAL 回填 + 首次/重放统一 `committed`/`wal_checkpointed` 与 `file_transitions` 还原；2）`verify_integrity` 覆盖 4 时间戳、全历史快照（含必需根目录 `""`）、`file_versions` 与 `revision_changes/revision_snapshots` 反向核验、完整 `readset->events` 绑定与非空幂等 JSON，并附多项损坏负例；3）`mount.cpp` 按 `emitted_restore_events` 且跳过 `idempotent_replay` 避免跨重挂 M2 错归 M1 转换、`stdin` 与 Named Pipe 共用同一 `access_mutex -> mutation_mutex` 恢复入口、`check_audit_log.py --db` 实现按 `mount_instance` 双向集合对账且由 `run_m1_mount.ps1` 自动传入；4）Named Pipe 全生命周期复用单一 `FILE_FLAG_FIRST_PIPE_INSTANCE` 句柄 + 写出响应后可取消等待客户端读完关闭再 `DisconnectNamedPipe`（Windows 实测 250 ms 延迟读客户端与半帧阻塞客户端均通过）+ 双向 64 KiB 限帧 + 服务端进程 SID 校验 + 全量 `rpc_dispatch.hpp` 统一 `"status"` 字段；5）`SqliteWorkspace::set_process_task_id` 按 `(pid, created_ft)` 隔离同会话多任务 ReadSet，`TrustedSessionRegistry` 仅允许目标进程本人或原登记者实例更新（即使同会话标签亦拒第三者覆盖）；6）MSVC 构建导入 `vcvars64` 环境支持中文含空格构建目录 |

## 5 实测验收结果

### 5.1 实测环境

| 项目 | 主验证环境（原生 Windows 11 NTFS） | 辅助交叉验证环境（macOS） |
| --- | --- | --- |
| 主机与系统 | `SISI` · Windows 11 24H2 Build 26100（NTFS `D:\proj62-b`） | macOS 14.6 (`Darwin 23.6.0` arm64) |
| 硬件 | Intel Core i5-12400（12 逻辑核），15.79 GiB RAM | Apple Silicon（11 核） |
| 编译器 | **MSVC 14.41.34120 x64** (`/std:c++20 /O2 /MD /EHsc /utf-8 /W4 /WX /DNOMINMAX`) | Apple `clang++` (`-std=c++20 -O2 -Wall -Wextra -Werror`) |
| Python / Git | Python 3.12.4 · Git 2.39.1.windows.1 | Python 3.12.3 |
| SQLite | 内置官方 `3.54.1` Amalgamation（WAL + `synchronous=FULL` + `foreign_keys=ON`） | 同左 |
| 二进制与源码指纹 | `proj62_core.exe` SHA-256: `DF18BF2A3A5C640866D2063AE5F2AA5B5D6559AFF6530A018CC055D12293FE6C` · [56 文件源码索引](../evidence/windows/b-core-msvc-delivery/source-index.json)（与当前最终提交逐字节一致） | 本地 `build/core/proj62_core` |

### 5.2 C++ 单元测试、故障强杀与 Named Pipe 实测

1. **8 组 C++ 单元与契约测试全部通过（Windows MSVC & macOS 均 8/8 PASS）**：
   - `test_sha256_and_path_validation`
   - `test_ab_backend_contract_and_unicode_and_unlinked_versions`
   - `test_branch_ownership_and_multi_branch_lifecycle`
   - `test_metadata_immutability_time_travel_and_idempotency`
   - `test_readset_interval_union_and_knowledge_staleness`
   - `test_multithreaded_exact_version_consistency`
   - `test_structural_corruption_detection_and_pending_quarantine`
   - `test_round2_hardening_edges`（覆盖空写边界、符号链接别名锁、只读 `active_owner`、真实活动 WAL 读者阻塞与重放恢复 `file_transitions`、按版本区间并集、7 项结构损坏负例（含缺根快照与删除历史 `v2`）、同会话多 PID 交错任务 `task_id`、双来源删除意图叠加取消/崩溃重挂/在线拒清、`TrustedSessionRegistry` 同会话第三方登记拒绝，以及 `WidePathLess` vs `make_path_key_utf8` Unicode 大小写一致性）
2. **外部强杀、跨进程锁与 Windows Named Pipe 实测（Windows 6/6 PASS，macOS 5/5 PASS）**：

| 验收窗口 | Windows 11 (`TerminateProcess`) 实测结果 | macOS (`SIGKILL`) 实测结果 |
| --- | --- | --- |
| 1. `before_commit`（提交前强杀） | PASS · 回滚至旧哈希，脚本直接断言 `uncommitted_events = 0`，恢复+校验 `24.85 ms`，后续写入推进至 `v3` | PASS · `uncommitted_events = 0`，恢复+校验 `4.77 ms` |
| 2. `after_commit_before_reply`（提交后回执前强杀） | PASS · 同 `request_id` 重试返回 `idempotent_replay = true`，重复修订=0，`verify_ok = true` | PASS · `idempotent_replay = true`，重复修订=0 |
| 3. `after_durable_reply`（真实回执发出后强杀） | PASS · 从库外磁盘清单逐项核对 5 个文件在各自检查点及 `durable-cp-final` 的原始字节重算 SHA-256：丢失=0、错配=0、缺失/损坏对象=0（校验 6 对象 `23.37 ms`），恢复后继续写入通过 | PASS · 全部独立字节核对匹配，校验 `5.00 ms` |
| 4. `pending_operation_quarantine`（未完成暂存隔离） | PASS · 强杀重启精准隔离 1 项失主操作（`staging-export-77`），`verify_ok = true` | PASS · 隔离 1 项，`verify_ok = true` |
| 5. `cross_process_lock_and_atomic_truncate` | PASS · 同路径与**真实符号链接别名**第二写进程均被拒绝（`win32=32`），只读 `status` 返回 `owner_state = "active_owner"`，异分支并发写通过，越界 `--truncate` 保留原字节 | PASS · 同路径与符号链接别名均被拒绝（`errno=35`），`owner_state = "active_owner"` |
| 6. `windows_named_pipe_control`（仅 Windows） | PASS · 真实命名管道 `\\.\pipe\proj62-test-21604` 观测客户端 PID `17844`；重名管道启动即拒绝；`--op` 跑通 `status / checkpoint(git_head) / replay / tree / history / verify`；缺 `request_id` 返回非零退出码；**250 ms 延迟读客户端完整收包（`delayed_read_250ms_ok = true`）**；半帧阻塞客户端下服务端取消重叠 I/O 干净退出 | N/A（POSIX 无 Windows Named Pipe） |

3. **Windows Unicode 构建目录与 `wmain` 非 ASCII 宿主路径实测**：
   - MSVC 直接输出至中文含空格目录 `D:\proj62-b\中文构建 目录\core-msvc` 零告警编译，8/8 单元测试全部 PASS。
   - 在 `D:\proj62-b\中文 path 测试\版本库 db.sqlite` 初始化库，写入 `目录 space\café 笔记.txt`（`"你好 Windows wmain"`），以 `目录 space\CAFÉ 笔记.txt` 读回精确字节（Hex `e4bda0e5a5bd2057696e646f777320776d61696e`），`db_file_bytes = 184,320`、`verify_ok = true`。

### 5.3 Windows 11 NTFS 性能与存储基准

统一工作负载：**1,000 个 4 KiB 唯一载荷小文件**创建写入 + 写阶段末尾执行并计时 `flush(0)` + 逐文件读回并**逐字节校验**；每组预热 1 轮，交替执行顺序测 3 轮取中位数（原始纳秒样本见 [`benchmark.json`](../evidence/windows/b-core-msvc-delivery/benchmark.json)）。当前实现中不可变对象 LRU 命中仍复制对象字节，非空审计读取仍逐次提交写事务。

| 组别 | 持久化口径 | Windows 11 NTFS 中位数总耗时（写入含末次 flush / 读回校验） | 相对 `native_buffered` | macOS APFS 对照中位数 |
| --- | --- | ---: | ---: | ---: |
| 原生缓冲文件系统（1,000×4 KiB） | OS 页缓存，无逐文件落盘 | **302.75 ms**（275.80 / 26.95 ms） | `1.00×` | 95.81 ms |
| 原生强制落盘对照（100×4 KiB 子集） | 逐文件 Win32 `FlushFileBuffers` / POSIX `fsync` | **95.02 ms**（92.31 / 2.63 ms，约 0.95 ms/文件） | 按 1,000 文件线性外推约 950 ms | 11.55 ms |
| `SqliteWorkspace` WAL `NORMAL`（1,000×4 KiB） | 3,000 次事务 + 写末次 `SQLITE_CHECKPOINT_FULL`（进程崩溃不丢，断电边界低于 FULL） | **946.05 ms**（793.56 / 152.49 ms） | **`3.12×`**（额外开销 `+212.5%`） | 564.50 ms |
| `SqliteWorkspace` WAL `FULL`（1,000×4 KiB） | 3,000 次 `synchronous=FULL` 事务 + 写末次全量检查点 | **2,634.75 ms**（1,929.64 / 705.86 ms） | **`8.70×`**（额外开销 `+770.3%`） | 694.96 ms |

存储去重、局部修改与多线程吞吐实测（Windows 11 NTFS，WAL `FULL`）：

| 场景 | 实测指标 | 说明 |
| --- | --- | --- |
| 100 次 16 KiB 相同内容写入 | 逻辑字节 `1,638,400 B` → 唯一对象 `16,384 B`（`content_object_count = 2`），DB `270,336 B`，耗时 `103.48 ms` | 内容寻址实现 **100× 对象层去重** |
| 100 次 16 KiB 唯一内容写入 | 逻辑/唯一字节 `1,638,400 B`（101 对象），DB `1,953,792 B`，耗时 `104.47 ms` | 历史版本全留存，DB 膨胀率约 `1.19×` |
| 1 MiB 文件 20 次 64 B 局部更新 | 逻辑/唯一字节 `22,020,096 B`（22 对象），实时配额 `1,048,576 B`，DB `22,241,280 B`，耗时 `239.52 ms`（校验 `95.59 ms` PASS） | 诚实反映整文件对象存储的局部写放大特征；实时配额与历史对象分开统计 |
| 单后端 1 / 2 / 4 线程（每线程 50 次写+读） | `385.6` / `545.4` / `568.7 pairs/s`（耗时 `129.7` / `183.3` / `351.7 ms`） | 受单库单写者互斥与 `FULL` 同步串行化约束，无锁死与错读 |

## 6 构建与复跑命令

### 6.1 Windows 原生构建与 B 核心一键验收（PowerShell）

在仓库根目录执行（支持 **MSVC 2022** 与 **MinGW-w64**）：

~~~powershell
# Windows PowerShell 5.1 直接查看 CLI 中文 JSON 输出时建议先设置控制台 UTF-8：
[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)

# 1. 使用 MSVC 一键构建并跑完 8 组单测 + 6 窗口故障/命名管道 + 性能基准
.\tests\run_b_acceptance.ps1 -Toolchain MSVC

# 2. 在队友 A 的 MSYS2 MinGW-w64 机器上复跑同一验收（隔离产物目录 build\core-mingw，当前 NOT_RUN）
.\tests\run_b_acceptance.ps1 -Toolchain MinGW
~~~

### 6.2 Windows A+B 真实 WinFsp 挂载联调命令（当前 `NOT_RUN`，待在 WinFsp 机器执行）

~~~powershell
# 1. 构建含持久化选项的挂载程序（默认产物位于 build\windows-fs\proj62_mount.exe）
.\src\windows-fs\build.ps1

# 2. 使用持久化 SQLite 后端与本机命名管道启动挂载（第 1、2 位置参数为盘符与外部 TSV 日志）
.\build\windows-fs\proj62_mount.exe W: .\results\mount.tsv --db .\results\ws.db --branch main --pipe proj62-main --seed-sample

# 3. 另一终端通过 Named Pipe 向唯一服务所有者发送在线控制与查询请求（支持 --op 或 --json）
.\build\core-mingw\proj62_core.exe pipe-call --pipe proj62-main --op status
.\build\core-mingw\proj62_core.exe pipe-call --pipe proj62-main --op checkpoint --name before-fix --req-id req-cp-1
.\build\core-mingw\proj62_core.exe pipe-call --pipe proj62-main --op tree --target before-fix
.\build\core-mingw\proj62_core.exe pipe-call --pipe proj62-main --op verify

# 4. 复用 A 的挂载测试脚本跑持久化重启与 DB/TSV 审计对账
pwsh -NoProfile -File .\tests\run_m1_mount.ps1 -Drive W: -MountRestart -PersistentDb .\results\restart.db -Branch main
python .\tests\check_audit_log.py --callbacks .\results\mount.tsv --db .\results\ws.db --branch main --output .\results\audit-check.json
~~~

### 6.3 macOS / Linux 跨平台核心复跑

~~~bash
bash tests/run_b_acceptance.sh
~~~

## 7 后续联调清单与明确边界

### 7.1 队友 A（WinFsp 机器）联调验证清单（`NOT_RUN`）

| 顺序 | 验证项 | 通过标准 |
| ---: | --- | --- |
| 1 | `.\tests\run_b_acceptance.ps1 -Toolchain MinGW` | MinGW-w64 `g++ 16` 零告警编译并与 MSVC 产出一致的 `FileId`、版本与 SHA-256 |
| 2 | 内存后端回归 `.\tests\run_a_acceptance.ps1` | 确认 `mount.cpp` 增量接入未破坏 A 原有 24 项内存挂载验收 |
| 3 | 持久化真挂载（`-PersistentDb`） | 依次跑通 `RootNamespace`、`NamespaceRace`、`DirectoryWorkflow`、`GitWorkflow`、`FailureAudit`、`Maintenance` 与持久化 `MountRestart`（重启后读回已确认 `WXYZ`） |
| 4 | 在线 Named Pipe 维护恢复与对账 | 持句柄发起 `restore` 返回冲突/需维护；句柄排空后恢复成功，仍存活客户端重开读到目标版本，`check_audit_log.py --db` 通过；慢/半帧客户端不影响卸载 |
| 5 | 双分支并行挂载与真挂载强杀 | `main` 与 `fork` 各自挂载到不同盘符并发读写、各自恢复，互不覆盖；覆盖删除失败后故障卷门控与重挂 |

### 7.2 队友 C（Agent 启动器与总评测）接入清单

1. **在线会话登记与工作区控制**：任务启动后调用 Named Pipe `register_session` 将 `(pid, created_filetime)` 绑定到 `(session, task_id, tool)`，后续所有挂载 I/O 与管理请求均由服务端按 OS 进程身份关联主体，不依赖客户端自报文本；所有写类管理 RPC（`checkpoint` / `restore` / `fork`）必须携带唯一 `--req-id`（`request_id`）。
2. **在线与离线查询**：在线场景可直接经 Named Pipe 调用 `status / tree / history / diff / content / readset / knowledge_record / knowledge_eval / verify`；离线场景直接调用 `proj62_core.exe --db <path> --branch <branch> ...`（只读查询默认不加写锁，不会干扰活跃挂载）。

### 7.3 已知边界、远程验证排障记录与待后续评估项

- **MinGW-w64 核心构建与 WinFsp 2.1 持久化真挂载尚未实测（`NOT_RUN`）**：`windows-i5-12400-16g` 未安装 WinFsp 驱动与 MSYS2，且 Python 3.8 兼容目前仅在 Python 3.12 环境与语法层核对，实机验证需在队友 A 的环境补齐。
- **读热路径与对象复制开销**：不可变对象 LRU 命中仍复制整对象字节，且每次非空审计读取仍执行写事务（WAL `FULL` 下 1,000 次读回约 `706 ms`，`NORMAL` 下约 `152 ms`）；后续真挂载 Git/Python 压测后再按实测数据评估是否引入分块读取或带缺口标记的批量读事件。
- **大文件局部修改空间放大**：整文件对象存储使 1 MiB 文件 20 次 64 B 局部修改产生 22 个历史对象（约 22 MiB）；实时工作树配额（64 MiB）与历史对象占用已在 `StorageStats` 分开统计。
- **进程强杀评测范围**：`TerminateProcess` / `SIGKILL` 覆盖进程级异常崩溃与 WAL 原子恢复，不等价于整机掉电或硬件固件丢写评测。
- **远程 Windows 联调环境排障记录（Win32-OpenSSH 9.5.4.1）**：
  - **现象**：在通过 `termark` 远程连接 Windows 11 测试机（`100.91.212.61:22`，`sshd.exe 9.5.4.1`）执行超长 MSVC 编译与基准脚本触发默认 60 秒客户端超时后，随后一段时间出现 TCP 22 端口可建立连接（`nc -zv` 成功），但 SSH 握手无响应（`Connection timed out during banner exchange` / `ssh: handshake failed: EOF`），同时 RustDesk 远程桌面正常；`OpenSSH/Operational` 日志在故障窗口内无新连接记录，约数分钟至十余分钟后同一 `sshd` 主进程自动恢复；在普通非提权 PowerShell 执行 `Restart-Service sshd` 会报 `无法打开计算机“.”上的 sshd 服务`。
  - **根因**：60 秒超时强断留下远端后台进程与未回收的半开 SSH 会话，叠加随后连续短连接导致 Win32-OpenSSH 9.5 单进程监听循环暂时停止派发新连接 banner，直至旧会话达到 `LoginGraceTime 120` / `ClientAlive`（`30s × 6`）自动回收；而 `Restart-Service sshd` 必须以管理员权限运行。
  - **规避措施**：远程执行完整编译+基准验收时显式指定足够超时（如 `termark exec --timeout 240`）；若再次遇到 `banner exchange` 卡顿，在 Windows 端打开**管理员终端**（`Win + X` → `终端(管理员)`）执行 `Restart-Service sshd` 即可立即恢复，并可适当调大 `C:\ProgramData\ssh\sshd_config` 的 `MaxStartups`。
