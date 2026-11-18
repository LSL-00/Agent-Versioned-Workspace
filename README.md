# Agent-Versioned-Workspace

**面向智能体的版本化工作区 · 2026 操作系统设计赛 proj62 · ZHXZ 队**

当用户和多个编码智能体在同一个工作区修改代码时，我们希望知道是谁读写了哪个文件版本、改坏后能恢复到哪里，以及先前的测试结论还适不适用于现在的文件。项目以 Windows 为主平台，计划在保留 Git 提交流程的同时，记录两次提交之间的文件操作和版本变化。

## 当前进展

**M1 是单文件原型。** WinFsp 适配层使用内存后端，提供四字节的 `sample.bin`，通过 [A/B 公共接口](contracts/workspace_io.hpp)执行打开、读取、等长覆写和关闭。一次读取同时返回字节、版本和事件序号。挂载程序在挂载盘之外记录 TSV，包含文件和句柄标识、操作范围、版本以及可取得的打开者 PID。

[M1 验证记录](M1-自研挂载原型记录.md)记载了 Windows x64 构建、内存后端接口测试和原生 NTFS 双进程读写测试。WinFsp 实际挂载与回调日志仍待验证。原型在内存中保留最新内容，打开者 PID 只提供句柄来源。持久化历史、检查点、恢复和读取依赖由后续核心模块实现。

## 目录与分工

| 成员 | 负责范围 | 联调时交付 |
| --- | --- | --- |
| A | [`src/windows-fs/`](src/windows-fs/)，Windows 挂载、文件语义和操作归因 | 标准化文件请求、可观测的进程证据、错误码和已知覆盖边界 |
| B | `src/core/`（规划），SQLite 事务、内容版本、历史查询、检查点、恢复和派生 | 字节与对应版本、写入前后版本、事件顺序，以及 ReadSet（读取过的文件及其版本） |
| C | Agent 接入、CLI、端到端测试和基准。现有实验入口在 [`tests/`](tests/) | 可复现的 Agent 任务、独立记录的预期结果，以及原生 NTFS 对照 |

公共接口放在 [`contracts/`](contracts/)。完整职责、接口样例与验收条件见[实施计划与三人分工](proj62-实施计划与三人分工.md)。

## 本地验证

### 运行 A/B 内存接口测试

在 macOS 或 Linux 上，从仓库根目录使用支持 C++20 的编译器运行以下命令。

```sh
mkdir -p build
c++ -std=c++20 -Wall -Wextra -Werror tests/workspace_io_contract.cpp -o build/workspace_io_contract
./build/workspace_io_contract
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

## 协作方式

建议从最新的 `origin/main` 开个人任务分支，通过 PR 集成。下面以 B 的版本核心为例。

```sh
git fetch origin
git switch -c b/version-core origin/main
```

- **接口先对齐。** 改 `contracts/` 时，在 PR 里附一组请求和响应样例，写清错误码、实际读写长度、版本号和顺序号。A 可以继续用内存后端验证回调，B 可以直接跑接口测试，C 可以按同一份预期结果编写用例。
- **一个 PR 聚焦一个改动。** 提交后用 `git push -u origin b/version-core` 推送示例分支，再向 `main` 开 PR。PR 里写清改动、复现命令、实际结果和待联调事项，方便队友复跑和接手。
- **实验说明注明运行条件。** 记录提交号、操作系统和工具版本、命令、输出位置。区分内存接口测试、原生 NTFS 基线和真实挂载测试，并将通过、失败和待验证的用例分别标明。
