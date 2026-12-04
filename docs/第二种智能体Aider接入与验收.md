# Aider 本地模型连续验收

2026 年 12 月 4 日，Aider 0.86.2 通过直接文件访问完成 WinFsp 持久化工作区中的修复任务。模型通过本机 Ollama 提供，名称为 qwen2.5:1.5b，模型标识为 65ec06548149，量化为 Q4_K_M。Aider 与该模型均采用 Apache-2.0 许可。模型推理访问 127.0.0.1:11434。模型权重和 Python 环境由运行设备另行准备。

## 运行方式

先按提交版说明安装 WinFsp Developer、MinGW、PowerShell 7，编译挂载程序与核心。另需安装 uv 和 Ollama。

~~~powershell
uv venv --python 3.12 results/aider-env
uv pip install --python results/aider-env/Scripts/python.exe aider-chat==0.86.2
ollama pull qwen2.5:1.5b
$install = Get-ItemPropertyValue 'HKLM:\SOFTWARE\WOW6432Node\WinFsp','HKLM:\SOFTWARE\WinFsp' -Name InstallDir -ErrorAction SilentlyContinue | Select-Object -First 1
$compilerBin = Split-Path (Get-Command g++).Source
$env:Path = (Join-Path $install 'bin') + ';' + $compilerBin + ';' + $env:Path
$env:OLLAMA_API_BASE = 'http://127.0.0.1:11434'
$env:NO_PROXY = '127.0.0.1,localhost'
$env:PYTHONIOENCODING = 'utf-8'
.\results\aider-env\Scripts\python.exe -B tests/c_registered_repair_truth.py --aider-model ollama_chat/qwen2.5:1.5b --timeout 240
~~~

Ollama 服务需要处于运行状态。NO_PROXY 使本机推理请求绕过系统代理。模型结果存在波动，脚本在修改后独立执行测试并核对输入文件和持久化状态。测试文件保持与验收基线一致。Aider 模式使用模型生成并应用补丁。

## 结果

修复前退出码为 1，修复后的独立复测退出码为 0。回调能对应到源码初始读取、Agent 写入和测试进程读回。ReadSet 包含原始源码与修复后源码的 SHA-256。知识状态从 mixed_versions 在恢复后变为 stale，重挂载后仍为 stale。最终检查确认 missing_objects、corrupt_objects、broken_references 均为 0。原有离线修复链路和六步集成回归也通过。

该实验使用与 Codex 验收相同的两个单元测试，证明的是这项受控任务中的兼容与过程记录。Aider 生成了浮点运算形式的补丁，两个既定测试均通过。本实验没有评估复杂仓库修复能力、货币计算类型约束或普遍归因准确率。

## 接入中发现的问题

普通盘符挂载由 DefineDosDevice 创建。Aider 的 Path.resolve 调用 GetFinalPathNameByHandle，首次在此处得到 WinError 1005。挂载程序新增可选 --network-prefix 参数，使用 WinFsp 网络卷设备与本机 UNC 前缀。该参数在本次验收中启用，路径规范化由实际 Windows 接口完成。默认盘符挂载继续走原有入口。

Python 虚拟环境的启动程序可能再启动实际 Python 进程。适配器在实际运行 Aider 的进程中调用 register_session，测试子进程也在执行测试前登记。此处的登记属于显式适配，记录中保留根进程、实际进程和测试进程的创建时间与 PID。

首次本机模型请求还受到系统代理影响，添加本机 NO_PROXY 后恢复。失败尝试保存在本机独立运行目录中，最终 PASS 对应 summary.json 中的任务标识。

## 第三方来源

- Aider 官方源码与许可证 https://github.com/Aider-AI/aider
- Aider 单次任务选项 https://aider.chat/docs/config/options.html
- 本地模型信息与许可证 https://ollama.com/library/qwen2.5:1.5b
- WinFsp 路径规范化接口说明 https://github.com/winfsp/winfsp/issues/410
