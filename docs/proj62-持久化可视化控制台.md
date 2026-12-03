# Windows 持久化工作区可视化控制台

2026-11-25。控制台接到刘松凌的 WinFsp 挂载、朱思思的 SQLite 版本核心及宋嘉桐的 Named Pipe 客户端。所有页面操作均通过正在运行的挂载进程执行；浏览器不直接读写 SQLite。

## 启动

从仓库根目录使用 PowerShell。需要 Windows、WinFsp 的 Core 和 Developer 组件、可用的 MinGW 工具链、Python 3.10 或更新版本。无需安装前端包。

首次编译：

~~~powershell
.\src\core\build.ps1 -Toolchain MinGW
.\src\windows-fs\build.ps1
~~~

启动（W: 必须空闲）：

~~~powershell
.\scripts\start-dashboard.ps1
~~~

如果默认 Python 不合适，可以指定：

~~~powershell
.\scripts\start-dashboard.ps1 -Python 'C:\Users\慕语请\AppData\Local\Programs\Python\Python310\python.exe'
~~~

浏览器打开 http://127.0.0.1:8765 。实际开发文件放在 W:。默认数据库位于 results/live-workspace/workspace.db；退出后重新执行同一启动命令会加载原来的文件和历史。Ctrl+宋嘉桐停止服务并卸载，数据库保留。可用 -Directory、-Drive、-Port、-Branch 指定存储位置、盘符、端口和已有分支。新派生的分支需用独立盘符挂载，页面不会自动切换当前挂载。

连接已经运行的持久化挂载，可直接运行：

~~~powershell
python -B -m src.dashboard.server --core-cli build/core-mingw/proj62_core.exe --pipe <实际管道名> --mount W:\ --port 8765
~~~

此模式只拥有 Web 服务，退出不会卸载已有挂载。

## 五个页面

| 页面 | 实际数据和操作 |
| --- | --- |
| 操作时间线 | 最近 40 条当前分支事件；搜索会话、工具、文件；展开完整主体、PID、版本及证据 |
| 文件与差异 | 指定修订的文件树分页；前 8 KiB 内容预览；修订或检查点之间的文本差异 |
| 检查点与分支 | 创建持久化检查点；确认后恢复；派生独立分支；查看自动修订 |
| 会话与读取依赖 | 当前分支 ReadSet；保存人工摘要；检查结论为输入匹配、过期、混合版本或覆盖不完整 |
| 评测记录 | 本机持久化基准的三次原始样本；另列刘松凌内存后端历史 24 项验收，分开标注来源 |

页面定时查询状态。文件预览、差异和知识判定保留到手动刷新或切换页面，避免阅读过程中内容被刷新覆盖。自动查询中的各区块独立报告失败。时间线中的“已观测会话”只统计最近记录，不能解释为当前存活进程数。

## 现场演示

保持控制台运行，另开终端：

~~~powershell
python -B -m src.dashboard.demo
~~~

该命令使用宋嘉桐启动器注册一个用户会话和两个 agent 类会话，实际创建独立 demo 目录：正确代码→检查点→脚本改坏→脚本测试失败→记录结论→恢复→结论过期→派生分支→完整性校验。它是确定性脚本演示，不能作为真实 AI Agent 验收的替代证据。每次名称独立，结果写入 results/dashboard-demo-*。

真实 Agent 仍通过宋嘉桐的 session run 接入，管道名在页面侧栏可见。命令形式：

~~~powershell
python -m src.cli.proj62c session run --session real-agent-a --actor agent --branch main --task repair --tool codex --pipe <实际管道名> --core-cli build/core-mingw/proj62_core.exe --events results/real-agent.jsonl --cwd W:\ -- codex
~~~

需预先完成所用 Agent 自身的安装和登录。未通过启动器登记的编辑器也可以访问挂载，主体证据不足时显示未知，不推测其身份。

## 恢复与可信边界

恢复按钮需要用户确认；服务按 status→prepare→restore→resume 执行。活动句柄导致 busy 时不恢复，关闭占用进程后重试。恢复追加审计记录，不擦除既有历史。管理请求携带 request_id；网络或进程异常后的结果不确定时，应先查看历史和当前内容。

树和内容读取固定修订，历史、统计等区块是连续查询，因此整个页面不承诺全局原子快照。读取版本和 SHA 以后台记录为准。人工结论始终标为覆盖未独立验证；即使文件未变，也不自动宣称完整测试通过。

HTTP 只监听 127.0.0.1，检查 Host、Origin 和跨站请求，写操作需要临时 token。没有任意 shell 执行接口。页面不负责认证本机恶意进程，也不应通过端口转发公开。存储范围是被管理挂载的工作区；演示目录和数据库位于 results，受 Git 忽略。停止挂载后可按实验留存策略归档或清理。含密钥的文件不应放入演示工作区。

当前窗口：文件树每页 80 条、事件最近 40 条、读取依赖最多 80 条、结论最多 20 条、修订最近 40 条。内容最多预览 8 KiB；UTF-8 截断或二进制内容可显示十六进制。极大差异、超多分支/检查点仍受现有 Named Pipe 64 KiB 帧限制，页面会报告失败，不把缺失数据解释为空。历史全量导出继续使用 CLI。

## 验证与交付

~~~powershell
python -B tests/dashboard_truth.py
python -B -m unittest discover -s tests -p test_cli.py
.\build\core-mingw\core_unit_tests.exe
~~~

dashboard_truth.py 在真实 W: 持久化挂载上验证 HTTP 边界、检查点/差异/恢复、busy、派生、大内容/分页、注册会话读取依赖和知识过期、快照/归档/完整性及卸载重挂载。测试独占 W:，先关闭控制台。原始结果在 results/dashboard-*/dashboard-truth.json，验收摘要归档于 evidence/windows/dashboard-20261125。

实现位置：src/dashboard/server.py 是 HTTP/RPC 适配；launch.py 管理挂载生命周期；static 是界面；demo.py 是脚本演示；scripts/start-dashboard.ps1 是入口。朱思思的 rpc_dispatch.hpp 增加列表查询、可选分页和有界内容预览，旧调用不指定分页/预览时保留原行为。宋嘉桐的工作目录改用词法绝对路径，避免 Windows 在挂载盘根目录解析最终路径失败；实际可访问性仍由进程启动验证。

此交付完成了持久化可视化管理闭环。正式比赛仍应单独保留真实 Agent、Git 共存、归因 ground truth、故障注入及持久化性能与扩展性评测材料；控制台不替代这些实验。

## 本机持久化性能样本

2026-11-25 实测，1,000 个 4 KiB 文件，每个文件显式 fsync；两组各预热一次并重复三次，交替运行顺序。原生 NTFS 中位数 767.97 ms，WinFsp + SQLite 持久化中位数 4,894.80 ms，约 6.37 倍。该耗时包含写入和读取校验，不包含临时目录清理时间。控制台轮询开启，挂载日志开启。

该结果体现同步持久化和版本记录成本。文件内容相同，可以被后端去重；缓存是热缓存，数据仅说明这一顺序小文件负载。不能外推到大型项目、随机 I/O 或吞吐极限。原始样本、环境和计算方法见 evidence/windows/dashboard-20261125/persistent-benchmark.json 与 environment.json。

复跑命令（保持控制台运行）：

~~~powershell
python -B tests/workspace_benchmark.py --baseline results --mount W:\ --files 1000 --size 4096 --repeats 3 --sync --mount-logging on --output results/persistent-benchmark.json
~~~

演示脚本会恢复整个当前分支，应在专门的演示数据库中运行，并在演示期间停止其他写入进程。
