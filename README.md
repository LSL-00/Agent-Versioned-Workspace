# Agent-Versioned-Workspace

**面向智能体的版本化工作区 · 2026 操作系统设计赛 proj62 · ZHXZ 队**

当用户和多个编码智能体在同一个工作区修改代码时，我们希望知道是谁读写了哪个文件版本、改坏后能恢复到哪里，以及先前的测试结论还适不适用于现在的文件。项目计划在保留 Git 提交流程的同时，记录两次提交之间的文件操作和版本变化。

**团队约定在 Windows 原生环境完成开发、联调、评测和演示。** 下文的命令从普通 Windows 终端（PowerShell）运行，检出仓库和测试基线放在本地 NTFS 目录。环境约定与设计见[实施计划与三人分工](proj62-实施计划与三人分工.md)。

## 当前进展

**M1 是单文件原型。** WinFsp 适配层使用内存后端，提供四字节的 `sample.bin`，通过 [A/B 公共接口](contracts/workspace_io.hpp)执行打开、读取、等长覆写和关闭。一次读取同时返回字节、版本和事件序号。挂载程序在挂载盘之外记录 TSV，包含文件和句柄标识、操作范围、版本以及可取得的打开者 PID。

[M1 验证记录](M1-自研挂载原型记录.md)记载了 Windows x64 构建、内存后端接口测试和原生 NTFS 双进程读写测试。WinFsp 实际挂载与回调日志仍待验证。原型在内存中保留最新内容，打开者 PID 只提供句柄来源。持久化历史、检查点、恢复和读取依赖由后续核心模块实现。

## 目录与分工

| 成员 | 负责范围 | 联调时交付 |
| --- | --- | --- |
| A | [`src/windows-fs/`](src/windows-fs/)，Windows 挂载、文件语义和操作归因 | 标准化文件请求、可观测的进程证据、错误码和已知覆盖边界 |
| B | `src/core/`（规划），C++ 版本核心和 SQLite 事务，负责历史、检查点、恢复、派生和 ReadSet | 给 A 返回字节与对应版本、写入前后版本和事件顺序；给 C 提供管理与查询接口、恢复状态和故障测试入口 |
| C | Agent 接入、CLI、端到端测试和基准。现有实验入口在 [`tests/`](tests/) | 可复现的 Agent 任务、独立记录的预期结果，以及原生 NTFS 对照 |

公共接口放在 [`contracts/`](contracts/)。三条交接线分别推进：

- **A ↔ B 文件请求。** 第一轮使用现有 C++ 接口和内存后端，对齐文件 ID、打开实例、偏移、实际长度、状态码和版本。B 的持久化核心接入后，A 用同一组读写断言复跑。重命名、刷写和恢复门控在扩展接口时另行对齐。
- **C → A 会话登记。** C 提供会话 ID、根进程 PID、创建时间和工具身份。A 提供可复跑的挂载入口、事件字段和证据覆盖范围，C 据此核对应用实际读到的结果。
- **C ↔ B 管理与查询。** 对齐请求 ID、分支与目标修订，以及检查点、恢复、查询和派生的返回值。C 控制故障触发时机并提供预期结果，B 验证重启后已确认的版本和引用完整。ReadSet 记录读取时观察到的文件及其版本。

完整职责、请求与响应样例及验收条件见[实施计划与三人分工](proj62-实施计划与三人分工.md)第 4 节。

## 在 Windows 上构建与验证

从仓库根目录运行。当前构建脚本使用 MSYS2 提供的 MinGW-w64 `g++`、`dlltool`。Git for Windows 用于协作，Python 3 用于基线与验证脚本。

### 运行 A/B 内存接口测试

将支持 C++20 的 MinGW-w64 `g++` 加到 `PATH`，在 PowerShell 中执行。

```powershell
New-Item -ItemType Directory -Force .\build | Out-Null
g++ -std=c++20 -Wall -Wextra -Werror .\tests\workspace_io_contract.cpp -o .\build\workspace_io_contract.exe
if ($LASTEXITCODE -ne 0) { throw 'Workspace I/O contract build failed.' }
.\build\workspace_io_contract.exe
```

预期同一文件的两次打开得到不同句柄。覆写前读到 `BC@v1`，覆写后读到 `XY@v2`。测试还会核对事件顺序、写入权限和句柄关闭。这个用例可以独立于 WinFsp 运行，供 A/B 联调时复用。

### 运行 Windows 原生基线

在 Windows 的 NTFS 卷上，从仓库根目录使用 PowerShell、Python 3 和 Git 运行以下命令。

```powershell
New-Item -ItemType Directory -Force .\build\ntfs-baseline | Out-Null
.\tests\run_windows_experiments.ps1 -Baseline .\build\ntfs-baseline -OutputDirectory .\results\ntfs-baseline
```

输出包括各用例的 JSON 和 `benchmark.json`。这组结果用于后续与版本化工作区对照。当前挂载原型的验证范围是下方的 `sample.bin` 用例。

### 构建 WinFsp 适配层

构建环境为 Windows x64、WinFsp v2.1 SDK 和可从 `PATH` 调用的 MinGW-w64 `g++`、`dlltool`。运行挂载程序还需要 WinFsp 驱动和运行库。

```powershell
.\src\windows-fs\build.ps1
```

构建产物为 `build/windows-fs/proj62_mount.exe`。挂载和双终端验证见 [M1 操作步骤](M1-自研挂载原型记录.md#安装后验证)。使用空闲盘符，把 TSV 日志放在挂载外，并用应用侧 JSON 对照实际回调。

## 提交分支与联调流程

`main` 用于集成。建议每项任务开一个分支，分支名用 `a/…`、`b/…` 或 `c/…` 加主题。下面以 B 的版本核心为例，命令都在 PowerShell 中运行。

1. **第一次检出。** 在本地 NTFS 上选一个存放仓库的目录，使用已获仓库访问权限的 GitHub 账号克隆。已有本地副本时直接进入仓库。

   ```powershell
   git clone https://github.com/LSL-00/Agent-Versioned-Workspace.git
   Set-Location .\Agent-Versioned-Workspace
   ```

2. **同步并开分支。** 先用 `git status --short --branch` 确认当前分支和未提交改动。首次做这项任务时从最新 `origin/main` 开分支。已有本地任务分支时用 `git switch b/version-core`，如果它跟踪远端同名分支，可用 `git pull --ff-only` 同步。如果该远端分支是队友创建的，先 `git fetch origin`，再用 `git switch --track origin/b/version-core` 建立本地副本。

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

4. **开 PR 并联调。** 在 GitHub 发起 `b/version-core` → `main` 的 PR。写明改动范围、复现命令、实测结果和待联调项。修改 `contracts/` 时附请求与响应样例，并注明哪些调用方需要跟进。A、B、C 可以在同一 PR 里对照预期字节、版本、错误码和日志，确认后再合并。

5. **跟进 `main` 更新。** 任务分支需要同步队友已经合并的改动时，先保存自己的工作，再在任务分支运行 `git fetch origin` 和 `git merge origin/main`。遇到共享接口冲突，先与对应成员核对字段和语义，解决后重跑受影响的测试并推送。

6. **PR 合并后同步本地。** 回到 `main` 拉取已合并的版本，再从新的基线开始下一项任务。

   ```powershell
   git switch main
   git pull --ff-only origin main
   ```

实验记录带上提交号、Windows 和工具版本、命令及输出位置。分别标明内存接口测试、原生 NTFS 基线和真实挂载测试的结果，便于队友在同一条件下复跑。
