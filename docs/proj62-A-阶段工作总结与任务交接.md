# proj62 刘松凌阶段工作总结与任务交接

更新日期为 2026 年 11 月 21 日。本文面向项目成员、指导教师和后续复现人员，记录刘松凌已交付的 Windows 工作区适配层、实验结果及现阶段任务。源码交付基线为 77f4f0c，干净检出验收记录提交为 54ca2ad。

**刘松凌的独立交付已通过本机验收。** 扩展 C++ 后端契约和 18 种配置、共 24 次挂载实验全部通过，从干净检出副本再次完整运行也通过。当前使用内存测试后端，朱思思尚未实现持久化核心。后续工作围绕朱思思的版本与恢复事务、宋嘉桐的正式会话启动器，以及第二台 Windows 复现展开。[首次完整验收](../evidence/windows/a-independent-delivery/acceptance.json) · [干净检出验收](../evidence/windows/a-independent-delivery/clean-checkout-acceptance.json)

## 1 项目目标与刘松凌的职责

proj62 要求实现面向智能体的版本化工作区。最终系统需要在真实开发流程中解释主体和工具来源，记录内容变化与读取版本，支持自动历史、检查点、恢复、分支派生、并发访问和故障恢复，并提供量化数据。

刘松凌负责 Windows 文件访问这一侧。用户和 Agent 通过普通文件接口发起请求，刘松凌将请求交给后端，向应用返回字节和状态，并保存文件对象、打开实例、进程来源和内容版本等可复核证据。

| 成员 | 主要责任 | 当前交接关系 |
| --- | --- | --- |
| 刘松凌 | WinFsp 挂载、Windows 文件语义、来源证据、句柄与维护门控、适配层实验 | 提供可替换后端接口、构建入口、日志及复跑脚本 |
| 朱思思 | 内容对象、持久化修订、自动历史、检查点、恢复、派生、ReadSet 与事务完整性 | 在 WorkspaceBackend 上实现真实后端，定义持久化成功边界 |
| 宋嘉桐 | 正式 Agent 会话登记、管理入口、端到端任务、整体归因与评测 | 使用刘松凌的工作区和证据接入 Agent，调用朱思思的管理与查询接口 |

本阶段范围由用户确认为先完成刘松凌的独立交付。当前通过的维护实验验证到了请求准入与释放后的继续访问，实际恢复事务需要朱思思接入。整队最终目标仍包括持久化恢复、ReadSet 与派生知识失效、多分支及第二台机器运行证据。[三人实施计划](proj62-实施计划与三人分工.md) · [刘松凌实施手册](proj62-A-Windows工作区实施手册.md)

## 2 当前系统如何运行

~~~mermaid
flowchart TD
    Apps["用户、PowerShell、Python、Git、Codex"] --> Win["Windows 文件接口"]
    Win --> Fsp["WinFsp 驱动与回调"]
    Fsp --> Mount["A 的挂载适配层"]
    Mount --> Gate["打开实例与维护门控"]
    Mount --> Evidence["挂载外审计日志"]
    Gate --> Contract["WorkspaceBackend 抽象接口"]
    Contract --> Memory["当前内存测试后端"]
    Contract -. 后续接入 .-> Core["B 的持久化版本核心"]
    Truth["应用输出、独立真值、Job 通知"] --> Check["实验比对与验收报告"]
    Evidence --> Check
~~~

挂载程序通常将工作区暴露为 W:，启动前检查该盘符是否空闲。测试日志保存在仓库的 results 目录，避免记录日志本身引起卷内递归访问。挂载内部以稳定文件 ID 区分对象，以打开 ID 区分同一文件的多次打开，旧句柄和当前路径可分别核对。

当前内存后端每个实例绑定 main，最大文件为 16 MiB，总逻辑分配容量为 64 MiB。文件内容、版本和状态保存在挂载进程中，重新启动会重新初始化。文件版本是对象内的递增标识，同一个 v2 必须结合文件 ID、挂载实例理解。[挂载实现](../src/windows-fs/mount.cpp) · [内存后端](../src/windows-fs/memory_workspace.hpp)

## 3 已完成的实现与交付文件

