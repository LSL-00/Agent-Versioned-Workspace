# proj62 朱思思阶段工作总结与任务交接

更新日期：2026 年 11 月 22 日。本文面向项目成员、指导教师和后续复现人员，记录朱思思在分支 `b/version-core`（基于 `origin/main` `90049ec`）交付的持久化版本核心、宋嘉桐 ↔ 朱思思管理与 RPC 契约、Windows 本机命名管道控制面、挂载层与版本核心接入改动、Codex 两轮对抗审查的整改结果、Windows 11 原生实测证据及后续联调交接清单。

**截至 2026-11-22，朱思思版本核心及挂载层与版本核心真实 WinFsp 2.1 持久化挂载联调已在原生 Windows 11（Build 26100，NTFS，MSVC 14.41.34120 x64 `/W4 /WX` + WinLibs MinGW-w64 GCC 16.2.0 UCRT `-Wall -Wextra -Werror` + WinFsp 2.1.25156 + PowerShell 7.7.0）及 macOS arm64 完成实测验收。** 覆盖双工具链零告警构建（含中文空格构建目录与跨工具链共享库一致性校验）、8 组 C++ 单元与契约测试、6 窗口外部强杀/符号链接分支锁/Named Pipe 边界测试、刘松凌内存后端 12 项挂载回归（12/12 PASS）、`run_m1_mount.ps1 -PersistentDb` 12 项持久化挂载及 `--db` 双向审计对账（12/12 PASS，含挂载内嵌 Git 与持久化重启 `WXYZ`）+ 3 项归因边界对照（与内存后端行为完全一致）、7 项挂载层与版本核心真实 WinFsp 端到端集成真值测试（含 `W:`/`X:` 双分支并行挂载、真实挂载强杀重启、Win32 `FILE_FLAG_DELETE_ON_CLOSE` 与故障卷重挂门控、`register_session` + `winfsp_callback` ReadSet + 知识失效、半帧阻塞客户端干净卸载），以及同机 1,000 文件原生 NTFS vs WinFsp 内存 vs WinFsp SQLite WAL FULL 挂载基准。**剩余未测范围仅限宋嘉桐正式启动器接入、独立 Codex CLI 0.170.0 在持久化后端上的真实 Agent 修复/双 Agent 对照以及 Python 3.8 运行时复核。**
[MSVC 实测证据](../evidence/windows/b-core-msvc-delivery/environment.json) · [MinGW + WinFsp 挂载层与版本核心联调环境](../evidence/windows/b-mingw-and-ab-mount/environment.json) · [57 文件源码校验索引](../evidence/windows/b-mingw-and-ab-mount/source-index.json) · [7 项挂载层与版本核心真挂载集成](../evidence/windows/b-mingw-and-ab-mount/ab_integration.json) · [刘松凌内存回归 12/12](../evidence/windows/b-mingw-and-ab-mount/a_memory_regression.json) · [M1 持久化挂载 12/12](../evidence/windows/b-mingw-and-ab-mount/ab_m1_persistent_suite.json) · [同机挂载性能对照](../evidence/windows/b-mingw-and-ab-mount/mount_benchmark_comparison.json)

## 1 职责范围与交接关系

朱思思负责 proj62 的**持久化版本核心与事务完整性**，承上连接刘松凌的 `WorkspaceBackend` 文件语义，启下为宋嘉桐提供在线 Named Pipe 与离线 CLI 管理查询、ReadSet、派生知识失效判定及故障测试入口。

| 交接线 | 交付物 | 核心语义约定 |
| --- | --- | --- |
| **刘松凌 ↔ 朱思思文件后端** | `src/core/sqlite_workspace.{hpp,cpp}` 实现 `contracts/workspace_backend.hpp`；`src/windows-fs/mount.cpp` 新增可选 `--db` / `--branch` / `--pipe` / `--seed-sample` | 省略 `--db` 时默认仍构造刘松凌的 `MemoryWorkspace`（已在真机 WinFsp 2.1 通过 12/12 内存回归验证）；传入 `--db` 时切换为 `SqliteWorkspace`，在挂载层与版本核心接口维持单调 `v1, v2, ...` 内容版本，在内部精确绑定 SHA-256 内容对象与全局修订 `rN` |
| **宋嘉桐 ↔ 朱思思管理与查询** | `contracts/workspace_admin.hpp`、`src/core/win_pipe_server.hpp`、`src/core/rpc_dispatch.hpp`、`src/core/core_cli.cpp`（`proj62_core.exe`） | 在线 Named Pipe 与离线 CLI 共用统一 `dispatch_admin_rpc` 契约，提供 `status / prepare / resume / checkpoint / restore / fork / verify / stats / tree / history / diff / content / readset / knowledge_record / knowledge_eval / register_session` 等接口，均返回确定性 UTF-8 JSON |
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
    Core --> Lock["规范路径 OS 排他分支锁\nWin32 内核规范化 + 拒绝悬空/多硬链接"]
    Core --> Cache["不可变 SHA-256 LRU 缓存\n上限 16 MiB / 512 项"]
    Core --> SQLite["SQLite 3.54.1 Amalgamation\nWAL + synchronous=FULL + foreign_keys=ON"]
    SQLite --> DB["工作区外宿主 NTFS 文件\nws.db + ws.db-wal + ws.db-shm"]
~~~

