"use strict";

const $ = selector => document.querySelector(selector);
const esc = value => String(value ?? "").replace(/[&<>"']/g, c => ({
  "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;"
}[c]));
const state = {page: "timeline", snapshot: null, config: null, search: "", busy: false};
const titles = {timeline: "操作时间线", files: "文件与差异", history: "检查点与分支",
  knowledge: "会话与读取依赖", evaluation: "评测记录"};
const operations = {read: "读取", write: "写入", create: "创建", open: "打开", close: "关闭",
  truncate: "截断", resize: "调整大小", rename: "重命名", delete: "删除", restore_file: "恢复文件"};
const freshness = {fresh: ["已记录输入匹配", "good"], stale: ["依赖已变化", "bad"],
  mixed_versions: ["混合版本，需要重测", "warn"], incomplete_coverage: ["覆盖不完整", "warn"]};
let refreshing = false;
let modalAction = null;
let toastTimer;
let fileRevision = null;

function bytes(n = 0) {
  if (n >= 1048576) return (n / 1048576).toFixed(1) + " MiB";
  if (n >= 1024) return (n / 1024).toFixed(1) + " KiB";
  return n + " B";
}
function time(ns) {
  return ns ? new Date(Number(ns) / 1000000).toLocaleTimeString("zh-CN", {hour12: false}) : "—";
}
function tag(label, type = "") {
  return '<span class="tag ' + type + '">' + esc(label) + "</span>";
}
function empty(message) { return '<div class="empty">' + esc(message) + "</div>"; }
function panel(title, detail, body, action = "") {
  return '<div class="panel"><div class="panel-head"><div><h2>' + esc(title) +
    "</h2><p>" + esc(detail) + "</p></div>" + action + "</div>" + body + "</div>";
}
function table(headers, rows) {
  if (!rows.length) return empty("暂无记录");
  return '<div class="table-wrap"><table><thead><tr>' +
    headers.map(h => "<th>" + esc(h) + "</th>").join("") +
    "</tr></thead><tbody>" + rows.join("") + "</tbody></table></div>";
}
function cell(value, className = "") {
  return '<td class="' + className + '">' + esc(value) + "</td>";
}
function action(name, label, attribute = "", value = "", type = "quiet small-button") {
  return '<button class="' + type + '" data-action="' + name + '" ' +
    (attribute ? 'data-' + attribute + '="' + esc(value) + '"' : "") + ">" + esc(label) + "</button>";
}
function data(section, key) { return state.snapshot?.[section]?.[key] || []; }
function errorFor(section) {
  const result = state.snapshot?.[section];
  return result && result.status !== "ok" ? '<div class="section-error">' +
    esc(result.error || result.status) + "</div>" : "";
}
function toast(message) {
  $("#toast").textContent = message;
  $("#toast").hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => { $("#toast").hidden = true; }, 6000);
}
async function getJSON(path, options) {
  const response = await fetch(path, {cache: "no-store", ...options});
  const result = await response.json();
  if (!response.ok) throw new Error(result.error || "HTTP " + response.status);
  return result;
}
async function rpc(op, fields = {}) {
  const result = await getJSON("/api/rpc", {method: "POST",
    headers: {"Content-Type": "application/json", "X-Workspace-Token": state.config.token},
    body: JSON.stringify({op, ...fields})});
  if (result.status !== "ok") throw new Error((result.error || result.control || result.status) +
    "\n" + JSON.stringify(result, null, 2));
  return result;
}
async function refresh(manual = false) {
  if (refreshing || state.busy) return;
  refreshing = true;
  try {
    const snapshot = await getJSON("/api/snapshot");
    if (snapshot.status !== "ok") throw new Error(snapshot.error || snapshot.status);
    state.snapshot = snapshot;
    $("#connection").textContent = "已连接";
    $("#connection").className = "";
    $("#side-dot").className = "dot live";
    $("#side-state").textContent = "持久化服务已连接";
    $("#branch").textContent = snapshot.workspace.branch;
    $("#updated").textContent = "更新于 " + new Date(snapshot.updated_ms).toLocaleTimeString("zh-CN", {hour12: false});
    $("#banner").hidden = !snapshot.workspace.faulted && !snapshot.workspace.maintenance;
    $("#banner").textContent = snapshot.workspace.faulted ? "工作区处于故障保护状态，请检查后端恢复事项。" :
      "工作区处于维护状态。确认管理事务结束后，可在检查点页面恢复访问。";
    const recovery = snapshot.workspace.startup_recovery || {};
    $("#storage-state").textContent = (recovery.actual_journal_mode || "SQLite") + " · 同步级别 " +
      (recovery.actual_synchronous ?? "—") + " · 修订 r" + snapshot.workspace.head_revision;
    const stats = snapshot.workspace.stats || {};
    const sessions = new Set(data("history", "events").map(e => e.actor_session).filter(Boolean));
    const cards = [["已观测会话", sessions.size, "最近记录"], ["自动修订", stats.revision_count || 0, "个版本"],
      ["检查点", stats.checkpoint_count || 0, "个恢复点"],
      ["工作树分配", bytes(stats.live_allocated_bytes), "对象占用 " + bytes(stats.unique_content_bytes)]];
    $("#metrics").innerHTML = cards.map(([label, value, detail]) =>
      '<article class="metric"><div class="metric-label">' + esc(label) +
      '</div><div class="metric-value">' + esc(value) + "<small>" + esc(detail) + "</small></div></article>").join("");
    if (manual || (["timeline", "history"].includes(state.page) &&
        !$("#content").contains(document.activeElement))) render();
  } catch (error) {
    $("#connection").textContent = "连接中断";
    $("#connection").className = "offline";
    $("#side-dot").className = "dot";
    $("#side-state").textContent = "持久化服务不可用";
    $("#banner").hidden = false;
    $("#banner").textContent = "无法获取最新状态。" + error.message + "。页面保留的是上次成功读取的数据。";
    if (!state.snapshot) $("#content").innerHTML = empty("请确认挂载服务与管道名，再点击刷新。");
  } finally { refreshing = false; }
}

