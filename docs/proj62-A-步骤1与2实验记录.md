# 刘松凌步骤 1 与 2 实验记录

## 步骤 1　Windows 文件操作基线

在本机用 `Get-Volume -DriveLetter C` 确认 C 盘为 NTFS，并针对临时目录运行以下实验。

~~~powershell
.\tests\windows_file_smoke.ps1 -Root $env:TEMP
~~~

结果为 `PASS: write ABCD; read BC at offset 1; rename; delete.` 脚本只创建和清理独立测试目录。

WinFsp 驱动安装命令被执行环境的策略拒绝，且当前进程无管理员权限。MEMFS 挂载、卸载、再挂载和官方原生样例构建待验证。已存在的编译器为 MSYS2 g++ 16.2.0。

安装 WinFsp 的 Developer 组件后，在普通终端运行官方样例。换一个普通终端，将下列最后一行的 W 盘替换成系统分配的实际盘符。按 Ctrl+宋嘉桐停止样例，确认盘符释放，再启动并复跑。[WinFsp 官方安装和样例](https://winfsp.dev/rel/)

~~~powershell
# 终端一
$bin = Join-Path ${env:ProgramFiles(x86)} 'WinFsp\bin'
& (Join-Path $bin 'memfs-x64.exe') -u '\memfs64\proj62-a' -m '*'

# 终端二
.\tests\windows_file_smoke.ps1 -Root 'W:\'
~~~

## 步骤 2　刘松凌与朱思思的最小读写契约

接口草案位于 `contracts/workspace_io.hpp`，用于交换同进程请求。打开既有文件时传工作区分支、相对路径、写入权限和主体证据。成功后返回稳定文件 ID 和本次打开 ID。后续沿打开 ID 访问。

- 读取一次返回实际字节、同次读取对应的版本和事件序号。长度取响应字节数组的大小。
- 写入返回实际字节数、前后版本和顺序号。测试使用等长覆盖。
- 版本字符串是不透明标识。失败以状态为准。失败结果若有独立审计事件，可按正式实现填入事件序号。
- 主体证据区分请求进程、打开进程及未知。进程创建时间使用 Windows FILETIME 值。实验的两个会话是固定输入。
- 此为双方联调用的接口草案，兼容性和缓存行为留给挂载实验确定。

~~~powershell
$exe = Join-Path $env:TEMP 'proj62-workspace-io-contract.exe'
g++ -std=c++20 -Wall -Wextra -Werror tests/workspace_io_contract.cpp -o $exe
if ($LASTEXITCODE -ne 0) { throw 'Contract test build failed.' }
& $exe
~~~

实测通过。同个文件获得两个独立打开 ID，偏移读取依次返回 `BC@v1` 与 `XY@v2`，事件序号严格递增，只读句柄写入被拒，关闭后的句柄失效。测试使用内存实现，朱思思可接入同一组断言验证其实际核心。
