# 开源协议、第三方组件与 AI 辅助工具声明

本项目为 **2026 全国大学生计算机系统能力大赛 · 操作系统设计赛（华北区域赛 · 功能挑战赛道 `proj62`）** 参赛作品（北京交通大学 ZHXZ 队：刘松凌、朱思思、宋嘉桐）。

## 1. 本项目开源协议

- **源代码与构建/测试脚本**（`src/`、`contracts/`、`scripts/`、`tests/`、`fixtures/`）：遵循 **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)**，详见根目录 [`LICENSE`](LICENSE)。该协议与所适配的用户态文件系统框架 WinFsp 2.1 的 GPLv3 主协议直接兼容。
- **技术文档、汇报幻灯片与解说演示视频**（`README.md`、`docs/`、`release/` 等）：遵循 **Creative Commons Attribution-ShareAlike 4.0 International (`CC-BY-SA 4.0`)**。

## 2. 第三方组件、开源复用与本队增量说明

| 组件 / 参考工作 | 版本 / 来源 | 许可证 | 在本项目中的使用方式与修改情况 | 本队原创增量贡献 |
| --- | --- | --- | --- | --- |
| **SQLite Amalgamation** (`sqlite3.c`, `sqlite3.h`) | `3.54.1` (`3540100`) · [sqlite.org](https://www.sqlite.org/2026/sqlite-amalgamation-3540100.zip) | Public Domain | 原样内置于 [`third_party/sqlite/`](third_party/sqlite/THIRD_PARTY_NOTICE.md)（未修改上游源码，校验和见 NOTICE），在 `src/core/` 中静态链接作为事务存储引擎。 | 团队自研 17 张表的版本化工作区数据模型、SHA-256 内容去重对象表、64 步快照重建与校验、Win32/POSIX 分支单写者锁、`ReadSet` 区间并集与知识失效判定、Named Pipe 控制面及强杀恢复事务。 |
| **WinFsp**（Driver / DLL / SDK） | `2025 v2.1` (`2.1.25156`, `ddca7bd`) · [github.com/winfsp/winfsp](https://github.com/winfsp/winfsp) | GPLv3（附条件 FLOSS 例外） | 仅由评审/运行环境通过上游官方安装程序提供驱动、动态库和开发头文件；仓库仅保存本队编写的适配层及导入库构建脚本，未复制或修改 WinFsp 内核/驱动源码。 | 团队自研 [`src/windows-fs/mount.cpp`](src/windows-fs/mount.cpp) 中的文件/目录语义回调、schema 3 打开者进程（PID + 创建 FILETIME + 可执行路径）审计采集、错误与空读审计、活动句柄维护门控，以及与 `SqliteWorkspace` 和控制台的持久化集成。 |
| **MinGW-w64 GCC / MSVC / PowerShell / CPython / Git for Windows** | 外部编译与运行工具链 | 各自上游开源/商业许可 | 仅作为本地构建、运行、基线对比与兼容性测试工具链，不随源码包分发编译产物或编译器运行时 DLL。 | 团队自研自动化构建、验收、故障注入、跨会话真值对比及浏览器持久化控制台（[`src/cli/`](src/cli/)、[`src/dashboard/`](src/dashboard/)、[`scripts/`](scripts/)、[`tests/`](tests/)）。 |
| **OpenAI Codex CLI** | `0.170.0` (`@openai/codex@0.170.0-win32-x64`) / `0.171.0-alpha.13.2` · [github.com/openai/codex](https://github.com/openai/codex) | Apache-2.0（CLI 客户端） | 外部真实编码智能体测试对象，仅由本机或复现环境独立安装登录，未将任何账号凭据或二进制打包进仓库。 | 团队自研挂起创建进程与先行 `register_session` 启动器、受控 MCP 夹具工具、多主体归因校验及基于 `ReadSet` 的端到端连续修复验收。 |
| **AgentFS / SWE-agent**（仅设计调研参考） | [tursodatabase/agentfs](https://github.com/tursodatabase/agentfs) · [arXiv:2405.15793](https://arxiv.org/abs/2405.15793) | 各自上游许可 | 仅用于赛题调研阶段对比面向智能体文件存储与工具接口设计理念，未复用其源码。 | 针对 Windows 原生工作区实现进程级操作归因、独立自动版本树、可审计恢复门控与依赖版本失效判定。 |

> **WinFsp 版权声明（按 WinFsp v2.1 协议要求保留）：**
> WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos. <https://github.com/winfsp/winfsp>

## 3. AI 辅助工具使用声明（依据《技术方案》1.6 节与《章程》第八条）

本队在遵守大赛学术诚信与 AI 使用规范的前提下，于工程中明确区分以下两类使用场景：

1. **作为赛题被测工作负载（Target Agent）**：
   - 使用工具：**OpenAI Codex CLI**（实测版本 `0.170.0` 与 `0.171.0-alpha.13` / `0.171.0-alpha.13.2`，模型采用 CLI 默认配置）。
   - 用途与记录：作为赛题要求的真实编码智能体，在 WinFsp 挂载工作区中执行代码故障诊断、MCP 工具调用、文件改写与测试子进程执行；完整交互输出、命令参数、源码 diff 与审计回调已归档于 [`evidence/windows/`](evidence/windows/)（如 [`c-registered-repair-20261129/`](evidence/windows/c-registered-repair-20261129/)、[`agent-repair/`](evidence/windows/agent-repair/)）。

   - 补充验收使用 Aider 0.86.2 与本机 Ollama 提供的 Qwen2.5 1.5B Q4_K_M（模型标识 65ec06548149）。Aider 和该模型采用 Apache-2.0 许可，由复现环境另行安装。团队适配实际执行进程登记、WinFsp 网络卷访问及独立复测。[复现与证据说明](docs/第二种智能体Aider接入与验收.md)

2. **作为开发辅助工具（Development Assistant）**：
   - 使用工具：**OpenAI Codex CLI**（开发期用于辅助原型代码片段起草、编译报错与兼容性边界排查、测试脚本及文档结构梳理）。
   - 原创性与质量控制：系统总体架构（三层解耦与三条联调契约）、WinFsp 内核回调与恢复门控语义、SQLite 17 表事务模型与强杀故障边界、`ReadSet`/知识失效判定逻辑、独立真值验证方法及全套 Windows 原生实测均由三位队员自主设计与决策；所有辅助生成的内容均经过队员人工审查、逐行核对与修正，并在 Windows 11 原生环境中通过编译零告警（`/W4 /WX`、`-Wall -Wextra -Werror`）及全套自动化验收，团队对提交作品的正确性、完整性与原创性负全部责任。
