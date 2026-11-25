# 联调契约冻结清单

第一轮联调前，A/B/C 必须共同确认以下内容；字段名一旦用于证据文件，不在同一 schema 版本内改义。

## C → A：会话登记

- `session_id`：一次独立会话的稳定标识，不复用。
- `branch_id`：会话访问的工作区分支。
- `root_pid` + `root_process_start_ns`：共同标识进程实例，不能只用 PID。
- `actor`：`user` 或 `agent`。
- 成功登记后 C 才释放门控；A 返回可审计的登记结果。
- 子进程逃逸、PID 复用和未知外来进程的显示方式由 A 明确。

## C ↔ B：管理与查询

- 每个有副作用的请求必须有 `request_id`，相同 ID 重试不得重复执行。
- 响应至少包含 `status`、`revision`、`sequence`、`error.code` 和 `error.message`。
- `not_found`、`busy`、`conflict`、`invalid_request` 和内部错误必须可区分。
- history/readset/knowledge 返回结构化 JSON；人类可读文本只由 C 的 CLI 渲染。

## 真值隔离

C 的 `truth.jsonl` 位于被测挂载之外。A/B 的系统日志不得作为预期值来源。匹配键至少包含用例编号、操作、文件身份或路径、范围、结果和同步屏障编号。