### 2.1 规范路径单写者与多分支所有权

1. **规范路径统一与多链接防护**：启动时对 `db_path` 先解析为统一的 `canonical_db_path_`。Windows 端在建目录前即拒绝远程/无效驱动器（`DRIVE_REMOTE`）及非法前缀，并直接调用 Win32 内核 API `GetFinalPathNameByHandleW` 与 `GetFileInformationByHandle`（而非依赖标准库 `weakly_canonical`——MinGW-w64 GCC 16.2.0 实测暴露其 `libstdc++` 不会跟踪 Windows 符号链接），fail-closed 拒绝末尾点/空格组件、扩展/设备/UNC 路径（`\\?\`、`\\.\`、`\\server\share`）、非目录祖先、含 22 字符锁后缀超标准 Win32 `MAX_PATH` 预算（> 232 字符）的路径、悬空符号链接，以及**可写与只读打开两侧**的 `nNumberOfLinks > 1` 多硬链接库；并在 `sqlite3_open_v2` 之后通过 `SQLITE_FCNTL_WIN32_GET_HANDLE` 直接检验 SQLite 实际持有的底层 Win32 文件句柄（核对其最终路径、本地驱动器类型、单硬链接数与卷序列号/文件索引 ID 一致性）。POSIX 端假设稳定本机数据库目录，采用 `weakly_canonical`、可写/只读双侧多硬链接拒绝、锁后路径二次复核与 Unix VFS 的 `SQLITE_FCNTL_HAS_MOVED` 移动检测。进程内登记表、OS 伴随锁文件（Windows `CreateFileW(dwShareMode=0)`，POSIX `flock(LOCK_EX|LOCK_NB)`）以及 `sqlite3_open_v2` 全部使用同一 `canonical_db_path_`。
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
| [`contracts/workspace_admin.hpp`](../contracts/workspace_admin.hpp) | 新增 | 宋嘉桐 ↔ 朱思思纯 C++20 公共契约（管理、查询、ReadSet、知识失效、完整性校验、故障注入） |
| [`src/core/sqlite_workspace.{hpp,cpp}`](../src/core/sqlite_workspace.hpp) | 新增 | `SqliteWorkspace` 主实现（实现 `WorkspaceBackend` 与 `WorkspaceAdmin`） |
| [`src/core/path_utils.hpp`](../src/core/path_utils.hpp) | 新增 | 严格 UTF-16/UTF-8 校验、非法代理项拒绝、Win32 `CompareStringOrdinal` / `LCMapStringEx` 对齐、原生宽宿主路径转换 |
| [`src/core/sha256.{hpp,cpp}`](../src/core/sha256.hpp) | 新增 | 零依赖 FIPS 180-4 SHA-256 |
| [`src/core/diff_engine.{hpp,cpp}`](../src/core/diff_engine.hpp) | 新增 | 保留 `\r\n`/`\n` 与末尾换行差异的文本 Unified Diff + 二进制字节区间差异 |
| [`src/core/json_utils.hpp`](../src/core/json_utils.hpp) & [`src/core/core_json.hpp`](../src/core/core_json.hpp) | 新增 | 零依赖确定性 UTF-8 JSON 编解码与契约结构序列化 |
| [`src/core/win_pipe_server.hpp`](../src/core/win_pipe_server.hpp) | 新增 | Windows 本机 Named Pipe 服务端与客户端（显式所有者 + 当前用户/SYSTEM DACL、`FILE_FLAG_FIRST_PIPE_INSTANCE`、`PIPE_REJECT_REMOTE_CLIENTS`、可取消重叠 I/O 与读写期限、双向 64 KiB 帧上限、客户端核验服务端进程/所有者 SID） |
| [`src/core/rpc_dispatch.hpp`](../src/core/rpc_dispatch.hpp) | 新增 | `proj62_mount.exe` 与 `proj62_core.exe pipe-serve` 共用的完整宋嘉桐 ↔ 朱思思在线 RPC 分派与 `TrustedSessionRegistry` |
| [`src/core/core_cli.cpp`](../src/core/core_cli.cpp) | 新增 | 独立 CLI（Windows `wmain` UTF-8、原子 `write`、默认只读查询、Named Pipe `--op`/`--json` 控制与真实退出码、故障注入入口） |
| [`src/core/build.ps1`](../src/core/build.ps1) & [`src/core/build.sh`](../src/core/build.sh) | 新增 | Windows（MSVC 直接导入 `vcvars64` 环境支持 Unicode 构建路径 + MinGW-w64 隔离产物目录）与 POSIX 构建脚本 |
| [`src/windows-fs/mount.cpp`](../src/windows-fs/mount.cpp) & [`build.ps1`](../src/windows-fs/build.ps1) | 增强 | `NOMINMAX`、枚举长度守卫、共享/独占 `fault_mutex` 统一卷故障变更门控、`noexcept` `Cleanup`、`restore_file` TSV 输出、可选 `--db/--branch/--pipe/--seed-sample` 接入（默认保持刘松凌内存后端） |
| [`src/windows-fs/memory_workspace.hpp`](../src/windows-fs/memory_workspace.hpp) | 微调 | 补齐 `<windows.h>` `NOMINMAX` 防护 |
| [`tests/check_audit_log.py`](../tests/check_audit_log.py) & [`tests/run_m1_mount.ps1`](../tests/run_m1_mount.ps1) | 增强 | 支持 `--branch`（默认 `main`）、`restore_file` 审计链及可选 `--db` 数据库对账；新增 `-PersistentDb` / `-Branch` 挂载开关与持久化重启预期 |
| [`tests/core_unit_tests.cpp`](../tests/core_unit_tests.cpp) | 新增 | 8 组 C++ 单元、契约、并发精确版本、WAL 忙碌重放、符号链接锁、ReadSet 按版本区间及多项结构损坏负例测试 |
| [`tests/b_fault_recovery_truth.py`](../tests/b_fault_recovery_truth.py) | 新增 | 6 窗口外部强杀（Windows `TerminateProcess` / POSIX `SIGKILL`）、符号链接跨进程锁、原子截断与 Windows Named Pipe 边界测试（含 Python 3.8 延迟注解语法兼容） |
| [`tests/b_storage_and_perf_bench.py`](../tests/b_storage_and_perf_bench.py) | 新增 | 逐字节校验的 NTFS vs `SqliteWorkspace` 性能（含真实 `FlushFileBuffers` 对照）、去重、1 MiB 局部更新与多线程吞吐基准 |
| [`tests/ab_persistent_mount_truth.py`](../tests/ab_persistent_mount_truth.py) | 新增 | 7 项挂载层与版本核心真实 WinFsp 2.1 + SQLite 挂载集成真值测试（在线维护恢复与跨重挂幂等重放、`W:`/`X:` 双分支并发挂载、真实挂载强杀重启、Win32 `FILE_FLAG_DELETE_ON_CLOSE` 与故障卷门控、`register_session` + `winfsp_callback` ReadSet + 知识失效、半帧阻塞卸载） |
| [`tests/run_b_acceptance.{ps1,sh}`](../tests/run_b_acceptance.ps1) | 新增 | Windows（MSVC/MinGW）与 POSIX 一键朱思思核心验收入口 |

## 4 Codex 多轮对抗审查与最终复核结论

本分支经 Codex 多轮只读对抗审查并完成全部阻断与高风险边界整改；在补齐 WinLibs MinGW-w64 GCC 16.2.0 与 WinFsp 2.1.25156 真实挂载联调时又捕获并修复了 MinGW `libstdc++` `weakly_canonical` 不跟踪 Windows 符号链接的真实差异（切换为 Win32 内核 `GetFinalPathNameByHandleW` + `GetFileInformationByHandle` + `SQLITE_FCNTL_WIN32_GET_HANDLE` 实句柄校验），并经 Codex 终审给出 **`APPROVE_WITH_NOTES`**（全部代码级与证据级 P0/P1/P2 已闭环，可提交并合入联调）：

| 类别 | 关键问题 | 整改落地与当前验证状态 |
| --- | --- | --- |
| **P0-1** | 同分支多写者丢写、符号链接路径别名绕过锁 | 统一 `canonical_db_path_` 供 SQLite、进程登记表和 OS 锁使用，拒绝多硬链接并对规范化/链接探测失败采用 fail-closed，严格 `INSERT INTO file_versions`；Windows 11 与 macOS 均实测跨进程真实符号链接别名拒绝 |
| **P0-2** | 非法/超长路径写入与枚举越界、非法 UTF-16 代理项 | 全入口共用 `validate_relative_wide_path` + `wide_to_utf8_checked`；`mount.cpp` 两个枚举入口独立守卫长度，已在 WinFsp 2.1 真挂载（含 `DirectoryWorkflow`/`NamespaceRace`）实测通过 |
| **P0-3** | WinFsp `Cleanup` 异常边界、故障卷线性化准入与重挂后未完成删除处置 | 将 `FILE_DELETE_ON_CLOSE`（`delete-on-close-<FileId>`）与 `SetDelete`（`delete-disposition-<FileId>`）拆分为独立持久化意图键；`Create + FILE_DELETE_ON_CLOSE` 在同一 SQLite 事务原子建文件并写意图，目录 `SetDelete` 先校验并提交 SQLite 再改内存标志，`SetDelete(FALSE)` 仅清 disposition 不清 `delete-on-close`，`unlink()` 在删除提交事务内同时清除两者；`cleanup_file` 完整异常兜底并持独占 `mutation_mutex`（全路径统一锁序 `access_mutex -> mutation_mutex`）同步发布 `live_delete_fault` + `faulted`；在线 `ack_delete_faults` 拒绝解除本进程 `live_delete_fault` 或零条确认，重挂检出 `unresolved_delete_faults > 0` 直接以 `faulted = true` 启动拒写（核心单测及 WinFsp 2.1 真挂载 Case 5 已实测通过） |
| **P0-4** | CLI `write --truncate` 越界损坏与空载荷版本不一致 | 单事务 `atomic_write_path` 先校验再落盘；已有文件空写无 `--truncate` 为严格无副作用；新建空文件 `v1` 在树与 `file_versions` 严格一致；CLI 显式拆分 `committed / write_status / flush_status / wal_checkpointed` |
| **P1 收敛项** | WAL 回填阻塞、历史版本与快照 `verify` 缺口、跨重挂恢复重放与 DB/TSV 对账、Named Pipe 首实例复用与回执不丢弃、同会话登记防覆盖、Unicode 构建路径 | 1）有界 1.5s WAL 回填 + 首次/重放统一 `committed`/`wal_checkpointed` 与 `file_transitions` 还原；2）`verify_integrity` 覆盖 4 时间戳、全历史快照（含必需根目录 `""`）、`file_versions` 与 `revision_changes/revision_snapshots` 反向核验、完整 `readset->events` 绑定与非空幂等 JSON，并附多项损坏负例；3）`mount.cpp` 按 `emitted_restore_events` 且跳过 `idempotent_replay` 避免跨重挂 M2 错归 M1 转换、`stdin` 与 Named Pipe 共用同一 `access_mutex -> mutation_mutex` 恢复入口、`check_audit_log.py --db` 实现按 `mount_instance` 双向集合对账且由 `run_m1_mount.ps1` 自动传入；4）Named Pipe 全生命周期复用单一 `FILE_FLAG_FIRST_PIPE_INSTANCE` 句柄 + 写出响应后可取消等待客户端读完关闭再 `DisconnectNamedPipe`（Windows 实测 250 ms 延迟读客户端与半帧阻塞客户端均通过）+ 双向 64 KiB 限帧 + 服务端进程 SID 校验 + 全量 `rpc_dispatch.hpp` 统一 `"status"` 字段；5）`SqliteWorkspace::set_process_task_id` 按 `(pid, created_ft)` 隔离同会话多任务 ReadSet，`TrustedSessionRegistry` 仅允许目标进程本人或原登记者实例更新（即使同会话标签亦拒第三者覆盖）；6）MSVC 构建导入 `vcvars64` 环境支持中文含空格构建目录 |

## 5 实测验收结果

### 5.1 实测环境

| 项目 | Windows 11 主验证环境（MSVC + MinGW + WinFsp 2.1） | 辅助交叉验证环境（macOS） |
| --- | --- | --- |
| 主机与系统 | `SISI` · Windows 11 24H2 Build 26100（NTFS `D:\proj62-b`） | macOS 14.6 (`Darwin 23.6.0` arm64) |
| 硬件 | Intel Core i5-12400（12 逻辑核），15.79 GiB RAM | Apple Silicon（11 核） |
| 编译器与挂载运行时 | **MSVC 14.41.34120 x64** (`/W4 /WX`) · **WinLibs MinGW-w64 GCC 16.2.0 UCRT** (`-Wall -Wextra -Werror`, Binutils `2.47` `dlltool`) · **WinFsp 2.1.25156**（`winfsp-x64.dll` FileVersion `2.1.25156.ddca7bd` / ProductVersion `2025`，`WinFsp.Launcher` 服务状态 `Running`） | Apple `clang++` (`-std=c++20 -O2 -Wall -Wextra -Werror`) |
| Shell / Python / Git | PowerShell 7.7.0 (`pwsh`) · Python 3.12.4 · Git 2.39.1.windows.1 | Python 3.12.3 |
| SQLite | 内置官方 `3.54.1` Amalgamation（WAL + `synchronous=FULL` + `foreign_keys=ON`） | 同左 |
| 二进制与源码指纹 | `core-msvc/proj62_core.exe` SHA-256: `B78D183ADAB75B6B468CF7CFF1E53F3221CF63988C64A46D5E89BB153CB27D87`<br>`core-mingw/proj62_core.exe` SHA-256: `396AB67BCB25958058B4C42492111EB7FA3E13D0F1123B23F284AAC98C714CFB`<br>`windows-fs/proj62_mount.exe` SHA-256: `88AFBCA8B22AD6356F512E1A142A5B33E732CCBF7AFB65DB9144CEC98C8660CA`<br>[57 文件源码校验索引](../evidence/windows/b-mingw-and-ab-mount/source-index.json)（与本次工作区快照 57/57 逐字节一致） | 本地 `build/core/proj62_core` |

### 5.2 C++ 单元测试、故障强杀、MinGW 跨工具链与 Named Pipe 实测

1. **8 组 C++ 单元与契约测试全工具链通过（Windows MSVC 14.41、Windows MinGW-w64 GCC 16.2.0、macOS arm64 均 8/8 PASS）**，并在实测 MinGW-w64 时直接捕获并修复了 `libstdc++` `weakly_canonical` 不解析 Windows 符号链接的真实差异（切换为 Win32 内核 `GetFinalPathNameByHandleW` + `GetFileInformationByHandle`，并在 `test_round2_hardening_edges` 覆盖末尾点/空格、扩展/UNC 前缀、超长路径、非目录祖先及可写/只读双侧多硬链接拒绝）。
2. **MSVC ↔ MinGW 跨工具链共享库一致性实测 PASS**（[`toolchain_parity.json`](../evidence/windows/b-mingw-and-ab-mount/toolchain_parity.json)）：MSVC `proj62_core.exe` 写入 `main.cpp` 后由 MinGW `proj62_core.exe` 读回与创建持久检查点，双方 `FileId = 3`、版本 `v2`、SHA-256 `85d5d0c9e29f65e3fe6fbf25b7939530fb5b397ec258df70e9cf0068a673a45b` 完全一致，双工具链 `verify` 均通过。
3. **外部强杀、跨进程锁与 Windows Named Pipe 实测（MSVC 6/6 PASS、MinGW 6/6 PASS、macOS 5/5 PASS）**：

| 验收窗口 | Windows 11 MSVC (`TerminateProcess`) | Windows 11 MinGW GCC 16.2 (`TerminateProcess`) | macOS (`SIGKILL`) |
| --- | --- | --- | --- |
| 1. `before_commit` | PASS · `uncommitted_events = 0`，恢复+校验 `23.33 ms`，后续写入 `v3` | PASS · `uncommitted_events = 0`，恢复+校验 `25.64 ms`，后续写入 `v3` | PASS · `uncommitted_events = 0` |
| 2. `after_commit_before_reply` | PASS · `idempotent_replay = true`，重复修订=0 | PASS · `idempotent_replay = true`，重复修订=0 | PASS · `idempotent_replay = true` |
| 3. `after_durable_reply` | PASS · 5 文件独立逐字节重算哈希错配=0（校验 6 对象 `22.56 ms`） | PASS · 5 文件独立逐字节重算哈希错配=0（校验 6 对象 `19.80 ms`） | PASS · 全量匹配 |
| 4. `pending_operation_quarantine` | PASS · 精准隔离 `staging-export-77`（1 项），`verify_ok = true` | PASS · 精准隔离 `staging-export-77`（1 项），`verify_ok = true` | PASS · 隔离 1 项 |
| 5. `cross_process_lock_and_atomic_truncate` | PASS · 原路径与真实符号链接别名均独立返回 `win32=32` 拒绝（已分别记录 `symlink_rejection_error`），解锁后经符号链接写回原库校验通过（`symlink_post_release_same_db_ok = true`），`active_owner` 正确 | PASS · 原路径与真实符号链接别名均独立返回 `win32=32` 拒绝，解锁后经符号链接写回原库校验通过，`active_owner` 正确 | PASS · 双路径均返回 `errno=35` 拒绝，解锁后同库验证通过 |
| 6. `windows_named_pipe_control` | PASS · PID `3268`，重名拒启，250 ms 延迟读与半帧取消卸载通过 | PASS · PID `22272`，重名拒启，250 ms 延迟读与半帧取消卸载通过 | N/A |

4. **Windows Unicode 构建目录与 `wmain` 非 ASCII 宿主路径实测**：
   - MSVC 直接输出至中文含空格目录 `D:\proj62-b\中文构建 目录\core-msvc` 零告警编译，8/8 单元测试全部 PASS。
   - 在 `D:\proj62-b\中文 path 测试\版本库 db.sqlite` 初始化库，写入 `目录 space\café 笔记.txt`（`"你好 Windows wmain"`），以 `目录 space\CAFÉ 笔记.txt` 读回精确字节（Hex `e4bda0e5a5bd2057696e646f777320776d61696e`），`db_file_bytes = 184,320`、`verify_ok = true`。

### 5.3 真实 WinFsp 2.1 挂载层与版本核心挂载联调实测（`proj62_mount.exe`）

1. **刘松凌内存后端零回归（`a_memory_regression.json` — 12/12 PASS）**：不传 `--db` 运行 `run_m1_mount.ps1 -Drive W:`，覆盖默认版本跃迁、`RootCreation`、`RootNamespace`、`NamespaceRace`、`DirectoryWorkflow`、`DeleteEvidence`、`Maintenance`、`FailureAudit`、`MountRestart`、`ClientTermination`、`MappedRead` 及 `GitWorkflow -InTreeGit`，12/12 退出码 0（其中 11 项常规实验 `audit_check_ok = true`，`MountRestart` 按脚本设计跳过通用审计检查）。
2. **刘松凌 `run_m1_mount.ps1 -PersistentDb` SQLite 持久化挂载全套联调（`ab_m1_persistent_suite.json` — 12/12 PASS + 3 组成对归因对照）**：
   - 同上全部 12 项挂载实验启用 `-PersistentDb <db> -Branch main` 均 12/12 退出码 0：其中 11 项常规实验全部通过 `check_audit_log.py --db` 双向数据库/TSV 集合对账（`audit_check_ok = true`），`MountRestart` 按脚本设计跳过通用审计检查并验证 `Kill()` 重启后精确读回已刷写的 `WXYZ`，`GitWorkflow -InTreeGit` 在 SQLite 持久卷上完整跑通。
   - 另在 `ab_m1_extra_attribution.json` 同机成对归档 3 项归因边界用例（Memory vs SQLite 并排对照，`exit_code_parity = true`）：`-InheritedHandle` 两侧均退出码 `0`（`audit_check_ok = true`）；`-Attribution -TrackJob` 与 `-CrossSession` 两侧均观测到一致的退出码 `2`、`audit_check_ok = true` 及相同缺口摘要（具体归因缺口根因如默认 `git.exe` 启动器或宿主 Job 边界需另传 `-GitExecutable` 单独验证，本归档仅证明该三项在两类后端上观测结果一致）。
3. **5 组（覆盖 7 项场景）挂载层与版本核心真实 WinFsp 端到端集成真值测试（`ab_integration.json` — 全部 PASS，所有正常卸载均断言退出码为 0）**：

| 场景组 | 实测结果 | 关键证据指标 |
| --- | --- | --- |
| 1 & 2. 在线 Named Pipe 维护恢复与跨重挂幂等重放 | **PASS** | 持句柄 `prepare` 返 `busy`、未维护 `restore` 明确返回 `maintenance_required`；维护门控激活后经 Win32 `CreateFileW` 精确观测 `ERROR_BUSY`（`winerror = 170`）；恢复至 `SAFE_V2` 后同挂载重放不重复写 `restore_file`（`m1_audit: db=1, expected=1, tsv=1`）；跨重挂 M2 同 `request_id` 返 `restore_replay` 且 M2 TSV `tsv_restore_file_rows = 0` |
| 3. `W:` (`main`) + `X:` (`idea-b`) 双分支同时挂载隔离 | **PASS** | 共享同一 SQLite DB 同时挂载两个盘符并顺序写入校验隔离，恢复 `main` 不影响 `idea-b` 实时文件与校验；双分支分别通过 `check_audit_log.py --db`（`main: 25`, `idea-b: 20` 事件） |
| 4. 真实 `proj62_mount.exe` `TerminateProcess` 强杀重启 | **PASS** | 检出 `clean_previous_shutdown = false`，重挂后逐字节 SHA-256 核对 3 文件（含 `中文 目录\café.txt <-> CAFÉ.txt` 非 ASCII 大小写无关读回）、继续写入并完成 `verify()`，全流程耗时 `112.02 ms` |
| 5. Win32 `FILE_FLAG_DELETE_ON_CLOSE` 与真实打开期强杀故障门控 | **PASS** | 声明完整 `ctypes.wintypes` 签名校验 `CreateFileW / WriteFile / FlushFileBuffers / CloseHandle`：关闭前确认文件及 SQLite `delete-on-close-3` 意图存在，关闭后确认文件与意图一并清除；再打开第二个真实 `FILE_FLAG_DELETE_ON_CLOSE` 句柄并确认 `delete-on-close-4` 落盘后直接强杀 `proj62_mount.exe`（零人工注表），重挂以 `faulted = true` 启动并经 `CreateFileW` 精确返回 `ERROR_IO_DEVICE`（`winerror = 1117`），经 `ack_delete_faults` 确认 1 项后解锁可写 |
| 6 & 7. `register_session` + `winfsp_callback` ReadSet + 知识失效 + 半帧阻塞卸载 | **PASS** | 真实 WinFsp 读回调精确匹配 `sample.bin@v1`（`offset=0, length=4`, 精确 SHA-256, `observation_level="winfsp_callback"`）；`knowledge_eval` 初始诚实报告 `incomplete_coverage`，写入后转为 `stale`；连入半帧阻塞 Named Pipe 客户端下优雅卸载耗时 `19.89 ms`（退出码 `0`） |

### 5.4 Windows 11 NTFS 核心基准与真实 WinFsp 挂载性能对照

**A. 核心直测基准（`b_storage_and_perf_bench.py`：1,000×4 KiB 唯一随机载荷小文件 + 写末次 `flush(0)` + 逐字节校验，3 轮中位数）**：

| 组别 | 持久化口径 | MSVC 14.41 中位数总耗时（写/读） | MinGW GCC 16.2 中位数总耗时（写/读） | macOS APFS 对照 |
| --- | --- | ---: | ---: | ---: |
| 原生缓冲文件系统（1,000×4 KiB） | OS 页缓存，无逐文件落盘 | **299.24 ms**（272.66 / 27.56 ms） | **297.95 ms**（270.51 / 27.50 ms） | 96.13 ms |
| 原生强制落盘对照（100×4 KiB 子集） | 逐文件 `FlushFileBuffers` / `fsync` | **96.63 ms**（93.88 / 2.67 ms） | **91.68 ms**（89.08 / 2.61 ms） | 11.86 ms |
| `SqliteWorkspace` WAL `NORMAL` | 3,000 事务 + 写末次全量检查点 | **920.49 ms**（769.07 / 148.67 ms，`3.08×`） | **886.54 ms**（732.62 / 143.84 ms，`2.98×`） | 565.55 ms |
| `SqliteWorkspace` WAL `FULL` | 3,000 次 `FULL` 事务 + 写末次检查点 | **2,586.58 ms**（1,896.70 / 690.04 ms，`8.64×`） | **2,564.09 ms**（1,875.58 / 686.00 ms，`8.61×`） | 655.85 ms |

**B. 同机真实 WinFsp 2.1 挂载性能对照（`mount_benchmark_comparison.json`，沿用刘松凌的 `workspace_benchmark.py`：1,000×4 KiB 相同模式载荷 × 3 轮中位数，含 TSV 日志）**：

| 挂载配置 | 同轮原生 NTFS 基线（写/读） | WinFsp 挂载中位数（写/读，最小–最大） | 相对同轮 NTFS 基线 | 说明 |
| --- | ---: | ---: | ---: | --- |
| WinFsp **Memory**（缓冲） | **775.67 ms**（217.01 / 561.02 ms） | **1,583.58 ms**（698.37 / 887.55 ms，范围 1,572.73–1,611.45 ms） | `2.04×` | 纯内存后端 + WinFsp 用户态往返与 TSV 日志基线 |
| WinFsp **SQLite WAL FULL**（缓冲） | **747.01 ms**（193.68 / 553.34 ms） | **5,057.48 ms**（2,699.51 / 2,350.29 ms，范围 5,028.29–5,057.53 ms） | **`6.77×`**（相对 Memory `3.19×`） | 每次文件创建/写入/读取均执行完整 SQLite `FULL` 事务落盘与审计 |
| WinFsp **Memory**（逐文件 `fsync`） | **1,405.69 ms**（833.38 / 557.09 ms） | **1,599.63 ms**（727.41 / 872.22 ms，范围 1,599.45–1,602.36 ms） | `1.14×` | 内存后端 `Flush` 为内存空操作，不触发磁盘同步 |
| WinFsp **SQLite WAL FULL**（逐文件 `fsync`） | **1,376.85 ms**（829.02 / 544.55 ms） | **7,037.19 ms**（4,452.32 / 2,598.24 ms，范围 6,836.80–12,875.58 ms） | **`5.11×`** | 逐文件 `Flush` 调用 `SqliteWorkspace::flush()` 执行 `SQLITE_CHECKPOINT_FULL`；3 轮实测观测到最大耗时 `12.88 s` 波动（已如实留存摘要范围） |

存储去重、局部修改与多线程吞吐实测（Windows 11 NTFS，MSVC / MinGW，WAL `FULL`）：

| 场景 | 实测指标（MSVC / MinGW） | 说明 |
| --- | --- | --- |
| 100 次 16 KiB 相同内容写入 | 逻辑字节 `1,638,400 B` → 唯一对象 `16,384 B`（2 对象），DB `270,336 B`，耗时 `94.75 ms` / `93.33 ms` | 内容寻址实现 **100× 对象层去重** |
| 100 次 16 KiB 唯一内容写入 | 逻辑/唯一字节 `1,638,400 B`（101 对象），DB `1,953,792 B`，耗时 `100.66 ms` / `106.62 ms` | 历史版本全留存，DB 膨胀率约 `1.19×` |
| 1 MiB 文件 20 次 64 朱思思局部更新 | 逻辑/唯一字节 `22,020,096 B`（22 对象），实时配额 `1,048,576 B`，DB `22,241,280 B`，耗时 `217.80 ms` / `224.71 ms`（校验 PASS） | 诚实反映整文件对象存储的局部写放大特征；实时配额与历史对象分开统计 |
| 单后端 1 / 2 / 4 线程（每线程 50 次写+读） | MSVC: `426.3` / `566.3` / `612.5 pairs/s`；MinGW: `433.7` / `635.8` / `635.9 pairs/s` | 受单库单写者互斥与 `FULL` 同步串行化约束，无锁死与错读 |

## 6 构建与复跑命令

### 6.1 Windows 原生构建与朱思思核心一键验收（PowerShell）

在仓库根目录执行（支持 **MSVC 2022** 与 **MinGW-w64**）：

~~~powershell
# Windows PowerShell 5.1 直接查看 CLI 中文 JSON 输出时建议先设置控制台 UTF-8：
[Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false)

# 1. 使用 MSVC 一键构建并跑完 8 组单测 + 6 窗口故障/命名管道 + 性能基准
.\tests\run_b_acceptance.ps1 -Toolchain MSVC

# 2. 使用 MinGW-w64 GCC 16.2.0 复跑同一验收（隔离产物目录 build\core-mingw，已实测通过）
.\tests\run_b_acceptance.ps1 -Toolchain MinGW
~~~

### 6.2 Windows 挂载层与版本核心真实 WinFsp 挂载联调命令（已在 Windows 11 + WinFsp 2.1.25156 实测通过）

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

# 4. 复用 A 的挂载测试脚本跑持久化重启与 DB/TSV 审计对账，以及 7 项 A+B 真实 WinFsp 端到端集成测试
pwsh -NoProfile -File .\tests\run_m1_mount.ps1 -Drive W: -MountRestart -PersistentDb .\results\restart.db -Branch main
python -B .\tests\ab_persistent_mount_truth.py --mount-exe .\build\windows-fs\proj62_mount.exe --core-cli .\build\core-mingw\proj62_core.exe --drive W: --second-drive X: --output .\results\ab_integration.json
python .\tests\check_audit_log.py --callbacks .\results\mount.tsv --db .\results\ws.db --branch main --output .\results\audit-check.json
~~~

### 6.3 macOS / Linux 跨平台核心复跑

~~~bash
bash tests/run_b_acceptance.sh
~~~

## 7 后续联调清单与明确边界

### 7.1 挂载层与版本核心联调验证完成状态

| 顺序 | 验证项 | 当前状态与实测结果 |
| ---: | --- | --- |
| 1 | `.\tests\run_b_acceptance.ps1 -Toolchain MinGW` + MSVC 跨工具链校验 | **DONE (PASS)** · MinGW-w64 GCC 16.2.0 零告警编译、8/8 单元、6/6 强杀/符号链接/Named Pipe PASS；MSVC↔MinGW 共享库 `FileId/version/SHA-256` 一致 |
| 2 | 内存后端挂载零回归（`run_m1_mount.ps1 -Drive W:` 不传 `--db`） | **DONE (12/12 PASS)** · 覆盖刘松凌全部核心功能用例含 `GitWorkflow -InTreeGit`、`NamespaceRace`、`Maintenance`、`MountRestart` |
| 3 | 持久化真挂载（`run_m1_mount.ps1 -Drive W: -PersistentDb`） | **DONE (12/12 PASS + 3 项归因对照)** · 全套 `check_audit_log.py --db` 双向对账通过，持久化 `MountRestart` 重启读回 `WXYZ`，`GitWorkflow -InTreeGit` 通过 |
| 4 | 在线 Named Pipe 维护恢复、跨重挂重放、ReadSet 与半帧卸载 | **DONE (PASS)** · 见 `ab_integration.json` 场景组 1&2、6&7；维护门控精确返回 `ERROR_BUSY=170`，跨重挂 M2 不污染 TSV，半帧阻塞客户端 `19.89 ms` 干净卸载 |
| 5 | 双分支同时挂载、真实挂载强杀与 Win32 删除意图故障门控 | **DONE (PASS)** · `W:`/`X:` 同时挂载顺序读写隔离，真实挂载强杀重挂+校验 `112.02 ms`，真实 `FILE_FLAG_DELETE_ON_CLOSE` 打开期强杀重挂精确返回 `ERROR_IO_DEVICE=1117` 并经 `ack_delete_faults` 解锁 |
| 6 | 独立 Codex CLI 0.170.0 在持久化后端跑 `-AgentRepair` / `-AgentPair` 与完整 24 项 `run_a_acceptance.ps1` | **PENDING（留待刘松凌 / 宋嘉桐在已登录独立 Codex CLI 环境复跑）** |

### 7.2 宋嘉桐（Agent 启动器与总评测）接入清单

1. **在线会话登记与工作区控制**：任务启动后调用 Named Pipe `register_session` 将 `(pid, created_filetime)` 绑定到 `(session, task_id, tool)`，后续所有挂载 I/O 与管理请求均由服务端按 OS 进程身份关联主体，不依赖客户端自报文本；所有写类管理 RPC（`checkpoint` / `restore` / `fork`）必须携带唯一 `--req-id`（`request_id`）。
2. **在线与离线查询**：在线场景可直接经 Named Pipe 调用 `status / tree / history / diff / content / readset / knowledge_record / knowledge_eval / verify`；离线场景直接调用 `proj62_core.exe --db <path> --branch <branch> ...`（只读查询默认不加写锁，不会干扰活跃挂载）。

### 7.3 已知边界、远程验证排障记录与待后续评估项

- **仍待刘松凌/C 补齐的测试范围**：本机已完整跑通 MinGW-w64 GCC 16.2.0 与 WinFsp 2.1.25156 真实挂载挂载层与版本核心联调，但独立 Codex CLI 0.170.0 驱动的 `-AgentRepair` / `-AgentPair` 持久化挂载对照（需独立 Codex CLI 账号与环境）、宋嘉桐正式启动器总评测，以及 Python 3.8 运行时复核（当前仅在 Python 3.12.4 实测并做语法兼容校验）仍待下游复跑。
- **读热路径与逐文件 `fsync` 刷盘开销**：不可变对象 LRU 命中仍复制整对象字节，且每次非空审计读取仍执行写事务；真实 WinFsp 1,000 文件挂载对比中，缓冲模式下 SQLite WAL FULL 为 `5,057.48 ms`（原生 NTFS `747.01 ms`、WinFsp 内存 `1,583.58 ms`），逐文件 `fsync` 下 `SqliteWorkspace::flush()` 调用 `SQLITE_CHECKPOINT_FULL`，3 轮中位数为 `7,037.19 ms`（范围 `6,836.80–12,875.58 ms`）。后续可在真实 Agent 长任务压测后评估是否对普通 `Flush` 与显式 `checkpoint` 做分级回填或批量读事件优化。
- **大文件局部修改空间放大**：整文件对象存储使 1 MiB 文件 20 次 64 朱思思局部修改产生 22 个历史对象（约 22 MiB）；实时工作树配额（64 MiB）与历史对象占用已在 `StorageStats` 分开统计。
- **进程强杀评测范围**：`TerminateProcess` / `SIGKILL` 覆盖进程级异常崩溃与 WAL 原子恢复，不等价于整机掉电或硬件固件丢写评测。
- **远程 Windows 联调环境排障记录（Win32-OpenSSH 9.5.4.1）**：
  - **现象**：在通过 `termark` 远程连接 Windows 11 测试机（`100.91.212.61:22`，`sshd.exe 9.5.4.1`）执行超长 MSVC 编译与基准脚本触发默认 60 秒客户端超时后，随后一段时间出现 TCP 22 端口可建立连接（`nc -zv` 成功），但 SSH 握手无响应（`Connection timed out during banner exchange` / `ssh: handshake failed: EOF`），同时 RustDesk 远程桌面正常；`OpenSSH/Operational` 日志在故障窗口内无新连接记录，约数分钟至十余分钟后同一 `sshd` 主进程自动恢复；在普通非提权 PowerShell 执行 `Restart-Service sshd` 会报 `无法打开计算机“.”上的 sshd 服务`。
  - **根因**：60 秒超时强断留下远端后台进程与未回收的半开 SSH 会话，叠加随后连续短连接导致 Win32-OpenSSH 9.5 单进程监听循环暂时停止派发新连接 banner，直至旧会话达到 `LoginGraceTime 120` / `ClientAlive`（`30s × 6`）自动回收；而 `Restart-Service sshd` 必须以管理员权限运行。
  - **规避措施**：远程执行完整编译+基准验收时显式指定足够超时（如 `termark exec --timeout 240`）；若再次遇到 `banner exchange` 卡顿，在 Windows 端打开**管理员终端**（`Win + X` → `终端(管理员)`）执行 `Restart-Service sshd` 即可立即恢复，并可适当调大 `C:\ProgramData\ssh\sshd_config` 的 `MaxStartups`。