| 文件或目录 | 内容 | 用途 |
| --- | --- | --- |
| contracts/workspace_io.hpp | 原有打开、读取、写入、关闭接口及主体、结果结构 | 保留已有最小读写调用方式 |
| contracts/workspace_backend.hpp | 扩展目录、属性、追加、截断、大小、分配空间、改名、删除及 flush 接口 | 朱思思实现该抽象类后提供给挂载层 |
| src/windows-fs/mount.cpp | WinFsp 回调、请求来源采集、错误映射、日志和维护门控 | 刘松凌的主要 Windows 实现 |
| src/windows-fs/memory_workspace.hpp | 内存文件、打开实例、目录索引、版本、容量核算和锁 | 联调前的可运行后端与契约样例 |
| src/windows-fs/build.ps1 | x64 挂载构建 | 从已安装的 WinFsp SDK 构建 |
| tests/workspace_io_contract.cpp | 基础与扩展接口断言 | 朱思思可对照验证读取版本、追加偏移和返回值 |
| tests/run_m1_mount.ps1 | 单次挂载、选定负载、证据采集、卸载和审计校验 | 单独复跑某种操作或失败样例 |
| tests/run_a_acceptance.ps1 | 完整独立验收入口 | 构建并运行 24 次挂载实验 |
| tests/cross_session_truth.py 等 | 应用侧独立读写记录与会话实验 | 宋嘉桐可复用或用正式启动器替换登记部分 |
| tests/agent_repair_truth.py | 真实 Codex 修复任务及三个 MCP 测试工具 | 复现 Agent 读、改、测 |
| tests/check_agent_pair.py | 两个真实会话的时间重叠、对象及进程证据比对 | 核对两个会话共用工作区的结果 |
| tests/maintenance_truth.py | 活动写句柄与维护准入实验 | 朱思思接入恢复前复跑门控 |
| tests/failure_audit_truth.py | 二进制与中文空格路径、失败写入、EOF、大小变化 | 核对错误与版本发布关系 |
| tests/check_audit_log.py | 日志格式、时间、状态与内容版本链校验 | 独立复算 schema 2 和 schema 3 日志 |
| evidence/windows/ | 已选的应用真值、日志、源码差异、性能样本与验收报告 | 查看结果并追到具体运行 |

## 4 文件语义和审计证据

### 4.1 文件操作

已验证的操作包括普通文件创建、覆盖、追加、读取、空读、EOF、非零长度截断、扩展补零、分配空间核算，以及目录创建、列举、移动和删除。还验证了大小写不敏感查找、中文和带空格路径、二进制文件、目录子树移动、文件替换及旧句柄访问。

后端在同一把数据锁内取得读取字节和版本，并在写入、追加或文件大小变化时返回实际结果、前后版本与后端顺序。追加的实际偏移由后端原子确定。失败写入使用错误状态，实验验证原内容与原版本均保持正确。分配空间调整可以保持内容版本，文件末尾变化发布新版本。[接口契约](../tests/workspace_io_contract.cpp) · [失败与大小变化实验](../tests/failure_audit_truth.py)

### 4.2 日志字段

| 字段组 | 主要字段 | 解释 |
| --- | --- | --- |
| 操作与对象 | op、file_id、open_id、old_path、new_path、replaced_file_id | 路径用于定位操作时的位置，文件与打开实例各有身份 |
| 实际数据与状态 | offset、length、status | 成功读写记录实际范围，错误事件保存相应 NTSTATUS |
| 内容版本 | version、before_version、after_version | 读取前后版本相同，内容修改记录前后版本；失败及无内容返回保留空版本 |
| 两种顺序 | sequence、event_sequence | 前者来自后端状态操作，后者表示日志输出顺序 |
| 时间 | utc_time_ns、elapsed_ns | UTC 记录时间和本次挂载内的单调时间，单位为纳秒，实际精度取决于时钟 |
| 来源证据 | opener_pid、evidence、opener_created_filetime、opener_executable | 在支持的请求上下文中取得打开者进程及其创建时间和路径 |
| 工作区范围 | branch、mount_instance、schema_version | 当前分支 main、本次挂载标识与格式版本 |

读取回调沿用打开上下文中的来源。继承或传递句柄时，实际读取者可能与打开者不同；相关样例已经保留。进程查询权限不足时，创建时间或路径可以为空。正式会话归属还需要宋嘉桐的登记与证据映射。[归因实验与边界](M1-归因实测记录.md)

错误记录目前覆盖到达相应回调的查找、创建、打开、写入、改名、目录删除及大小变化等已记录错误，EOF 单列 read_empty。Windows 共享或安全检查可能提前拒绝请求，缓存和映射内重复访问也可能没有新增回调。归因数据按各用例的应用真值解释。

### 4.3 恢复前维护门控

