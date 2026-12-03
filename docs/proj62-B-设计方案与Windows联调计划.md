# proj62 朱思思：版本核心设计方案、原型验证与 Windows 联调计划

更新日期：2026-11-21 · 对应分支：`b/version-core`（基于 `origin/main` `90049ec`）

## 1 调研结论

### 1.1 刘松凌的交付现状与挂载层与版本核心契约约束

已同步 `origin/main`（`90049ec`，PR #5 `a/windows-independent-delivery`），核心交接事实如下：

1. **刘松凌的适配层已独立验收通过**：`src/windows-fs/mount.cpp` 回调仅依赖抽象接口 `contracts/workspace_backend.hpp`（继承 `contracts/workspace_io.hpp`），通过 18 种配置、24 次挂载实验及 schema 3 审计校验。
2. **朱思思必须严格保持兼容的接口与不变量**：
   - 路径格式：UTF-16 相对路径（无前导 `\`，根目录为空串 `""`）；保留大小写显示、大小写不敏感查找（Windows `CompareStringOrdinal(..., TRUE)` 语义，注意 ASCII 折叠到**大写**以保证 `'Z'(0x5A) < '_'(0x5F)` 的枚举顺序一致）。
   - 版本格式：`WorkspaceBackend` 返回的 `version` / `before` / `after` 必须为单调递增的 `v1`, `v2`, ...（满足 `tests/workspace_io_contract.cpp` 与 `tests/check_audit_log.py` 的连续版本链断言）；同时朱思思内部与管理/查询接口精确绑定 **SHA-256 内容对象哈希** 与 **工作树全局修订号 `rN`**。
   - 原子性与边界语义：
     - 同一把锁内取得读取字节、内容版本和后端 `sequence`；零字节/EOF 读取返回 `Status::ok` 且**不产生版本/序号、不进入 ReadSet**。
     - `write_file` 的追加偏移（`append=true`）与前后版本必须在同一事务确定；越界/超容量失败不得改写字节或推进版本。
     - `resize(..., allocation_only=true)` 仅在文件逻辑长度实际改变时推进内容版本，纯预分配空间不推进版本。
     - 文件删除/被替换后，仍存活的旧句柄（`OpenId`）继续读到原对象内容，直到最后一个句柄关闭才回收配额；路径重建必须分配新 `FileId`。
     - 目录子树移动保留全部后代 `FileId`，禁止移入自身后代或覆盖已有目录，支持仅改大小写重命名，且已打开目录句柄按最新路径枚举。
     - `flush(0)` 为卷级刷新，`flush(open_id)` 为文件级刷新；`mount.cpp` 的维护门控（`prepare` / `resume`）在 0 活动句柄并调用 `flush(0)` 后进入维护窗口，供朱思思执行原子 `restore`。

### 1.2 Windows 目标环境调研

- **刘松凌实测环境**（见 `docs/proj62-A-阶段工作总结与任务交接.md`）：
  - Windows x64 Build 26200，MSYS2 MinGW-w64 `g++ 16.2.0` + `dlltool`，WinFsp `2.1.25156`，PowerShell `7.6.9`，Python `3.8.3`，Git `2.45.1`。
- **朱思思的可用 Windows 主机**（通过 `termark` 连接 `windows-i5-12400-16g` / `100.91.212.61`）：
  - Windows 11 24H2 Build 26100（主机 `SISI`，管理员权限 `ADMIN=True`），`D:\` 剩余 31 GB。
  - 已安装 **Visual Studio Community 2022（MSVC 14.41.34120，`vcvars64.bat` 可用）**、`Git 2.39.1`、`Python 3.12.4`、`Windows PowerShell 5.1`、`winget`。
  - 尚未安装 MSYS2 MinGW-w64、PowerShell 7 和 WinFsp 2.1。
- **工程结论**：
  1. 朱思思的 C++20 核心与构建脚本必须同时兼容 **MSVC (`cl.exe`)** 与 **MinGW-w64 (`g++`/`gcc`)**（以及 macOS/Linux 本地开发），确保在朱思思的 Windows 机与刘松凌的 Windows 机均可零障碍构建。
  2. SQLite 采用 **内置官方 Amalgamation（SQLite 3.54.1，Public Domain）** 置于 `third_party/sqlite/`，避免 MSYS2/MSVC 各自配置 SQLite 开发库的版本不一致与链接问题，并按赛题要求披露版本、来源 URL、许可证与 SHA-256。

---

## 2 朱思思模块总体设计

### 2.1 目录与接口划分

| 路径 | 职责 |
| --- | --- |
| `third_party/sqlite/` | 官方 SQLite 3.54.1 Amalgamation（`sqlite3.c`, `sqlite3.h`）及 `THIRD_PARTY_NOTICE.md` |
| `contracts/workspace_admin.hpp` | **宋嘉桐 ↔ 朱思思管理、查询、ReadSet、派生知识、校验与故障注入公共契约**（纯 C++20，零 `<windows.h>` 依赖） |
| `src/core/sha256.{hpp,cpp}` | 自研零依赖 FIPS 180-4 SHA-256 |
| `src/core/path_utils.hpp` | 跨平台 UTF-8 ↔ `std::wstring`、Windows 大小写不敏感比较、属性与 FILETIME 工具 |
| `src/core/diff_engine.{hpp,cpp}` | 文本行级 Unified Diff + 二进制变更字节范围/长度/SHA-256 差异 |
| `src/core/json_utils.hpp` & `core_json.hpp` | 零依赖结构化 JSON 编解码（用于 CLI、RPC 与幂等请求持久化） |
| `src/core/sqlite_workspace.{hpp,cpp}` | 同时实现 `WorkspaceBackend`（供刘松凌挂载）与 `WorkspaceAdmin`（供宋嘉桐管理查询）的持久化版本核心 |
| `src/core/core_cli.cpp` | 独立 CLI（`proj62_core.exe`），提供 `init/status/write/read/history/diff/checkpoint/restore/fork/readset/knowledge-*/verify/stats/fault-op` |
| `src/core/build.{ps1,sh}` | Windows（支持 MinGW-w64 与 MSVC）与 POSIX 构建脚本 |
| `src/windows-fs/mount.cpp` & `build.ps1` | 可选 `--db <path> [--branch <name>] [--seed-sample]` 接入朱思思，默认仍为 `MemoryWorkspace` 保持 100% 向后兼容 |

### 2.2 SQLite 数据模型与事务边界

- **连接配置**：`PRAGMA foreign_keys = ON`、`PRAGMA journal_mode = WAL`、`PRAGMA synchronous = FULL`（压测对照可配 `NORMAL`）、`PRAGMA busy_timeout = 5000`。
- **核心表结构（14 张表）**：
  1. `meta`：全局单调 `next_file_id`、`next_sequence`、`clean_shutdown`、`unclean_recovery_count`。
  2. `content_objects(sha256 PRIMARY KEY, size, data, created_utc_ns)`：不可变整文件 SHA-256 去重对象库，跨修订与跨分支只读共享。
  3. `revisions` & `branches`：工作树全局修订 DAG（`parent_revision`）与分支头 `head_revision`、`parent_branch`、`fork_revision`、`git_head`。
  4. `branch_entries`：各分支当前工作树目录索引（`(branch, path_key)` 唯一），维护实时 `file_id`, `file_revision`, `content_sha256`, `size`, `allocated`, `attributes`, `FILETIME`。
  5. `revision_changes` + `snapshot_index` + `revision_snapshots`：增量变更日志 + 定期快照（每 64 个修订及所有 `init/checkpoint/restore/fork` 强制快照），支持 O(1)~O(64) 任意历史修订重建。
  6. `file_versions(branch, file_id, file_revision)`：按分支+文件对象+版本号的精确映射。
  7. `checkpoints`：命名检查点，绑定分支、目标修订、顺序号、持久化确认标记、`request_id` 与可选 `git_head`。
  8. `events`：全量持久化审计事件表（含主体会话、PID、创建时间、工具、证据层级、观察层级、前后版本与 SHA-256、`request_id`）。
  9. `readset`：仅记录**实际交付非零字节**的读取观测记录（零字节/EOF/失败读取不进入 ReadSet）。
  10. `knowledge_entries` & `knowledge_dependencies`：冻结测试报告/分析的依赖清单（支持自动从会话/任务 ReadSet 聚合，自动识别同一输入多版本 `mixed_versions` 与非精确观察层级 `incomplete_coverage`）。
  11. `management_requests`：`request_id` 幂等结果表，与业务变更在**同一事务**写入，解决“已提交但回执前崩溃/失联”的重试去重问题。
  12. `pending_operations`：多步骤暂存操作登记表，重启恢复时自动隔离未完成项（`in_progress -> quarantined`）并记录审计事件。

### 2.3 关键语义设计

1. **可审计恢复（`restore`）**：
   - 必须保证目标分支无活动句柄（在 `mount.cpp` 中强制先 `prepare` 进入维护门控再允许 `restore`，否则返回 `busy` / `maintenance_required`）。
   - 在单一 `BEGIN IMMEDIATE ... COMMIT` 事务内重建目标工作树、生成以恢复前修订为父的新修订 `r_new`、对变更文件单调递增 `file_revision`（避免 `vN` 重号破坏审计链）、写入 `restore` 事件与 `management_requests` 幂等记录，提交后执行 `SQLITE_CHECKPOINT_FULL`。
   - 恢复前内容与历史修订保持完整可查。
2. **分支派生（`fork`）**：
   - 仅复制目标修订的元数据索引到新分支 `branch_entries` 并记录 `copied_entries` 与 `copy_cost_ns`，不可变 `content_objects` 零拷贝共享。
   - 多分支通过各自 `SqliteWorkspace` 实例挂载，锁与句柄独立，写入与恢复互不影响。
3. **ReadSet 与派生知识失效判定**：
   - 查询 `evaluate_knowledge(knowledge_id, target_branch)` 时逐项比对 `file_id`、路径映射与 `content_sha256`，按优先级返回：
     - `stale`（依赖已变化：细分为 `content_changed` / `file_deleted` / `file_replaced` / `path_renamed` / `path_renamed_and_content_changed`）
     - `mixed_versions`（同一任务中同一输入观察到多个内容版本，提示在稳定状态重测）
     - `incomplete_coverage`（存在缓存/内存映射或空 ReadSet 等覆盖不足标记）
     - `fresh`（已记录输入匹配）
4. **故障恢复与测试专用三窗口屏障**：
   - `before_commit`：对象与索引已写入未提交事务 -> 强杀后 SQLite 回滚，零半条事件、零悬空引用，上一确认修订可读。
   - `after_commit_before_reply`：事务已提交但未输出回执 -> 强杀重启后状态已提交，相同 `request_id` 重试返回 `idempotent_replay=true` 且不产生重复修订。
   - `after_durable_confirm`：显式持久化确认后强杀 -> 重启后 `verify_integrity()` 逐项重算所有对象 SHA-256 并对照库外确认清单，丢失数=0、缺失引用=0，恢复后可继续写入。

---

## 3 当前原型验证与需要 Codex 重点审查的风险点

目前在 `b/version-core` 上已完成核心代码与测试原型，并在本地（macOS arm64，clang++ C++20 `-Wall -Wextra -Werror`）跑通首轮验证：
- 6 组 C++ 单元测试与 `WorkspaceBackend` 契约断言全部通过；
- 4 窗口外部 `SIGKILL` 故障强杀测试全部通过（恢复+校验 4.7~5.7 ms）；
- 1,000 × 4 KiB 基准：原生缓冲文件系统 120.68 ms，SQLite WAL (`NORMAL`) 484.29 ms，SQLite WAL (`FULL`) 569.56 ms；100 × 16 KiB 同内容重复写实现 100× 内容去重（1,638,400 B 逻辑字节 -> 16,384 B 唯一内容字节）。

**提请 Codex 重点从以下 7 个角度做严格、对抗性审查**：

1. **Windows 编译与 `<windows.h>` 兼容性**：
   - `mount.cpp` 先 `#include <windows.h>` 再 `#include "../core/sqlite_workspace.hpp"`，Windows 头文件未定义 `NOMINMAX` 时，`min`/`max` 宏是否会破坏 `src/core/` 中的 `std::min`/`std::max`？
   - MSVC (`cl.exe`) 与 MinGW-w64 (`g++`) 双工具链编译 `src/core/` 与 `third_party/sqlite/sqlite3.c` 的潜在告警/链接问题（如 `ssize_t`、`strncasecmp`、UTF-8 源码编码 `/utf-8`、`std::ofstream(wchar_t*)`、`sqlite3_column_blob` 类型转换等）。
   - `WidePathLess` 在非 ASCII Unicode 字母（或 Windows `CompareStringOrdinal` 与 SQLite `UPPER()` 的差异）上是否存在一致性漏洞？
