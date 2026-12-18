# Pecia 项目开发规则（AI 协作者必读）

> 本文件是**规则路由表**：先读「红线」，再按改动类型查「路由表」到对应文件读详细约束。
> 详细规则只在专门文件里定义一次（单一来源），本文件不重复展开。

## 一、红线（任何改动都适用，违反即返工）

1. **`git commit` 未经用户明确许可不执行**（用户提起并点头才做，禁止反复提醒）。
2. **`main/` 内不出现编译产物**（`.exe/.dll/.lib/.obj/.pdb/.zip`）、发布包或第三方库源码——一律放项目根 `build/`、`release/`、`.thirdparty/`。
3. **临时产物只放 `temp/`**：调试脚本、构建日志、崩溃转储、规划/进度文件，不得写入项目根或 `main/`；编译命令显式指定输出目录。
4. **改完必须重编 + `ctest` 全绿才交付**；改过文档/API/目录后必跑文档门禁（`test_docs`，红灯即中止）。
5. **先实测，再下结论**：与平台/系统行为相关的判断先用最小代码或探针验证，不凭印象（本项目曾多次因此翻车）。
6. **回调边界必须兜异常**：新增线程入口、原生回调（WndProc / IME 钩子）、定时器回调、`Fl::awake` lambda，函数体第一件事 `try { … } catch (...) { 记日志 }`。未捕获异常会 fastfail 成 `0xC0000409` 并绕过崩溃处理器，**连 dump 都拿不到**（详见 `docs/开发指南.md` 第十节 §2）。
6a. **行尾符以 `.gitattributes` 为准，写完代码归一**：`core.autocrlf=true` 只影响 git 签出，AI/编辑器直接写盘的文件不会转换，CRLF 的 `.cpp`/`.lua` 会让文件级 diff 整篇误报。改完代码运行 `python build/normalize_eol.py --fix`（`--check` 可只查不改，供门禁），工具用 `git check-attr` 读 `.gitattributes` 作唯一真源；`5_build_pecia.bat` 构建前也会自动跑一次。日志/临时文件放 `temp/`，不写进 `main/`。
7. **`src/mdview/` 预览以只读为主**：允许**链接点击**（http/https 走系统浏览器，本地相对路径相对当前文档目录解析并在 Pecia 内打开 —— 与编辑区 Ctrl+Click 同一套协议白名单，2026-11-01 决策），悬停在 `<a href>` 上显示手型光标并转为红色（`:hover` 只在进入/离开链接时重算一次）；**双击图片打开本体文件**（本地图 = 文档目录+src，远程图 = 预览产物目录里按 URL 原名已落盘的同一份文件；都交给系统默认程序，远程图尚未落盘时退回浏览器打开原 URL，扩展名必须过 `is_openable_image_name` 白名单，图片套在 `<a>` 里时不触发；2026-11-01 决策）。**仅预览 = 编辑能力锁**（2026-11-01 用户定）：`Document::isEditLocked()` 与 `isReadOnly()` 分开（前者只锁编辑，保存/另存为仍针对原文照常可用），所有写 buffer 的入口——编辑区键盘/IME/粘贴、Lua、AI/MCP 写操作（`doc.apply_edit` / `lua.run` / `script.run` 等）、替换——统一查 `isEditable()`，新增入口也必须查；「编辑」菜单只留复制/全选/查找三项（替换置灰），跳转行（Ctrl+G）同样置灰；Tools > Lua Script 置灰，**脚本栏不改**（UI 一律不额外改造，写入由上面的能力锁兜底；Lua 工具窗口已在 m037 删除、命名管道层已在 m025 随子进程一并删除，当前脚本执行只走进程内 `LuaEngine` 与底栏脚本条、MCP 走 `--mcp-stdio`，这些入口同样受 `isEditable()` 约束，2026-11-01 用户定）；仅预览下查找（Ctrl+F / F3 / Shift+F3）在**渲染后的预览文本**上执行并把命中选入预览（自动滚动到可见位置，计数显示预览的「序号/总数」），分块大文档（HTML ≥ 256 KB）没有整篇 document 时退回编辑区查找；切标签（Ctrl+Tab）焦点交给预览视图，绝不能再落到隐藏的编辑器。不做复选框、复制按钮；文本选区已按 P2 落地为**只读复制**（单块内拖选 + 逐行高亮 + Ctrl+C / 右键复制渲染文字），选区与文档位置之间**没有反向链路**；跨块选区、预览→文档定位仍属后续计划，动手前要先设计该链路。

8. **借鉴外部项目经验须按「学习点落地流程」执行**：`21-学习点二次评估与排名.md` 的 113 个学习点是候选池，按 rank 每批取 5 个；**每批先写 plan（逐项对照原调研记录标注「已完成/注释原因不实施/可落地优化」+ 红绿步骤），再执行，最后回写记录**，真源在 `.plan/学习点落地跟踪.md`。已实现或风险高于收益的点必须在 plan 里注明判定与证据，不强行重造；不得因「排名高」就替换稳定内核（如 undo、脚本预算）。流程细则与禁止项见该跟踪文件。

## 二、改动路由表（按改动类型读对应文件）