~~~mermaid
stateDiagram-v2
    [*] --> Running
    Running --> Running: prepare 且有活动句柄，返回 busy
    Running --> Prepared: 无活动句柄且卷级 flush 成功
    Prepared --> Prepared: 新打开被拒绝，重复 prepare 返回 already_prepared
    Prepared --> Running: resume
~~~

prepare 与打开、关闭使用同一门控锁。进入维护状态前要求文件和目录打开上下文全部释放，并调用后端卷级 flush。该策略保守地要求所有句柄释放。维护期间新打开被拒绝，resume 后同一个仍存活的客户端可以重新打开文件。

朱思思可在 prepared 到 resume 之间原子执行管理事务。内存测试后端的 flush 表示请求处理完成，朱思思需要定义真实后端的持久化边界。当前门控作用于单个挂载实例，分支派生和实际状态恢复需要朱思思后续提供对应能力。[门控实验](../tests/maintenance_truth.py) · [后端接口](../contracts/workspace_backend.hpp)

## 5 真实 Agent 接入结果

实验使用独立 Codex CLI 0.170.0 和已有登录。每个项目包含一个折扣计算函数和两个固定测试。初始函数错误地增加折扣，输入 1000 和 15 时得到 1150，测试预期 850。Agent 读取文件后自行生成减法修复，再调用固定测试。控制程序随后独立复测，核对测试文件内容。

已先完成三轮单会话修复，并保存原生访问失败和适配尝试。最终验收进一步让两个独立 Codex 会话同时在同一个 W: 上修复各自的项目文件。两个根进程分别在独立 Job Object 中，文件工具和测试子进程可通过成员通知核对。最终交付运行中，两会话在线时间重叠约 30.6 秒，双方均完成修复和两个测试。

实际访问使用三个自研 MCP 工具。read_sources 读取两个测试文件，replace_totals 接收 Agent 生成的单个算术函数并写入，run_tests 在固定项目目录执行测试。原生非提权沙箱写入 WinFsp 时曾返回 Access denied，成功范围为该工具适配。模型使用 CLI 默认配置，本轮未固定模型标识。

两个真实会话的用例验证共享挂载中的独立项目操作。同一文件上的交错读取和覆写由受控三主体用例另行验证。两组证据分别支持各自场景。[双 Agent 原始结果](../evidence/windows/a-independent-delivery/m1-mount-20261121-133413-e2e05309/application-truth.json) · [此前单会话与失败记录](../evidence/windows/agent-repair)

## 6 最终验收结果

最终独立验收包含 18 种配置，三主体交叉读写、维护门控和失败审计各运行三轮，其余配置各运行一轮，共 24 次挂载实验。扩展 C++ 契约在这些挂载实验之前执行。全部退出码为零，验收结束时 W: 已释放。[用例索引](../evidence/windows/a-independent-delivery/index.json)

| 配置 | 次数 | 核对内容 |
| --- | ---: | --- |
| 双进程版本转换 | 1 | BC、XY、短读 Z 与对应版本 |
| 根目录创建 | 1 | 创建、重复拒绝、大小写查找、追加与覆盖 |
| 根目录命名空间 | 1 | 改名、删除、路径重用、旧句柄与替换 |
| 改名删除并发 | 1 | 24 次受控竞争，返回值与最终状态一致 |
| 删除归因 | 1 | 直接删除、继承句柄删除和取消删除 |
| 目录与 Python | 1 | 子目录、子树移动、列举及单元测试 |
| Git 元数据外置 | 1 | 提交、切换、变基、重置和 fsck |
| Git 元数据内置 | 1 | 同一挂载盘内的完整 Git 工作流 |
| 工具归因 | 1 | 两个 Python 与默认 Git 入口的进程证据 |
| 继承句柄 | 1 | 句柄来源和实际读取者的差异 |
| 内存映射 | 1 | 初次页面读取、重复访问与普通读取对照 |
| 客户端强杀 | 1 | 释放冲突句柄、重新打开和继续写入 |
| 挂载进程强杀重启 | 1 | 盘符释放、重挂载与继续读写 |
| 三主体交叉读写 | 3 | 用户、甲乙会话、Python 和 Git、未登记负例 |
| 维护门控 | 3 | busy、句柄排空、prepared、拒绝新打开和 resume |
| 失败与文件大小 | 3 | 越界错误、EOF、中文空格路径、截断和扩展补零 |
| 性能对照 | 1 | 每组预热一次并测量三轮 |
| 两个真实 Agent | 1 | 会话时间重叠、文件和进程隔离、修复及测试 |

