# proj62 宋嘉桐：Agent 接入、CLI 与评测

更新日期：2026 年 11 月 29 日。

## PR #8 第二台 Windows 连续验收

宋嘉桐已从 PR #8 基线提交 `0f915b6` 在另一台原生 Windows 11（Build 26200、NTFS、WinFsp 2.1.25156）干净编译，并用已登录的独立 Codex CLI `0.171.0-alpha.13.2` 运行新增连续验收脚本。核心单元与契约回归 8/8 通过，真实 Codex 修复链路通过，运行结束后 `W:` 已卸载且无残留挂载进程。[环境](../evidence/windows/c-registered-repair-20261129/environment.json) · [结果摘要](../evidence/windows/c-registered-repair-20261129/summary.json) · [进程登记](../evidence/windows/c-registered-repair-20261129/registration.json) · [回调覆盖](../evidence/windows/c-registered-repair-20261129/callback-coverage.json)

本轮用同一 `session`/`task_id` 正式登记了根 Codex（PID 35284）、修复工具子进程和独立测试子进程（PID 25800）。ReadSet 同时记录修复前 `totals.py` 的 `v2`/SHA-256 `48cabc…dd0f`，以及测试子进程读取的修复后 `v4`/SHA-256 `195808…92b2`。知识状态在恢复前为 `mixed_versions`，恢复后变为 `stale`，卸载并重挂载后仍为 `stale`；检查点和恢复均为持久提交，最终 `verify` 的 SQLite、外键、分支树、对象、ReadSet 与知识检查全部通过。

复跑命令（`W:` 必须空闲）：

```powershell
python -B .\tests\c_registered_repair_truth.py --codex (Get-Command codex.exe).Source
```

当前电脑已安装 WinFsp 2025 Core 与 Developer Files，并通过宋嘉桐快速验收、宋嘉桐↔朱思思 Named Pipe 端到端注册/查询、朱思思的 MinGW 8/8 核心单测、6/6 强杀恢复与所有权/Named Pipe 测试，以及完整的 挂载层、版本核心与启动器 持久化真实挂载复跑。

本机 `W:`/`X:` 实测包括：基础挂载 45 条回调；宋嘉桐两会话持久化联调 68 条事件、3/3 精确归因；挂载层与版本核心 5 组覆盖 7 项恢复/双分支/强杀/删除故障/ReadSet/知识场景全部通过；单个真实 Codex 持久化修复记录 4,965 条事件与 38 次版本化内容操作；两个重叠真实 Codex 会话均完成修复和独立测试，记录 9,889 条事件与 76 次版本化内容操作。[本机精选证据](../evidence/windows/c-delivery/winfsp-local-20261123)

本机另使用独立 Codex CLI 0.171.0-alpha.13 完成了一次原生 NTFS 真实 Agent 基线。Agent 通过三个受限夹具工具读取源码、修复折扣计算并运行两个测试；宋嘉桐随后在 Agent 会话之外再次运行测试。两次测试均通过，测试文件未修改，源码 SHA-256 从 `48cabc…dd0f` 变为 `195808…92b2`。该结果的观察范围明确标为 `native_agent_only`，不宣称具有 WinFsp 回调覆盖。[结构化结果](../evidence/windows/c-delivery/agent-baseline-20261123-081308/application-truth.json) · [进程登记](../evidence/windows/c-delivery/agent-baseline-20261123-081308/registration.json) · [源码差异](../evidence/windows/c-delivery/agent-baseline-20261123-081308/repair.diff)

## 已实现