| 改动类型 | 必读文件 | 核心约束 |
|---|---|---|
| C++ 源码（`src/core/` `src/editor/` `src/ui/` `src/AIChat/` `src/mdview/` `src/script/`） | `docs/目录结构说明.md`、`docs/开发指南.md` | 分层依赖 `core ← editor ← ui`、`core ← script ← ui`（4 处已知例外见开发指南十节 §5，不得新增）；新增文件/目录须登记 `docs/目录结构说明.md`；`test/` 只测纯逻辑不依赖 GUI；**编译零警告且由 `/W4 /WX` 强制**（第三方目标不加 `/WX`）；**新增 GUI 测试必须复用产品启动序列，不得新增 `*_stubs.cpp`**（十节 §7） |
| 线程 / 崩溃处理 / 配置持久化 / 自动更新（`src/core/CrashReport.cpp`、`src/core/Config.cpp`、`src/core/Updater.cpp`） | `docs/开发指南.md` 第十节「平台契约与已知缺口」 | UI 线程铁律、回调异常兜底、原子写与 `schema_version`、更新包校验与回滚——**改前先读该节，避免把已知缺口当已实现** |
| UI 改动（界面/弹层/窗口装饰/主题着色） | `docs/开发指南.md` 第九节「UI 改动规约」 | 控件只复用 ThemeWidgets.h/DialogBase 不复制；窗口装饰只走 show() 收尾同一条时序；主题切换后重建文本样式表；弹层走 Fl_Menu_Item 公共路径不自绘 |
| 文档（任何 `.md`/`.txt`） | `docs/DOCS_MANIFEST.md` | 逐项核对需同步的文档；`test_docs` 门禁自动校验事实一致性，漏改即构建失败 |
| 构建脚本（`tools/build/*.bat`；打包已改为手动，无对应脚本） | `tools/build/build_readme.md`、`docs/DOCS_MANIFEST.md` | 路径变量集中在 `_common.bat`；工具链由 `msvc_env.bat`（vswhere）探测；禁硬编码绝对路径 |
| Lua API / 脚本 | `src/script/scripts/lua_api.txt` | API 声明规范（`==Meta==`/`@name`）；新增/修改 API 必须写入该文件 |
| UI 文案（`assets/lang/*.ini`） | `docs/DOCS_MANIFEST.md` | `assets/lang/` 下**16 份全改**，键集必须一致。`test_docs` 会比对**全部 16 份**的键集（不是只比 `en`↔`zh-CN`），漏改任何一份都会让门禁变红（漏改 = 用户看到裸 key） |
| 第三方库（`.thirdparty/` 内源码） | 本文件第三节 + `tools/build/FLTK_PATCHES.md`/`tools/build/LITEHTML_PATCHES.md` + `THIRD-PARTY-NOTICES.md` | 见第三节（最高危） |
| 发版 | `docs/RELEASE_CHECKLIST.md` | 版本号 5 处同步、质量门禁、打包、gitee 发行、自动更新验证 |
| Markdown 预览（`src/mdview/`） | `docs/开发指南.md` 架构速览 | 自绘预览（非 `Fl_Tile`）：预览与编辑器分栏、分隔条比例持久化；预览**只读**（允许链接点击、悬停链接显示手型并变红；复选框/复制按钮不做；文本选区为 P2 的只读复制，跨块选区与预览→文档定位仍属后续计划，见 2026-11-01 决策）；全项目只保留一份 SVG 引擎（mmdr FFI）；无外部运行时 DLL（`dwmapi.dll` 仅系统 DLL 动态取函数） |

## 三、第三方库与补丁归档（最高危规则，全文保留）

- `tools/patches/` 是第三方库源码修改的**唯一权威归档**：凡对 `.thirdparty/` 内库源码的修改，修改后的完整文件须按相对路径放入 `tools/patches/<库名>/`。
- 用户备份 = 备份整个 `main/` 文件夹，因此 `tools/patches/` **只增不减**（只允许新增补丁，不允许删除既有内容）。
- 构建时 `3_patch.bat` 先把 `tools/patches/` 单向覆盖到 `.thirdparty/`（只允许 patches → .thirdparty 方向），并检测补丁源码比已编译库新时重编对应库。
- **禁止反向覆盖**：不得把 `.thirdparty/` 的文件复制回 `tools/patches/` 充当归档——`.thirdparty/` 可能处于未打补丁状态，反向复制会造成归档残缺。
- 修改 `.thirdparty/` 库源码的正确顺序：先核对 `tools/patches/` 归档完整（含全部历史补丁标记）→ 改 `.thirdparty/` → 再从 `.thirdparty/` 复制回归档。
- 禁止只改 `.thirdparty/` 而不归档。`main/` 内的代码与补丁必须能独立重建整个项目（含自写 FFI 壳等无法从网上下载的代码）。

## 四、文档与门禁体系

- `docs/DOCS_MANIFEST.md` 是随代码变化的文档清单，改动完成后逐项核对。
- `test_docs` 单测（`5_build_pecia.bat` 自动运行）校验事实一致性：关键文件存在、`docs/目录结构说明.md` 提到的测试文件存在、`lua_api.txt` 记录的 API 在 LuaEngine 注册、全部 16 份语言键集一致、README 第三方库目录、`docs/DOCS_MANIFEST.md` 列出的文件存在。文档改动后必须保持该测试全绿。
- 多语言 README 位于 `docs/README/`（`README.<lang>.md` ×15）；根 `README.md` 必须留在 `main/` 根目录（Gitee 首页依赖它自动展示）。改动顶层目录树或增删语种时，16 份文件的语言切换链接与目录树须同步（根指向 `docs/…`，`docs/` 内指向 `../…`）。

## 五、提交 / 发布

- 提交前按 `docs/开发指南.md` 第四节清单逐项检查；发版按 `docs/RELEASE_CHECKLIST.md` 执行。
- `git commit` 未获明确许可前不得执行。
