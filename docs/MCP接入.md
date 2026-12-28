# Pecia MCP 接入（For users & AI agents）

Pecia 支持把自身作为 MCP 服务器，让外部 AI 客户端（Qoder、Claude Desktop、
WorkBuddy 等）直接驱动编辑器：读文档、改文本、跑内置 Lua 脚本（含 PCRE2 正则库
`rex.*`）与查大纲。窗口照常可用——AI 改的就是你眼前这份文档。MCP 不提供设置读取工具。

## 1. 配置

在客户端的 MCP 配置里添加（路径换成你的 Pecia 安装目录）：

```json
{
  "mcpServers": {
    "pecia": {
      "command": "<安装目录>\\Pecia.exe",
      "args": ["--mcp-stdio"]
    }
  }
}
```

- Qoder：个人设置 → MCP 服务，或项目 `.qoder/config/mcp.json`。
- Claude Desktop：`claude_desktop_config.json` 的 `mcpServers` 段。
- 只有 stdio 一种传输；协议版本支持 2025-03-26 / 2025-06-18 / 2025-11-25。

## 2. 行为边界（先读这段，能省掉 90% 的疑问）

- **拉起即开窗**：客户端会启动一个带窗口的 Pecia 实例。若你已手动开着 Pecia，
  会同时存在两个窗口（各自编辑会话独立，共用同一个 settings.ini；设置写入有跨进程合并与锁，
  但这不代表可以无限制地同时编辑同一文件或同一份 AI 会话）。MCP 用哪个就只开哪个。
- **编辑锁优先**：「仅预览」模式或只读文件下，改动当前正文的四个操作
  （`doc.apply_edit` / `doc.replace_all` / `lua.run` / `script.run`）会返回 `perm_denied`；
  `doc.save` 只在文件只读时拒绝，仅预览锁下仍可保存原文。这不是故障，是保护。切回编辑模式即可。
  注意「仅预览」**只锁正文编辑，不等于整个 MCP 只读**：`doc.open` / `doc.new` /
  `tab.switch` / `console.set` / `script.save` / `ai.send` 等不直接改写当前正文
  的操作仍可用；它们各自校验路径、未保存改动与 IO 错误。**没有打开任何文档时**
  写入类工具返回 `not_found`（无文档可保护，原因不该被说成锁）。
- **写入只作用于当前标签页**；跨标签批量操作请逐个 `tab.switch`。
- **断开不断窗**：客户端退出后 Pecia 窗口继续正常使用。
- **选区要自己给**：内置脚本大多只处理选区，而 agent 没有鼠标——`lua.run` /
  `script.run` 接受 `sel_start` / `sel_end`（文档内字节偏移）显式圈定选区，
  `input` 与 `editor:get_selection()` 就会是那段文字。
- **工具调用串行执行**：stdio 读取与派发解耦，当前调用未结束时，后续请求进入
  最多 256 条的有界队列；队列满时真实请求返回 `-32000 server busy`，该请求不会
  执行，通知与客户端响应则静默丢弃。这些帧同样占用队列名额，客户端不能无限发送。
  任何模态框（脚本参数弹窗、`win:input` 等）开着的时候，后续调用仍只能排队，
  不能注入 UI 线程——这也是 MCP 侧运行脚本默认 headless 的第二个理由。
  客户端不得复用仍在途的请求 ID；若重发的重复请求因队列满被拒，先前请求的取消
  登记仍保留。
- **运行脚本默认 headless**：`lua.run` / `script.run` 触发时，`win:message` /
  `win:question` / `win:input` / `win:select` **不弹窗**，而是把提示写进返回的
  `output`（question 用你预设的 `answer`，input/select 回 `nil`）。这是刻意的：
  脚本同步跑在 UI 线程上，一个模态框就会把宿主和客户端一起卡死。
- **死循环有预算**：`timeout_ms`（默认 3000，上限 5000）折算成 Lua 指令数**和**一道墙钟
  截止时间，超限由 `lua_sethook` 掐断并回 `timeout` 类错误，文档不受影响。指令预算由
  这道截止时间统一推导，所以脚本栏与 MCP 侧拿到的是同一份额度。
- Lua 环境**非沙箱**（与脚本栏同一口径）：脚本可访问文件与系统，请只接入你信任的
  模型与提示词。`script.save` 会把当前 Lua 草稿（`console.get/set` 读写的那份）保存为
  运行时脚本根目录 `<安装目录>/script/<group>/<name>.lua`（开发运行即 `build/script/...`，不是源码 `main/src/script/...`），随后出现在脚本栏；`group` 必须是不含路径
  分隔符的一级子目录名（目标目录须实际存在且可写），`name` 不能带路径，默认不覆盖已有文件。它**不能写任意路径**，也不等于
  `console.set` 会直接落盘为正式脚本。

## 3. 工具一览