- `src/cli/proj62c.py`：会话启动、外部真值、环境记录、证据汇总和 NTFS 基线。
- 无控制面的基线模式继续使用“门控进程 + Job Object”；连接朱思思时直接以 `CREATE_SUSPENDED` 创建真实目标进程，使用 PID + 创建 FILETIME 调用 `register_session`，服务端确认后才恢复主线程，消除先 I/O 后登记的竞态。
- 登记同时保存 PID、Windows 创建 FILETIME、可执行路径、会话、分支、主体、命令、退出码和超时状态。
- `proj62c workspace call`：以 JSON RPC 统一调用朱思思的 `status / history / diff / checkpoint / restore / fork / readset / knowledge_* / verify` 等接口，并可把请求/响应追加到宋嘉桐的外部 JSONL 证据。
- `scripts/c-acceptance.ps1`：串联宋嘉桐单测、确定性修复演示、Git 原生基线、挂载层与版本核心契约、挂载三主体归因和挂载内 Git；可选运行真实 Agent。
- `tests/c_launcher_truth.py` 与 `check_c_launcher_attribution.py`：让宋嘉桐的正式启动器直接在刘松凌的挂载卷上运行两个会话，并以 PID + 创建 FILETIME 对照刘松凌的 schema 3 回调。
- 宋嘉桐的真值文件保存在挂载外，刘松凌的 `callbacks.tsv` 是被测输出，两者分离后再比较。
- `tests/c_b_pipe_integration.py`：独立启动朱思思管道服务，验证真实命令被挂起、登记身份与服务端回执一致、恢复后退出正常，以及宋嘉桐的 `workspace status` 查询可用。

## 一键运行

快速验证宋嘉桐自身，不启动 WinFsp：

```powershell
./scripts/c-acceptance.ps1 -SkipMount
```

在未安装 WinFsp 的电脑上追加真实 Agent 基线：

```powershell
./scripts/c-acceptance.ps1 -SkipMount -WithAgent
```

运行挂载联验，`W:` 必须空闲：

```powershell
./scripts/c-acceptance.ps1 -Drive W:
```

追加一次真实 Codex 修复：

```powershell
./scripts/c-acceptance.ps1 -Drive W: -WithAgent -AgentExecutable C:\path\to\codex.exe
```

没有 WinFsp 时，仍可在原生 NTFS 上验证真实 Agent、受限工具和独立复测，但该结果不包含挂载归因：

```powershell
./scripts/c-acceptance.ps1 -SkipMount -WithAgent
```

每次运行在 `artifacts/c-acceptance-*` 生成结构化 `acceptance.json`。刘松凌的单项挂载证据继续写入 `results/m1-mount-*`。

连接已启动的持久化挂载服务时，宋嘉桐的在线启动与管理查询示例：

```powershell
python -m src.cli.proj62c session run --session agent-1 --actor agent `
  --task repair-1 --tool codex --pipe proj62-main `
  --core-cli .\build\core-mingw\proj62_core.exe -- codex exec "修复并测试"

python -m src.cli.proj62c workspace call `
  --core-cli .\build\core-mingw\proj62_core.exe --pipe proj62-main --op status

python -m src.cli.proj62c workspace call `
  --core-cli .\build\core-mingw\proj62_core.exe --pipe proj62-main `
  --op checkpoint --field name=before-fix --field request_id=cp-before-fix-1
```

## 与刘松凌的正式接线

刘松凌的 schema 3 提供 `opener_pid`、`opener_created_filetime` 和 `opener_executable`。宋嘉桐的登记使用 PID 与创建 FILETIME 联合匹配，避免 PID 复用；Job 通知用于证明工具是登记根进程的后代。句柄继承、系统缓存和内存映射仍按刘松凌文档中的观察边界解释，不能把没有回调的应用读取计为漏报之外的精确事件。

## 与朱思思的正式接线

朱思思已提供 `contracts/workspace_admin.hpp`、SQLite 持久化核心、`proj62_core.exe` 和挂载内 Named Pipe 服务。宋嘉桐的在线启动器严格在服务端登记成功后恢复真实目标进程；管理入口直接转发确定性 JSON RPC，并保留请求与响应作为外部证据。`run_m1_mount.ps1 -CLauncher -PersistentDb <db>` 会自动为挂载创建唯一管道名，把两个受控会话接入朱思思的可信注册表，再由刘松凌的 schema 3 回调与宋嘉桐真值对照。

本机 WinFsp 驱动条件下的完整 挂载层、版本核心与启动器 持久化挂载复跑已经完成，包括真实 Codex、双 Agent 并发、恢复、双分支、ReadSet 和知识失效总评测。后续只需把精选证据随代码提交，并在最终答辩机器上按同一脚本再复跑一次环境确认。