三主体受控实验中，已登记操作的主体和工具正确率为 18/18，漏报为 0/18，未登记负例被错归的比例为 0/3。分母限于这些受控样本。内存映射、继承句柄等覆盖受限样例保留了各自的观察口径。

干净检出验证使用源码提交 77f4f0c，启动时工作树无本地改动，再次完整构建并运行上述 24 次实验，结果全部通过。该验证发生在同一台电脑，第二台 Windows 的实际运行仍是后续任务。[干净检出报告](../evidence/windows/a-independent-delivery/clean-checkout-acceptance.json)

## 7 环境与性能

| 项目 | 本机实测环境 |
| --- | --- |
| 系统 | Windows x64，系统构建 26200 |
| CPU | AMD Ryzen 7 8845H，16 个逻辑处理器 |
| 内存 | 系统报告约 15.29 GiB |
| 编译器 | MSYS2 MinGW-w64 g++ 16.2.0 |
| WinFsp | 2.1.25156.ddca7bd |
| Python | 3.8.3 |
| PowerShell | 7.6.9 |
| Git | 2.45.1.windows.1 |
| Agent | 独立 Codex CLI 0.170.0 |
| 后端 | 进程内存，main 分支 |

最终版本性能对照在同一机器上顺序创建 1000 个 4 KiB 文件，写入后逐个读回校验。NTFS 与挂载组各预热一轮，再交换先后次序各测三轮，挂载日志开启。

| 指标 | 原生 NTFS | WinFsp 内存后端 |
| --- | ---: | ---: |
| 总耗时中位数 | 336.18 ms | 885.82 ms |
| 相对总耗时 | 1.00 | 约 2.63 倍 |

总耗时为创建写入与读取校验时间之和，包含文件打开关闭，实验按脚本定义排除挂载启停和临时目录回收。本组没有逐文件强制持久化，比较范围为该文件往返负载。性能 JSON 保存每轮原始纳秒值及执行顺序。较早的目录查询优化也有同一构建三轮对照，4000 文件负载中耗时从约 21.25 秒降到 3.98 秒；它属于当时的版本与日志配置。[最终性能原始样本](../evidence/windows/a-independent-delivery/m1-mount-20261121-133402-68b7bfd3/application-truth.json) · [早期优化记录](M1-自研挂载原型记录.md)

## 8 构建与复跑

先安装 Windows x64 的 WinFsp 2.1 Developer、MSYS2 MinGW-w64 g++ 和 dlltool、PowerShell 7、Git、Python 3。上述工具应可从终端调用。Agent 验收需要可访问服务且已登录的独立 Codex CLI 0.170.0。当前运行依赖本机 WinFsp 驱动，安装器、SDK 库及 CLI 二进制在本机依赖目录中，源码仓库提供构建和实验入口。

从仓库根目录打开 PowerShell 7。先构建，再按需要运行单项：

~~~powershell
.\src\windows-fs\build.ps1
pwsh -NoProfile -File .\tests\run_m1_mount.ps1 -Drive W: -CrossSession
pwsh -NoProfile -File .\tests\run_m1_mount.ps1 -Drive W: -Maintenance
pwsh -NoProfile -File .\tests\run_m1_mount.ps1 -Drive W: -FailureAudit
~~~

将独立 CLI 路径替换为本机实际路径，再运行双 Agent 或完整验收：

~~~powershell
$agent = 'C:\path\to\standalone\codex.exe'
pwsh -NoProfile -File .\tests\run_m1_mount.ps1 -Drive W: -AgentPair -AgentFixtureTools -AgentExecutable $agent
pwsh -NoProfile -File .\tests\run_a_acceptance.ps1 -Drive W: -AgentExecutable $agent
~~~

完整验收生成 results/a-acceptance-*/acceptance.json。每项记录退出码、耗时和证据目录。常规挂载实验卸载后生成 audit-check.json。查看归档数据时，使用 index.json 找到配置对应目录，再核对应用真值、回调、进程通知及比对结果。源码 Git 对象索引便于跨检出比对，运行时 SHA-256 反映当时文件的实际换行字节。[源码索引](../evidence/windows/a-independent-delivery/source-index.json)

## 9 现阶段任务与交接条件

### 9.1 刘松凌的独立成果状态