function timeline() {
  const rows = data("history", "events").filter(e =>
    [e.path, e.actor_session, e.actor_tool, e.op].join(" ").toLowerCase().includes(state.search.toLowerCase())
  ).map(e => "<tr>" + cell(time(e.utc_time_ns), "mono") +
    "<td>" + (e.actor_session ? tag(e.actor_session) : '<span class="muted">会话未知</span>') + "</td>" +
    cell(e.actor_tool?.split(/[\\/]/).pop() || "—") +
    '<td><span class="event-op ' + esc(e.op) + '"><i></i>' + esc(operations[e.op] || e.op) + "</span></td><td>" +
    action("event", e.path || "工作区", "id", e.event_id, "file-link") + "</td>" +
    cell((e.before_version || "—") + " → " + (e.after_version || "—"), "mono") +
    "<td>" + tag(e.status, e.status === "ok" ? "good" : "warn") + "</td></tr>");
  $("#content").innerHTML = panel("工作区事件", "最近 40 条后端事件 · 点击文件查看完整证据",
    errorFor("history") + table(["时间", "会话", "工具", "操作", "对象", "内容版本", "结果"], rows),
    '<input id="timeline-filter" placeholder="搜索文件、会话或工具" aria-label="筛选事件" value="' + esc(state.search) + '">');
  $("#timeline-filter").oninput = event => {
    const cursor = event.target.selectionStart;
    state.search = event.target.value;
    timeline();
    $("#timeline-filter").focus();
    $("#timeline-filter").setSelectionRange(cursor, cursor);
  };
}
function files() {
  fileRevision = state.snapshot.tree?.revision_id;
  const rows = data("tree", "entries").filter(e => e.path).map(e => "<tr><td>" +
    (e.is_directory ? '<span class="muted">▸ ' + esc(e.path) + "</span>" :
      action("file", e.path, "path", e.path, "file-link")) + "</td>" +
    cell(e.version, "mono") + cell(e.is_directory ? "目录" : bytes(e.size)) +
    cell(e.content_sha256?.slice(0, 12) || "—", "mono") + "</tr>");
  const paging = '<div class="body inline-form"><span class="muted">共 ' +
    (state.snapshot.tree?.total_entries || 0) + " 个条目</span>" +
    action("tree-page", "首页", "offset", 0) +
    ((state.snapshot.tree?.next_offset || 0) < (state.snapshot.tree?.total_entries || 0) ?
      action("tree-page", "下一页", "offset", state.snapshot.tree.next_offset) :
      '<span class="muted">已到末页</span>') + "</div>";
  const diff = '<div class="body"><form id="diff-form" class="inline-form">' +
    '<input name="from" placeholder="起点，如 r1" required aria-label="差异起点">' +
    '<input name="to" value="HEAD" required aria-label="差异终点"><button class="quiet">查看差异</button>' +
    '</form><div id="diff-result"></div></div>';
  $("#content").innerHTML = panel("文件浏览", "当前页最多 80 个条目 · 内容按指定修订读取",
    errorFor("tree") + table(["路径", "版本", "大小", "内容摘要"], rows) + paging) +
    '<div class="split">' + panel("内容预览", "只读 · 最多预览 8 KiB",
      '<div id="file-preview" class="body"><span class="muted">选择文件查看内容</span></div>') +
    panel("版本差异", "使用修订号、检查点名或 HEAD", diff) + "</div>";
  $("#diff-form").onsubmit = async event => {
    event.preventDefault();
    try {
      const result = await rpc("diff", Object.fromEntries(new FormData(event.target)));
      $("#diff-result").innerHTML = result.entries.length ? result.entries.map(e =>
        '<div class="record"><h3>' + esc(e.path) + " " + tag(e.change_type) +
        "</h3><pre>" + esc(e.unified_diff || JSON.stringify(e.changed_ranges)) + "</pre></div>").join("") :
        empty("两个版本之间没有文件差异");
    } catch (error) { $("#diff-result").textContent = error.message; }
  };
}
function history() {
  const checkpoints = data("checkpoints", "checkpoints").map(cp =>
    '<div class="record"><div class="record-top"><h3>' + esc(cp.name) + "</h3>" +
    tag(cp.durable ? "已持久化" : "已记录", cp.durable ? "good" : "") + "</div><p>修订 r" +
    cp.target_revision + " · " + time(cp.utc_time_ns) + '</p><div class="record-actions">' +
    action("restore", "恢复到此处", "target", cp.name) + action("fork", "派生分支", "target", cp.name) + "</div></div>").join("");
  const revisions = data("revisions", "revisions").map(r =>
    '<div class="revision"><h3><span class="mono">r' + r.revision_id + "</span> · " + esc(r.op) +
    "</h3><p>" + esc(r.actor_session || "会话未知") + " · " + time(r.utc_time_ns) +
    "</p><p>" + esc(r.summary) + "</p></div>").join("");
  const branches = data("branches", "branches").map(b =>
    '<div class="branch-card"><strong>' + esc(b.name) + "</strong> " +
    (b.name === state.snapshot.workspace.branch ? tag("当前挂载") : "") + "<p>HEAD · r" + b.head_revision +
    "</p><p>" + (b.parent_branch ? "派生自 " + esc(b.parent_branch) + " · r" + b.fork_revision : "初始分支") + "</p></div>").join("");
  $("#content").innerHTML = '<div class="split">' + panel("检查点", "恢复前先检查活动句柄，再进入维护窗口",
    errorFor("checkpoints") + (checkpoints || empty("还没有检查点，可使用右上角按钮创建"))) +
    panel("自动修订", "最近 40 个修订", errorFor("revisions") +
      '<div class="revision-track">' + revisions + "</div>") + "</div>" +
    panel("分支派生", "派生独立分支，当前挂载继续访问原分支",
      errorFor("branches") + '<div class="branch-list">' + branches + "</div>",
      action("fork", "从 HEAD 派生", "target", "HEAD")) +
    (state.snapshot.workspace.maintenance ? action("resume", "确认事务结束，恢复访问") : "");
}
function knowledge() {
  const rows = data("readset", "readset").map(r => "<tr><td>" + tag(r.session || "未知") + "</td>" +
    cell(r.task_id || "—") + cell(r.path) + cell(r.file_version, "mono") +
    cell(r.offset + " + " + r.length, "mono") + cell(r.observation_level) + "</tr>");
  const records = data("knowledge", "knowledge_list").map(r =>
    '<article class="knowledge"><div class="record-top"><h3>' + esc(r.knowledge_id) + "</h3>" +
    action("knowledge", "检查依赖状态", "id", r.knowledge_id) + "</div><p>" + esc(r.summary || "未填写摘要") +
    "</p><p>会话 " + esc(r.session || "未知") + " · " + esc(r.kind) +
    '</p><div id="knowledge-' + esc(r.knowledge_id) + '"></div></article>').join("");
  $("#content").innerHTML = '<div class="notice">读取记录表示后端观察到的版本与范围。句柄继承、缓存和映射内访问按实际证据边界解释。</div>' +
    panel("读取依赖", "按会话、任务及内容版本记录 · 当前页最多 80 条", errorFor("readset") +
      table(["会话", "任务", "文件", "版本", "范围", "证据级别"], rows)) +
    panel("版本绑定结论", "检查状态可以定位变化的输入文件", errorFor("knowledge") +
      (records || empty("暂无已记录结论")), action("record-knowledge", "记录人工结论"));
}
async function evaluation() {
  $("#content").innerHTML = empty("正在读取归档评测数据…");
  try {
    const record = await getJSON("/api/evidence");
    if (state.page !== "evaluation") return;
    const bench = record.benchmark;
    const mountLabel = record.persistent ? "WinFsp 持久化" : "WinFsp 内存";
    const baseline = bench.summary.baseline.median_total_ns / 1e6;
    const mounted = bench.summary.mount.median_total_ns / 1e6;
    const bar = (name, value, type) => '<div class="bar-row"><span>' + name +
      '</span><div class="bar-track"><div id="' + type + '-bar" class="bar ' + type +
      '"></div></div><strong>' + value.toFixed(2) + " ms</strong></div>";
    const results = record.acceptance.cases;
    $("#content").innerHTML = '<div class="notice">' + esc(record.label) +
      (record.persistent ? " · 当前图表为本机持久化实测；右侧验收是 A 内存后端历史归档。" :
        " · 内存后端历史基准，当前持久化性能应另行测量。") + "</div>" +
      '<div class="split">' + panel("文件往返耗时",
        bench.parameters.file_count + " × " + bytes(bench.parameters.file_bytes) +
        " · 预热一次，各测 " + bench.parameters.repeats + " 次 · 中位数",
        '<div class="body">' + bar("原生 NTFS", baseline, "native") + bar(mountLabel, mounted, "mount") +
        '<p class="muted">日志开启 · 每文件 fsync：' + (bench.parameters.sync_each ? "是" : "否") +
        ' · 合计写入与读取校验耗时。</p></div>') +
      panel("A 独立交付验收", "2026-11-21 · 内存后端归档", '<div class="body"><h1>' +
        results.filter(r => r.exit_code === 0).length + " / " + results.length +
        '</h1><p class="muted">挂载实验通过，另有扩展 C++ 契约</p><details><summary>原始报告</summary><pre>' +
        esc(JSON.stringify(record.acceptance, null, 2)) + "</pre></details></div>") + "</div>" +
      panel("原始计时样本", "单位 ms", table(["组别", "轮次", "写入", "读取校验", "合计"],
        bench.raw.map(r => "<tr>" + cell(r.group === "baseline" ? "NTFS" : mountLabel) + cell(r.run) +
          cell((r.write_ns / 1e6).toFixed(2)) + cell((r.read_verify_ns / 1e6).toFixed(2)) +
          cell((r.total_ns / 1e6).toFixed(2)) + "</tr>")));
    $("#native-bar").style.width = 100 * baseline / Math.max(baseline, mounted) + "%";
    $("#mount-bar").style.width = 100 * mounted / Math.max(baseline, mounted) + "%";
  } catch (error) { $("#content").textContent = error.message; }
}
function render() {
  if (!state.snapshot) return;
  $("#page-title").textContent = titles[state.page];
  if (state.page === "timeline") timeline();
  else if (state.page === "files") files();
  else if (state.page === "history") history();
  else if (state.page === "knowledge") knowledge();
  else if (!$("#native-bar")) evaluation();
}