| 组 | 工具 | 说明 |
|---|---|---|
| 读 | `doc.get_text` `doc.info` `doc.api` `outline.list` `find.all` `script.list` `tab.list` `doc.reveal` | 文本/状态/文档/大纲/检索 |
| 写 | `doc.apply_edit` `doc.replace_all` `doc.save` `doc.open` `doc.new` `tab.switch` | 锚点定位=唯一命中才动；普通工具级 `isError` 表示未完成，`-32603`/超时例外见下 |
| 执行 | `lua.validate` `lua.run` `script.run` | 先验后跑；普通脚本输出基于文档快照，但 `pecia.doc_*` 宿主直写会立即作用于活文档：直写后即使脚本报错/超时也可能已生效（此时 `verdict` 仍为 `error` 但 `applied=true`），须实际读回核对 |
| 草稿 | `console.get` `console.set` `console.show` `script.save` | 读写那份草稿（**已无控制台窗口**，m037）；`console.show` 把它开成普通编辑器标签给人看 |
| 内置对话 | `ai.send` `ai.get` | 喂 Pecia 自己的 AI 对话面板（主窗口独立一栏；用的是编辑器里配置的端点，与 MCP 无关）。`ai.send` 返回这次提问的字节 offset；`ai.get(after=offset)` 只认该 offset 之后的回复，用于可靠等待自己的答案 |
| 界面量测 | `ui.windows` `ui.inspect` `ui.pixel` `ui.send` `ui.wait` | 脚本弹出的界面（参数框、输入框、选择框）可看、可点、可取色 |

`tools/list` 与 `pecia.ops()` 由宿主 `HostRegistry` 动态投影；`doc.api("lua_api.txt")` 是随包手写参考，
门禁主要核对名称覆盖，不证明权限、默认值或落盘/失败语义与实现完全一致——涉及边界时以源码为准。