| 状态 | 内容 | 交付证据 |
| --- | --- | --- |
| 已完成 | 挂载、文件语义、目录、并发与句柄处理 | 完整验收及各单项真值 |
| 已完成 | 来源证据、进程实例字段、成功与已覆盖错误日志 | schema 3 回调和审计校验 |
| 已完成 | 可替换后端接口与扩展契约 | WorkspaceBackend 与 C++ 测试 |
| 已完成 | 管理事务前的活动句柄门控 | 三轮 maintenance 结果 |
| 已完成 | 工具适配下的真实双 Agent 修复 | Agent JSONL、Job 通知、源码差异与测试输出 |
| 已完成 | 构建、复跑、性能对照和本机干净检出验证 | 一键入口、源码索引与验收报告 |

### 9.2 持久化核心接入后的挂载层验证

| 顺序 | 任务 | 刘松凌要做什么 | 通过条件 |
| ---: | --- | --- | --- |
| 1 | 替换内存后端 | 由 Mount 构造处提供朱思思的 WorkspaceBackend 实例，核对路径与错误映射 | 基础读写、扩展契约和文件语义通过 |
| 2 | 核对正式版本 | 同一读取取得字节、版本与后端顺序，写入核对实际长度和前后版本 | 应用读到的字节与朱思思查询的对应版本一致 |
| 3 | 明确 flush | 将文件级和卷级刷新接到朱思思的持久化入口 | 朱思思明确成功回执的数据保证，双方实验一致 |
| 4 | 恢复事务联调 | 在 prepare 成功后调用朱思思的原子检查点或恢复，完成后 resume | 活动句柄稳定返回 busy，释放后可恢复，仍存活客户端重新打开读到目标内容 |
| 5 | 故障与派生 | 参与强杀事务服务、重新挂载和分支实例验证 | 已承诺数据可恢复，后续读写正常，派生空间互不覆盖 |

朱思思实现路径使用无前导反斜杠的 UTF-16 相对路径，根目录为空字符串。原有 UTF-8 open 入口保持兼容。flush(0) 表示卷级刷新，flush(open_id) 表示文件级刷新。创建、打开和写入接收 Actor，后端可通过打开 ID 保存身份关联。完整参数以头文件为准。[挂载层与版本核心后端接口](../contracts/workspace_backend.hpp)

### 9.3 宋嘉桐与第二台机器的任务

| 任务 | 刘松凌提供 | 需要形成的结果 |
| --- | --- | --- |
| 正式会话登记 | PID、创建时间、可执行路径、句柄来源及样例 | 宋嘉桐用正式会话身份接替受控登记，核对工具归属 |
| 真实任务与总评测 | 单会话和双会话任务、失败样例、Git 与 Python 流程 | 宋嘉桐使用正式入口完成任务并输出独立统计分母 |
| 第二台 Windows 复现 | 工具版本、构建脚本、一键验收和覆盖说明 | 项目成员从同一提交构建，提供原始验收报告及环境 |
| ReadSet 与派生知识 | 文件版本及读取范围证据、缓存和映射边界 | 朱思思与宋嘉桐形成版本绑定输入清单与过期判断 |

### 9.4 已知限制与后续优先级

优先进行第二台 Windows 复现及朱思思的接口确认，随后完成持久化后端替换、flush 保证、恢复事务与故障联调。宋嘉桐的正式启动器可以与朱思思的开发并行推进。

当前边界包括内存状态随进程退出而重新初始化、单挂载绑定 main、正式会话身份依赖外部登记、内存映射内重复读取缺少逐次回调，以及原生 Codex 沙箱写入受限。跨重启的持久化审计、历史取回、分支派生及知识失效需要后续整队联验。这些条件应随各自的真实运行结果更新。

## 10 原始证据与复用范围

本轮主数据目录为 evidence/windows/a-independent-delivery，包含完整验收报告、用例索引、环境、源码对象索引、各项应用真值、已选原始日志、Agent 输出和源码差异。性能数据以每轮原始样本保存，完整性能回调可按同一入口重新生成。完整本机运行目录保存在 results 下。

WinFsp 驱动与 SDK、Git、Python、MSYS2 编译工具和独立 Codex 为第三方依赖。独立 Codex 包标注 Apache-2.0，WinFsp 按官方分发许可证使用。刘松凌的增量包含挂载适配、内存测试后端、抽象接口、日志与证据比对、维护门控及实验脚本。依赖版本和部分二进制校验保存在环境数据中。[环境记录](../evidence/windows/a-independent-delivery/environment.json) · [Agent 包与校验记录](../evidence/windows/agent-repair/environment.json)

工作区日志包含测试文件路径、进程身份、操作范围和版本，Agent 实验记录还包含合成测试源码与工具返回。采集和归档范围为本项目的受控实验。后续接入真实仓库时，应结合使用者授权确定采集范围、排除目录和清理策略。