function showModal(title, fields, handler, label = "确认") {
  modalAction = handler;
  $("#modal-title").textContent = title;
  $("#modal-fields").innerHTML = fields;
  $("#modal-error").textContent = "";
  $("#submit-modal").hidden = !handler;
  $("#submit-modal").textContent = label;
  $("#modal").showModal();
}
function field(name, label, placeholder = "") {
  return "<label>" + esc(label) + '<input name="' + name + '" placeholder="' + esc(placeholder) + '" required></label>';
}
$("#modal-form").onsubmit = async event => {
  event.preventDefault();
  if (!modalAction) return;
  state.busy = true;
  $("#submit-modal").disabled = true;
  try {
    await modalAction(Object.fromEntries(new FormData(event.target)));
    $("#modal").close();
    toast("操作完成");
  } catch (error) { $("#modal-error").textContent = error.message; }
  finally {
    state.busy = false;
    $("#submit-modal").disabled = false;
    refresh(true);
  }
};
$("#close-modal").onclick = $("#cancel-modal").onclick = () => $("#modal").close();
$("#new-checkpoint").onclick = () => {
  const request_id = crypto.randomUUID();
  showModal("创建检查点", field("name", "检查点名称", "例如 before-agent-task"),
    values => rpc("checkpoint", {...values, request_id}), "创建");
};
$("#refresh").onclick = () => refresh(true);
$("#verify").onclick = async () => {
  try {
    const result = await rpc("verify");
    showModal("完整性检查通过", "<p>修订 " + result.revisions_checked + " · 内容对象 " + result.objects_checked +
      "</p><pre>" + esc(JSON.stringify(result, null, 2)) + "</pre>", null);
  } catch (error) { toast(error.message); }
};
document.querySelectorAll(".nav").forEach(button => button.onclick = () => {
  state.page = button.dataset.page;
  document.querySelectorAll(".nav").forEach(nav => nav.classList.toggle("active", nav === button));
  $("#content").innerHTML = "";
  render();
});
$("#content").onclick = async event => {
  const button = event.target.closest("[data-action]");
  if (!button) return;
  const name = button.dataset.action;
  try {
    if (name === "event") {
      const item = data("history", "events").find(e => String(e.event_id) === button.dataset.id);
      showModal("事件证据", "<pre>" + esc(JSON.stringify(item, null, 2)) + "</pre>", null);
    } else if (name === "file") {
      const path = button.dataset.path;
      const result = await rpc("content", {path, target: String(fileRevision)});
      $("#file-preview").innerHTML = "<h3>" + esc(path) + " " + tag(result.version) +
        '</h3><p class="muted">修订 r' + result.revision_id + " · " + esc(result.content_sha256) +
        '</p><pre class="code-preview">' + esc(result.text ?? result.hex ?? "") + "</pre>" +
        (result.truncated ? '<p class="muted">此处为前 8 KiB 预览</p>' : "");
    } else if (name === "tree-page") {
      state.snapshot.tree = await rpc("tree", {target: String(fileRevision),
        offset: Number(button.dataset.offset), limit: 80});
      files();
    } else if (name === "restore") {
      const target = button.dataset.target;
      const request_id = crypto.randomUUID();
      showModal("恢复工作区", "<p>将当前分支恢复到检查点 " + esc(target) +
        "。这会改变工作区中的文件，并追加恢复审计记录。</p>", () => rpc("restore", {target, request_id}), "确认恢复");
    } else if (name === "fork") {
      const source = button.dataset.target;
      const request_id = crypto.randomUUID();
      showModal("派生独立分支", "<p>从 " + esc(source) + " 创建分支。</p>" +
        field("new_branch", "新分支名称"), values => rpc("fork", {...values, source, request_id}), "创建分支");
    } else if (name === "resume") {
      showModal("恢复工作区访问", "<p>请确认此前的管理事务已结束。这将解除维护门控，允许新打开。</p>",
        () => rpc("resume"), "恢复访问");
    } else if (name === "record-knowledge") {
      showModal("记录版本绑定结论", field("knowledge_id", "结论 ID") + field("session", "读取依赖所属会话") +
        field("summary", "人工结论摘要") + "<p>输入覆盖标记为未独立验证，后端按会话读取版本建立依赖。</p>",
      values => rpc("knowledge_record", values), "记录");
    } else if (name === "knowledge") {
      const result = await rpc("knowledge_eval", {knowledge_id: button.dataset.id});
      const [label, type] = freshness[result.state] || [result.state, "warn"];
      document.getElementById("knowledge-" + button.dataset.id).innerHTML = tag(label, type) +
        "<p>" + esc(result.coverage_note || "") + "</p>" + (result.changes || []).map(c =>
          "<p>" + esc(c.path) + " · " + esc(c.reason) + " · " + esc(c.recorded_version) +
          " → " + esc(c.current_version) + "</p>").join("") +
        "<details><summary>完整版本与判定依据</summary><pre>" + esc(JSON.stringify(result, null, 2)) + "</pre></details>";
    }
  } catch (error) { toast(error.message); }
};
async function start() {
  try {
    state.config = await getJSON("/api/config");
    $("#mount-path").textContent = "持久化工作区 · " + state.config.mount;
    $("#pipe-label").textContent = state.config.pipe;
    await refresh(true);
    setInterval(() => { if (state.page !== "evaluation" && !$("#modal").open) refresh(); }, 4000);
  } catch (error) { $("#content").textContent = error.message; }
}
start();