2. **多进程 / 多分支并发与内存缓存一致性**：
   - 当 `proj62_mount.exe --db ws.db --branch main` 处于挂载态时，如果外部 `proj62_core.exe`（或第二个分支挂载）访问同一 `ws.db`：
     - `clean_shutdown` 标志是否会在双分支同时挂载时被误判为异常退出？
     - 如果外部 CLI 对已挂载分支执行写/恢复操作，挂载进程内存中的 `files_` 缓存会陈旧！是否应禁止外部对已挂载分支直接写入，或通过命名管道/控制通道统一路由到挂载服务进程？
3. **热路径性能与 `read()` 事务策略**：
   - 当前每次 `read()` 成功都会开启一次 `BEGIN IMMEDIATE ... COMMIT` 写入 `events` 与 `readset`。在 Windows NTFS + `synchronous=FULL` + WinFsp 实际挂载下，高频小块读取（如 Git/Python 遍历几千文件）是否会导致严重写放大或锁争用？有哪些既保一致性又可控开销的方案？
4. **挂载层与版本核心语义与 `check_audit_log.py` / WinFsp 回调对齐**：
   - `mount.cpp` 在 `--db` 模式下，`MountRestart`、`Maintenance`、`FailureAudit`、非 `main` 分支日志（`check_audit_log.py` 目前硬编码检查 `row["branch"] != "main"`！）以及 `restore` 后的版本链与 `check_audit_log.py` 是否存在冲突？
   - `SqliteWorkspace::rename` / `unlink` / `write_file` / `create` 在 `open_id` 记录（例如 `create` 写入 `events` 时 `open_id=0`）或失败事件记录上是否需要与刘松凌的日志严格对齐？
   - `file_versions`、`branch_entries`、`allocated_` 在 `unlinked` 句柄继续写入、关闭或恢复时是否存在配额计算误差或孤立对象？