`doc.open` 只接受绝对安全 Windows 路径：ADS、设备名、尾点/尾空格、设备命名空间和
不完整 UNC 会在文件 I/O 前返回 `bad_arg`；UNC 与 `\\?\` 长路径仍受支持。

## 4. 给 AI 的建议闭环

**改文本**

1. 先 `doc.api("lua_api.txt")` 读 API 文档，再动手。
2. 简单替换用 `doc.apply_edit`（带 `anchor` 时更安全：锚点不唯一会直接报错而不是
   改错地方）；批量/正则/循环写成脚本。
3. 每次写入后 `doc.get_text` 或 `doc.info` 复验；普通工具结果的 `isError` 表示本次操作
   未完成，修正参数后重调即可，但仍应遵守下一步的 `-32603` 例外。
   ⚠ 唯一例外是 JSON-RPC 层的 `-32603`（internal）：那表示**这次调用没能完成**
   （宿主 UI 线程超时等），**不代表什么都没改**——请求可能仍会在稍后生效。收到
   `-32603` 不要盲目重试，先读一次文档状态再决定。若客户端要取消，可发送
   `notifications/cancelled`（`params.requestId` 为原请求 ID）：仅**尚未开始**的排队
   操作会被阻止（服务端会在真正派发前再次消费取消）；已开始或已完成的操作无法
   回退，仍可能已经生效。取消通知由读取
   线程及时处理，不必等当前调用的超时响应。超时票据表最多保留 64 条；淘汰最旧
   票据时会立即尝试阻止其尚未开始的排队操作，已开始或已完成的操作仍无法回退。

**问内置 AI 并等自己的答案**

1. `ai.send(text)` 返回 int = 这次提问写入日志的字节 offset（失败返回错误）。
2. 轮询 `ai.get(after=offset)`：回复还没到时返回空串，到达后返回**这一问**的
   回复。不要直接 `ai.get()` 不带 `after`——它返回的是最后一条回复，可能是
   上一次提问的旧答案。请求由内置面板异步发出（约 0.15 s 轮询 + 网络耗时），
   客户端自己控制轮询节奏（例如每 1 s 取一次、设一个总超时）。服务端不提供
   阻塞式等待：所有工具在同一个 stdio worker 上串行执行，服务端 sleep 会挡住
   其它调用；等待必须放在客户端。

**写脚本并验证**（这一串就是 `lua.validate → lua.run → 读错 → 改` 的闭环）

1. `lua.validate(code)`：只编译、不执行、零副作用。返回 `{ok, error, line}`——
   `error` 是 Lua 原话，`line` 是行号。**没验过就不要 run**。
2. `lua.run(code)`：对当前文档执行。返回
   `{verdict: "pass"|"error", output, result, error, line, truncated, applied}`；
   `applied=true` 说明文档真的变了：成功提交的脚本改动，或脚本报错/超时前已经
   生效的 `pecia.doc_*` 宿主直写（失败时 `verdict` 仍为 `error`，`applied` 如实
   标 `true`；此时撤销可能不止一步，以实际读回为准）。
3. 报错就按 `line` 改代码重验，不要盲目重试同一份代码。
4. 已安装的脚本用 `script.run(name, params)` 跑：`name` 取 `script.list` 的
   `all` 字段给出的相对路径（含二级分组；`script.list` 也返回 `root_path`，
   它是安装目录但**不能据此任意读文件**——`script.run` 只接受目录清单内的脚本），
   `params` 直接喂 `--!param` 的值，未知键或非字符串值会回 `bad_arg`，缺必填项同样
   回 `bad_arg` 而不是弹窗。
5. 需要让用户看见/复用时 `console.set` 写草稿，`console.show` 开成标签给人过目，再 `script.save` 落盘。
6. 界面量测（`ui.windows` / `ui.inspect` / `ui.send` / `ui.pixel` / `ui.wait`）
   是给**自动化门禁**用的：它们读的是宿主自己登记的控件树。
   ⚠ 实测约束：同一条 stdio 连接**一次只能执行一个工具调用**——读取可以继续，
   但模态框还开着时，后续调用无法注入 UI 线程（`win:input` 弹着时 `ui.windows`
   会排队等待）。因此不要指望"AI 一边等模态框一边注入"：需要脚本按某个输入运行，
   就用 `script.run` + `params`（或让 headless 下 `win:input` 回 nil 走默认分支）；
   界面本身的回归交给 Pecia 的 `mainwindow_smoke` CTest：`test_script_dialog_measurement`
   只是该测试可执行文件内部依次调用的用例函数，**不是独立 CTest 目标，也没有单独的命令行过滤器**。
   运行整项目标：`ctest -R "^mainwindow_smoke$" --output-on-failure`（需先构建并启用 GUI 测试）。

## 5. 排错

- 客户端报 connection closed：确认 command 路径指向 Pecia.exe 本体且带 `--mcp-stdio`。
- 工具全部 `perm_denied`：菜单 Markdown > 仅预览 关掉，或文件属性去掉只读。
- 返回 `-32000 server busy`：已有调用长时间未结束，等待完成或减少并发后重试；
  被拒绝的请求没有执行。
- 想让 AI 只读不写：目前**没有独立的 MCP 只读策略开关**。「仅预览」只锁当前
  正文编辑，不覆盖 `doc.open` / `doc.new` / `script.save` 等；本服务器面向可信
  客户端、不是安全沙箱，也不要暴露到网络。若确需强只读会话，请在客户端一侧
  只挂载/调用读取类工具。

---

# English summary

Pecia embeds an MCP stdio server: add `<install dir>\Pecia.exe --mcp-stdio` to your
client's `mcpServers`. The client launches a visible Pecia window; tools read/edit the
active tab only. The four tools that modify document text (`doc.apply_edit`, `doc.replace_all`, `lua.run`,
`script.run`) are blocked by the preview lock; read-only files also reject `doc.save` (`perm_denied` = protection, not failure; with no document open they answer `not_found`
instead). Ordinary tool-level `isError` results mean the operation did not complete;
a JSON-RPC `-32603` may race a late UI operation, so read the document with
`doc.get_text` before retrying. Requests queue
behind the active call (up to 256); overflow returns `-32000 server busy` for real
requests and silently drops notifications/responses, all of which consume queue
slots. Clients must not reuse an in-flight id. Cancellation is consumed again before
dispatch; only queued operations can be stopped.
Timed-out tickets are retained for the newest 64 requests; evicting the oldest one
cancels it immediately if it has not started.

The Lua loop is first-class: `lua.validate` compiles a script without running it,
`lua.run` executes it against a scratch copy of the document (a failed run does not
commit scratch edits, though `pecia.doc_*` direct host writes already applied stay
applied and set `applied=true`; one undo reverts a successful one), and `script.run` runs an installed script
with its `--!param` values passed in. Runs are headless by default — `win:*` dialogs are
captured into `output` instead of blocking the UI thread — and a runaway loop is cut off
by an instruction budget rather than hanging the editor. Drafts live as a plain
string now - the Lua console window has been removed: `console.set` writes it,
`console.show` opens it as an ordinary editor tab, and `script.save` turns it
into a script file.

When a script opens a dialog, that UI is measurable: `ui.windows` / `ui.inspect` return
the real widget tree (FLTK self-draws, so an external tree walk would see nothing),
`ui.send` synthesizes clicks/typing, `ui.pixel` reads colors off-screen, and `ui.wait`
blocks until a dialog appears or vanishes. Tool list, `lua_api.txt` and `pecia.ops()` are
generated from one host registry — what you see is what runs. Lua is intentionally not
sandboxed; connect only agents you trust.

For the built-in AI panel, `ai.send` returns the byte offset of the appended question;
poll `ai.get(after=offset)` to wait for THAT answer (empty until it arrives). Plain
`ai.get()` returns only the last reply, which may be stale. Waiting is deliberately a
client-side loop: all tools share one stdio worker, so a server-side sleep would block
every other call.
