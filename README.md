# Agent-Versioned-Workspace

**面向智能体的版本化工作区 · 2026 操作系统设计赛 proj62 · ZHXZ 队**

系统通过 WinFsp 记录 Windows 工作区的文件操作，使用 SQLite 保存文件版本、检查点和读取依赖。用户可以查询各会话读写的版本、恢复文件，并检查先前的测试结论是否仍然适用。工作区自动历史与 Git 提交历史分别保存。

**团队约定在 Windows 原生环境完成开发、联调、评测和演示。** 下文的命令从普通 Windows 终端（PowerShell）运行，检出仓库和测试基线放在本地 NTFS 目录。环境约定与设计见[实施计划与三人分工](docs/proj62-实施计划与三人分工.md)。

## 初赛评审材料

- [系统设计与实验报告（PDF）](release/proj62设计与实验报告.pdf)
- [汇报与答辩 PPT](release/proj62汇报与答辩PPT.pptx)
- [成果演示视频（百度网盘）](https://pan.baidu.com/s/1B3vDpshG2iHcTASK3oWocA?pwd=vifv)，提取码 vifv，文件名《面向智能体的版本化工作区.mp4》。
- [Windows 源码提交包](release/proj62-ZHXZ-Windows-20261204.zip) · [SHA-256](release/proj62-ZHXZ-Windows-20261204.zip.sha256)
- [构建与复现说明](docs/提交版运行说明.md) · [第三方组件与 AI 使用声明](THIRD_PARTY_NOTICES.md)

### 验收证据索引

| 赛题要求 | 实现与证据 |
| --- | --- |
| 真实工作区兼容 | Windows + WinFsp 实际挂载，兼容 Git 与 Python 测试。[Codex 实测](evidence/windows/c-registered-repair-20261129/summary.json) · [Aider 实测](evidence/windows/aider-local-20261204/summary.json) |
| 多主体归因 | 用户与两个会话交叉操作，按独立真值报告准确率、漏报和误报。[三主体对照](evidence/windows/cross-session/) |
| 自动版本与时间旅行 | 自动历史、差异、检查点、恢复审计及派生分支。[控制台说明](docs/proj62-持久化可视化控制台.md) |
| 共享访问与并发一致性 | 文件共享模式、命名空间冲突、恢复门控与双分支挂载。[Windows 实施与实验](docs/proj62-A-Windows工作区实施手册.md) · [持久化验收](evidence/windows/final-review-20261209/persistent.json) |
| 异常恢复与完整性 | 强制终止、重新挂载、逐对象核验和事务重试。[故障实验](evidence/windows/final-review-20261209/fault.json) |
| 读取依赖与派生知识 | ReadSet 记录版本与哈希，恢复及重挂载后可识别失效结论。[真实任务结果](evidence/windows/aider-local-20261204/summary.json) |
| Git 共存 | 挂载卷内执行提交、切换、变基、重置及完整性检查。[Git 工作流](evidence/windows/final-audit-20261126/git/application-truth.json) |
| 量化评测与交付 | [NTFS 与持久化挂载三轮基准](evidence/windows/dashboard-20261125/persistent-benchmark.json) · [存储与核心层扩展性](evidence/windows/b-mingw-and-ab-mount/mingw_benchmark.json) · [12 月 9 日回归](evidence/windows/final-review-20261209/summary.json) |

12 月 9 日复跑覆盖核心 8 组、CLI 3 项、控制台 8 组、持久化挂载 5 组、故障恢复 6 项和 Git 完整性检查。真实模型部分使用上表的独立实测记录。归因结论以真值样本及可观测回调为范围，知识失效通过查询呈现。

## 项目成员

| 成员 | 主要工作 |
| --- | --- |
| 刘松凌 | 实现 Windows 挂载与操作归因，集成持久化控制台和回归脚本。 |
| 朱思思 | 实现 SQLite 版本核心、恢复事务和读取依赖校验，验证持久性。 |
| 宋嘉桐 | 实现会话启动器、命令行与归因评测，完成真实 Codex 修复验收。 |

## 集成与验收记录

**2026-11-29：宋嘉桐已完成 PR #8 第二台 Windows 的真实 Codex 连续验收。** 在提交 `0f915b6` 上从干净目录编译，核心回归 8/8 与真实 Codex 修复均通过；根 Agent 和测试子进程使用同一任务正式登记，ReadSet 捕获修复前后版本及 SHA-256，检查点恢复和重挂载后的知识失效状态一致，最终完整性检查通过。[宋嘉桐验收说明](docs/proj62-C-实施与验收.md#pr-8-第二台-windows-连续验收) · [结构化摘要](evidence/windows/c-registered-repair-20261129/summary.json)

2026-11-26 已按八项题面要求完成一轮当前版本实测审查，包含真实 Codex、持久化 Git、三主体归因、恢复与控制台。逐项结论、证据边界及最终收尾出口见 [题面逐项验收与收尾计划](docs/proj62-题面逐项验收与收尾计划-20261126.md)。

**2026-11-25：持久化工作区可视化控制台已接入 挂载层、版本核心与启动器。** 运行 Windows 持久化挂载后，可在浏览器查看事件、文件版本、差异、检查点、分支、ReadSet 和知识失效，创建检查点、恢复及派生会实际调用后台。入口为 scripts/start-dashboard.ps1；详细运行和演示步骤见 [持久化可视化控制台](docs/proj62-持久化可视化控制台.md)。真实挂载 HTTP 验证 8 组、核心 8 组、CLI 3 项及原有挂载层与版本核心持久化回归 5 组通过。当前交付记录见 evidence/windows/dashboard-20261125。

设计方案、三人分工、刘松凌的工作总结和实验记录统一放在 [docs 文档目录](docs/)。

[刘松凌阶段工作总结与任务交接](docs/proj62-A-阶段工作总结与任务交接.md)与[朱思思阶段工作总结与任务交接](docs/proj62-B-阶段工作总结与任务交接.md)分别汇总了挂载层与版本核心的职责、代码位置、实验数据、复跑步骤、已知限制与联调交接任务。

**截至 2026-11-21，刘松凌的 Windows 适配层独立验收已通过，包括文件语义、主体证据、错误审计、维护门控、Git、两个真实 Agent 会话和一键复跑。** 挂载层默认使用进程内存后端以保持刘松凌既有 24 项实验可复跑。[刘松凌独立交付与接入说明](docs/proj62-A-Windows工作区实施手册.md)

**截至 2026-11-22，朱思思的持久化版本核心（C++20 + 内置官方 SQLite 3.54.1 Amalgamation）及挂载层与版本核心真实 WinFsp 2.1 持久化挂载联调已在分支 `b/version-core` 完成实现与原生 Windows 11 实测验收**，包含 Win32 内核规范路径单分支排他所有权、内容去重与自动历史、时间旅行恢复、分支派生、ReadSet 按版本区间追踪与派生知识失效、单快照完整性校验、Windows 本机可取消重叠 I/O Named Pipe 控制面，以及 `mount.cpp` 的可选 `--db` / `--branch` / `--pipe` 接入。已在原生 Windows 11 Build 26100 NTFS 同时通过 **MSVC 14.41 x64** 与 **MinGW-w64 GCC 16.2.0** 双工具链验收（零告警、8 组 C++ 单元与契约测试、6 窗口强杀/符号链接分支锁/Named Pipe 边界验证、跨工具链共享库一致性），并在 **WinFsp 2.1.25156** 真实挂载下通过刘松凌内存后端零回归（12/12 PASS）、`run_m1_mount.ps1 -PersistentDb` 持久化全套及 `--db` 双向审计对账（12/12 PASS + 3 组成对归因对照）、5 组（覆盖 7 项场景）挂载层与版本核心端到端真挂载集成测试（含 `W:`/`X:` 双分支同时挂载、真实挂载强杀重启、真实 Win32 `FILE_FLAG_DELETE_ON_CLOSE` 打开期强杀故障门控、在线 Named Pipe 维护恢复与 ReadSet/知识失效），以及同机 1,000 文件 NTFS vs WinFsp 内存 vs WinFsp SQLite WAL FULL 挂载基准。[MSVC 验收证据](evidence/windows/b-core-msvc-delivery) · [MinGW 与 WinFsp 挂载层与版本核心联调证据](evidence/windows/b-mingw-and-ab-mount) · [朱思思设计方案与联调计划](docs/proj62-B-设计方案与Windows联调计划.md)

**截至 2026-11-23，宋嘉桐已接入朱思思的正式 Named Pipe 控制面并完成本机 WinFsp 持久化总评测。** 在线启动器先以 `CREATE_SUSPENDED` 创建真实目标进程，使用 PID 与 Windows 创建 FILETIME 完成 `register_session` 后才恢复执行；`workspace call` 统一覆盖状态、历史、差异、检查点、恢复、派生、ReadSet、知识与校验请求。本机已通过宋嘉桐快速验收、宋嘉桐↔朱思思注册/查询、3/3 挂载主体归因、挂载层与版本核心 7 项真实挂载场景、单个真实 Codex 持久化修复，以及两个重叠真实 Codex 会话的并发修复；单 Agent 与双 Agent 分别记录 4,965/38 和 9,889/76 条事件/版本化内容操作。[宋嘉桐实施与验收](docs/proj62-C-实施与验收.md) · [本机精选证据](evidence/windows/c-delivery/winfsp-local-20261123)

独立验收包含扩展 C++ 契约和 18 种配置、共 24 次挂载实验。两个 Codex 会话通过 MCP 文件工具在同一挂载盘同时修复各自项目。schema 3 记录打开者进程创建时间及可执行路径，失败请求和 EOF 保留状态码。活动句柄释放后可以进入维护状态，阻止新打开并等待朱思思执行管理事务。[验收数据](evidence/windows/a-independent-delivery)

4,000 个 4 KiB 文件的同一构建对照中，保留日志时，新目录查询使创建、写入、读回并校验的总耗时中位数从 21.25 秒降至 3.98 秒，每组测量三轮。[挂载与性能实验记录](docs/M1-自研挂载原型记录.md) · [已选原始测量数据](evidence/windows)

两个受控会话的 Python 和 Git 进程已完成归因对照。继承句柄和延期删除用例说明，部分回调只能确定句柄打开者。只读内存映射在原生 NTFS 和 WinFsp 上各测三轮。在 WinFsp 上，从映射中首次取 2 字节时挂载层记录了 4096 字节以及对应文件版本，同一映射中接下来的 24 次重复读取均无新增回调。[归因实验记录](docs/M1-归因实测记录.md) · [内存映射原始数据](evidence/windows/mapped-read)

三主体交叉读写实验在同一个 WinFsp 工作区验证用户、甲乙两个 PowerShell 会话及其 Python 和 Git 工具。三轮中 18 条已登记操作均匹配主体、工具和版本，3 条未登记读取均保留为未知。[A3 实验记录](docs/M1-归因实测记录.md) · [原始数据](evidence/windows/cross-session)

真实 Codex CLI 0.170.0 通过自研文件工具适配，在 W: 连续三轮修复了 Python 函数并通过两个测试。挂载日志能关联旧源码读取、修复写入和测试子进程读取新版本。原生沙箱工具的 WinFsp 写入存在 Access denied 兼容性问题，失败记录和适配范围已归档。[Agent 实验记录](docs/M1-归因实测记录.md) · [原始数据](evidence/windows/agent-repair)

早期 schema 2 回归中的 10460 条事件及 659 条内容事件均通过自动审计校验。schema 3 在此基础上增加错误、空读及打开者进程实例字段，历史数据仍可复算，持久化审计由朱思思的后端联调确认。[审计实验记录](docs/M1-归因实测记录.md) · [schema 2 原始数据](evidence/windows/audit-schema-v2)

## 目录与分工

| 成员 | 负责范围 | 联调时交付 |
| --- | --- | --- |
| 刘松凌 | [`src/windows-fs/`](src/windows-fs/)，Windows 挂载、文件语义和操作归因 | 标准化文件请求、可观测的进程证据、错误码和已知覆盖边界 |
| 朱思思 | [`src/core/`](src/core/)，C++20 版本核心和内置 SQLite 3.54.1 事务，负责历史、检查点、恢复、派生、ReadSet、知识失效与 Named Pipe 控制面 | 给刘松凌返回字节与对应版本、写入前后版本和事件顺序；给宋嘉桐提供管理与查询接口、恢复状态、本机管道和故障测试入口 |
| 宋嘉桐 | Agent 接入、CLI、端到端测试和基准。现有实验入口在 [`tests/`](tests/) | 可复现的 Agent 任务、独立记录的预期结果，以及原生 NTFS 对照 |

公共接口放在 [`contracts/`](contracts/)。三条交接线分别推进：

- **刘松凌 ↔ 朱思思文件请求。** 第一轮使用现有 C++ 接口和内存后端，对齐文件 ID、打开实例、偏移、实际长度、状态码和版本。朱思思的持久化核心接入后，刘松凌用同一组读写断言复跑。重命名、刷写和恢复门控在扩展接口时另行对齐。
- **宋嘉桐 → 刘松凌会话登记。** 宋嘉桐提供会话 ID、根进程 PID、创建时间和工具身份。刘松凌提供可复跑的挂载入口、事件字段和证据覆盖范围，宋嘉桐据此核对应用实际读到的结果。
- **宋嘉桐 ↔ 朱思思管理与查询。** 对齐请求 ID、分支与目标修订，以及检查点、恢复、查询和派生的返回值。宋嘉桐控制故障触发时机并提供预期结果，朱思思验证重启后已确认的版本和引用完整。ReadSet 记录读取时观察到的文件及其版本。

完整职责、请求与响应样例及验收条件见[实施计划与三人分工](docs/proj62-实施计划与三人分工.md)第 4 节。

## 在 Windows 上构建与验证

从仓库根目录运行。当前构建脚本使用 MSYS2 提供的 MinGW-w64 `g++`、`dlltool`。Git for Windows 用于协作，Python 3 用于基线与验证脚本。

### 运行挂载层与版本核心内存接口测试

将支持 C++20 的 MinGW-w64 `g++` 加到 `PATH`，在 PowerShell 中执行。

```powershell
New-Item -ItemType Directory -Force .\build | Out-Null
g++ -std=c++20 -Wall -Wextra -Werror .\tests\workspace_io_contract.cpp -o .\build\workspace_io_contract.exe
if ($LASTEXITCODE -ne 0) { throw 'Workspace I/O contract build failed.' }
.\build\workspace_io_contract.exe
```

预期同一文件的两次打开得到不同句柄。覆写前读到 `BC@v1`，覆写后读到 `XY@v2`。测试还会核对事件顺序、写入权限和句柄关闭。这个用例可以独立于 WinFsp 运行，供挂载层与版本核心联调时复用。

### 构建与验收朱思思版本核心

朱思思核心内置官方 SQLite 3.54.1 Amalgamation（[`third_party/sqlite/`](third_party/sqlite/THIRD_PARTY_NOTICE.md)），可在原生 Windows 上使用 **MSVC 2022** 或 **MinGW-w64** 一键构建并运行 8 组单元测试、6 窗口强杀/符号链接分支锁/Named Pipe 真值测试及 NTFS 性能基准（无需预先安装 WinFsp）：

```powershell
.\tests\run_b_acceptance.ps1 -Toolchain MSVC
# 或在 MinGW-w64 (GCC 16.2.0) 环境中：
.\tests\run_b_acceptance.ps1 -Toolchain MinGW
# A+B 真实 WinFsp 2.1 持久化挂载 7 项端到端集成测试（需先运行 .\src\windows-fs\build.ps1）：
python -B .\tests\ab_persistent_mount_truth.py --mount-exe .\build\windows-fs\proj62_mount.exe --core-cli .\build\core-mingw\proj62_core.exe --drive W: --second-drive X: --output .\results\ab_integration.json
```

构建含持久化选项的 WinFsp 挂载程序（`.\src\windows-fs\build.ps1`，产物位于 `build\windows-fs\proj62_mount.exe`）后，可通过位置参数 `W: .\results\mount.tsv` 搭配 `--db <path> --branch <name> --pipe <name>` 启用 SQLite 持久化后端与本机命名管道控制面；省略 `--db` 时默认保持刘松凌的内存后端行为。详情见[朱思思阶段工作总结与任务交接](docs/proj62-B-阶段工作总结与任务交接.md)。

### 运行 Windows 原生基线

在 Windows 的 NTFS 卷上，从仓库根目录使用 PowerShell、Python 3 和 Git 运行以下命令。

```powershell
New-Item -ItemType Directory -Force .\build\ntfs-baseline | Out-Null
.\tests\run_windows_experiments.ps1 -Baseline .\build\ntfs-baseline -OutputDirectory .\results\ntfs-baseline
```

输出包括各用例的 JSON 和 `benchmark.json`。可与同机挂载实验的应用真值和计时数据对照。

### 构建 WinFsp 适配层

构建环境为 Windows x64、WinFsp v2.1 SDK 和可从 `PATH` 调用的 MinGW-w64 `g++`、`dlltool`。运行挂载程序还需要 WinFsp 驱动和运行库。

```powershell
.\src\windows-fs\build.ps1
```

使用 PowerShell 7、WinFsp Developer 组件和空闲盘符复跑以下实验。脚本会在每项实验结束后卸载，并将应用真值与回调日志写到挂载外的 results 目录。

~~~powershell
.\tests\run_m1_mount.ps1 -Drive W: -DirectoryWorkflow
.\tests\run_m1_mount.ps1 -Drive W: -GitWorkflow -InTreeGit
.\tests\run_m1_mount.ps1 -Drive W: -Attribution -TrackJob
.\tests\run_m1_mount.ps1 -Drive W: -MappedRead
.\tests\run_m1_mount.ps1 -Drive W: -CrossSession
.\tests\run_m1_mount.ps1 -Drive W: -Maintenance
.\tests\run_m1_mount.ps1 -Drive W: -FailureAudit
~~~

每项正常挂载实验会在卸载后输出 `audit-check.json`，校验当前日志的事件序号、时间和内容版本链。强杀重启、关闭日志的诊断按各自实验口径收集结果。

真实 Agent 实验需要已登录的独立 Codex CLI 0.170.0。将本机的独立 CLI 路径填入下面的变量。首次实验中，Windows 原生沙箱读写存在兼容性限制；`-AgentFixtureTools` 使用本项目实现的三个 MCP 工具读取测试文件、写入 Agent 生成的函数并启动固定测试。该次进程的工具授权限于这三个工具。默认模型由 CLI 选择，本轮未固定模型标识。

~~~powershell
$agent = 'C:\path\to\standalone\codex.exe'
pwsh -NoProfile -File .\tests\run_m1_mount.ps1 -Drive W: -AgentRepair -AgentExecutable $agent -AgentFixtureTools
pwsh -NoProfile -File .\tests\run_m1_mount.ps1 -Drive W: -AgentPair -AgentExecutable $agent -AgentFixtureTools
pwsh -NoProfile -File .\tests\run_a_acceptance.ps1 -Drive W: -AgentExecutable $agent
~~~

复跑从同一份含错误的函数开始，先确认测试失败，随后收集 Agent 工具输出、源码差异及测试结果，再独立执行测试。应用真值、Job 成员记录、完整回调与成功或失败结果均保存到挂载外的运行目录。[实测环境、七轮尝试与数据说明](docs/M1-归因实测记录.md)

本仓库的 evidence/windows 保存了精选的 NTFS 基线 JSON 和性能实验原始数据。性能目录名对应实验记录中的本机运行编号。每个目录的 application-truth.json 包含原始样本；启用分段诊断的用例另附 profile.json。完整 TSV 可用实验记录中的命令重新生成。[实验说明](docs/M1-自研挂载原型记录.md)

## 提交分支与联调流程

`main` 用于集成。建议每项任务开一个分支，分支名用 `a/…`、`b/…` 或 `c/…` 加主题。下面以朱思思的版本核心为例，命令都在 PowerShell 中运行。

1. **第一次检出。** 在本地 NTFS 上选一个存放仓库的目录，使用已获仓库访问权限的 GitHub 账号克隆。已有本地副本时直接进入仓库。

   ```powershell
   git clone https://github.com/LSL-00/Agent-Versioned-Workspace.git
   Set-Location .\Agent-Versioned-Workspace
   ```

2. **同步并开分支。** 先用 `git status --short --branch` 确认当前分支和未提交改动。首次做这项任务时从最新 `origin/main` 开分支。已有本地任务分支时用 `git switch b/version-core`，如果它跟踪远端同名分支，可用 `git pull --ff-only` 同步。如果该远端分支是项目成员创建的，先 `git fetch origin`，再用 `git switch --track origin/b/version-core` 建立本地副本。

   ```powershell
   git fetch origin
   git switch -c b/version-core origin/main
   ```

3. **检查、提交、推送。** 先跑本次改动涉及的测试，再按文件暂存。以下示例在 `src/core/` 已有实现后使用。若改了测试或公共接口，也按实际改动逐项暂存。

   ```powershell
   git status --short --branch
   git diff --check
   git add -- src/core/
   git diff --cached
   git commit -m "Implement the version storage core"
   git push -u origin b/version-core
   ```

   首次推送加 `-u`，之后在同一分支可以直接用 `git push`。一个提交对应一项实际改动，数据库、临时日志和测试产物留在本地。

4. **开 PR 并联调。** 在 GitHub 发起 `b/version-core` → `main` 的 PR。写明改动范围、复现命令、实测结果和待联调项。修改 `contracts/` 时附请求与响应样例，并注明哪些调用方需要跟进。刘松凌、朱思思、宋嘉桐可以在同一 PR 里对照预期字节、版本、错误码和日志，确认后再合并。

5. **跟进 `main` 更新。** 任务分支需要同步项目成员已经合并的改动时，先保存自己的工作，再在任务分支运行 `git fetch origin` 和 `git merge origin/main`。遇到共享接口冲突，先与对应成员核对字段和语义，解决后重跑受影响的测试并推送。

6. **PR 合并后同步本地。** 回到 `main` 拉取已合并的版本，再从新的基线开始下一项任务。

   ```powershell
   git switch main
   git pull --ff-only origin main
   ```

实验记录带上提交号、Windows 和工具版本、命令及输出位置。分别标明内存接口测试、原生 NTFS 基线和真实挂载测试的结果，便于项目成员在同一条件下复跑。

## 2026 年 12 月 4 日提交版

本轮集成回归六步通过，新增自定义 WinFsp 安装目录的运行库发现。构建、验收与证据说明见 [提交版运行说明](docs/提交版运行说明.md)。

## Aider 本地模型补充验收

2026 年 12 月 4 日，Aider 0.86.2 配合本机 Ollama qwen2.5:1.5b 完成直接文件访问的修复、主体登记、ReadSet、知识失效、恢复及重挂载验收。复现命令和覆盖边界见 [Aider 接入说明](docs/第二种智能体Aider接入与验收.md)，原始结果位于 evidence/windows/aider-local-20261204。
本轮集成回归六步通过，新增自定义 WinFsp 安装目录的运行库发现。构建、验收与证据说明见 [提交版运行说明](docs/提交版运行说明.md)。

- **无 Codex CLI 评委核查入口**：在 Windows 11 + WinFsp 环境编译后，可直接运行 `.\scripts\integrated-acceptance.ps1` 与 `python -B .\tests\c_registered_repair_truth.py --scripted` 完成无模型全链路验证。集成验收在 ZIP 解压目录校验 `FILES.sha256`，在 Git 检出目录运行 `git fsck`。真实 Codex 实测原始记录保存在 `evidence/windows/c-registered-repair-20261129/`。
- **开源协议、第三方组件与 AI 披露**：项目代码遵循 **GPL-3.0-or-later**（见 [LICENSE](LICENSE)），文档与视频遵循 **CC-BY-SA 4.0**；第三方组件声明（SQLite 3.54.1 Amalgamation、WinFsp 2.1 等）与 AI 辅助工具使用说明见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