5. **故障恢复、幂等与完整性边界**：
   - `after_commit_before_reply` 和 `before_commit` 故障点在 `write` / `restore` / `checkpoint` / `fork` 上是否存在窗口遗漏？
   - `management_requests` 查重逻辑中，如果客户端重用 `request_id` 但 `target` 写法不同（如 `"before-fix"` vs `"r3"`）或失败请求是否应记录？
   - `verify_integrity()` 是否遗漏检查 `branch_entries` 与 `reconstruct_tree(head_revision)` 的一致性、孤立事件或损坏的 `revision_changes`？
6. **宋嘉桐 ↔ 朱思思接口完备性与 Windows 命名管道/进程通信**：
   - 赛题分工文档规划宋嘉桐通过“仅限本机当前用户的命名管道”与工作区服务通信；当前 `mount.cpp` 仅走 stdin 控制命令、`core_cli` 直连 DB。在 Windows 正式联调时，应如何设计服务内控制通道（Named Pipe vs stdin）以及 `ws` CLI 协议？
7. **Windows 端真实落地与验收策略**：
   - 如何在 `windows-i5-12400-16g`（当前已有 MSVC 14.41 + Python 3.12 + Git 2.39 + Admin）上分两步落地：
     - 第 1 步：立即在 Windows NTFS 上编译并跑通朱思思独立验收（MSVC + 真实 Windows `TerminateProcess` 故障强杀 + NTFS 基准）；
     - 第 2 步：若装好 WinFsp 2.1 与 MinGW-w64/MSYS2，即在同一台 Windows 上跑通 `proj62_mount.exe --db ...` 真实挂载挂载层与版本核心联调，并形成第二台 Windows 复现证据。
