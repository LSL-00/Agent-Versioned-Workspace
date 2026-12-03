# 持久化可视化控制台验收

日期：2026-11-25。基于本机 Windows + 实际 WinFsp 挂载 + SQLite 持久化核心运行。

| 验证 | 结果 | 原始记录 |
| --- | --- | --- |
| HTTP 到真实挂载的端到端实验 | 8 组通过 | dashboard-truth.json |
| 挂载层与版本核心原有持久化回归，含强制终止、双分支、审计与恢复 | 5 组通过 | ab-regression.json |
| 核心单元及契约 | 8/8 suites 通过 | 本次终端执行 core_unit_tests.exe |
| 宋嘉桐启动器单元测试 | 3 项通过 | 本次 unittest discover 执行 |
| 确定性三会话展示 | 恢复后内容核对通过，结论 stale，verify 通过 | demo-result.json |
| 持久化性能对照 | 各预热 1 次，各采样 3 次 | persistent-benchmark.json |

浏览器验证：实际创建 ui-start 检查点；查看恢复后 calc.py 的加法实现；读取依赖显示两个注册脚本会话的 v2/v4；结论判定显示 content_changed、v4→v5；性能页展示本次持久化样本，并与历史内存后端验收分开标注；浏览器错误日志为空。桌面 1440×960 断点无水平溢出，小窗口切换为顶部横向导航。

演示会话由脚本驱动，不作为真实 AI Agent 验收。性能只覆盖同内容、热缓存、顺序小文件、每文件 fsync 的负载；包含日志与面板轮询开销。恢复保证、文件兼容范围及安全边界沿用底层模块，详见 docs/proj62-持久化可视化控制台.md。

environment.json 记录机器、参数、基线提交和计算方法。源码处于 integration/persistent-dashboard 工作分支，证据生成时含未提交改动。没有将 runtime 数据库、密钥或 Agent 登录数据纳入归档。
