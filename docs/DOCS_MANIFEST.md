# 文档清单（改代码时逐项核对）

每次对源码/API/目录结构/配置做出改动后，**按下表逐项检查**对应的
文档文件是否需要同步修改。改完后运行 `tools/build/5_build_pecia.bat`（或 `tools/build/full.bat`）——
`test_docs` 单测会自动验证文档与实际的"事实一致性"（API 注册、
测试清单、语言键对齐、第三方库目录），任何一处漏改都会变红。

| 文件 | 覆盖内容 | 需要更新的时候 |
|------|----------|----------------|
| `README.md` | 项目介绍、下载、界面、环境要求、构建入口、技术栈、顶层目录 | 构建流程变化、新增/移除技术依赖、新增顶层目录、架构描述变化 |
| `docs/` | 文档目录:`docs/README/` 子目录(15 份语言 README + 6 张界面截图)、发行流程清单 RELEASE_CHECKLIST.md、更新清单 update.json、帮助手册 使用说明.zh-CN.html / 使用说明.en.html(帮助菜单按界面语言打开,缺省英文,随包分发)、`docs/history/` 多语言版本历史(只放翻译) | 新增/删除语种、修改相对链接、main/ 顶层目录树变化、更新清单字段含义变化、使用说明.*.html 与功能不同步、或发版时漏写 `docs/history/en.md` 对应小节 |
| `docs/目录结构说明.md` | 每个目录/文件的职责、测试清单、新增代码规则 | 新增/删除/重命名/改职责的任何文件或目录；新增测试 |
| `docs/开发指南.md` | 架构速览、开发流程、改代码后需同步的文档对照、提交前检查清单、UI 改动规约（复用与刷新）、版本号位置、**第十节「平台契约与已知缺口」**（UI 线程/异常边界/持久化/更新/分层例外的现状与缺口，均带文件:行号） | 开发流程/检查项/版本号位置/构建方式/UI 复用与刷新约定变化时；**修复第十节某条缺口后必须同步删改对应条目** |
| `docs/开发候选.md` | 经源码复核后保留的开发方向与候选议题（A 推荐优先 / B 值得评估 / C 低优先，含价值理由、当前源码依据、启动前验证与红线边界）。**是方向研判，不是待办清单、排期或版本承诺，不随安装包分发** | 方向取舍或优先级变化、源码演进使证据失效、候选落地或复核更新时；新增方向前先确认真实价值且不触碰冻结区 |
| `docs/MCP接入.md` | MCP stdio 接入说明（配置示例/边界/工具一览/排错，面向用户与 AI） | 新增/改名/删除任何宿主操作（src/core/HostOps 注册表）、协议版本支持范围、或 --mcp 命令行开关变化时 |
| `src/ui/ToolHost.h` · `src/ui/WidgetRegistry.{h,cpp}` · `src/ui/ScriptDialogs.{h,cpp}` | 工具窗与主窗口的窄接口、脚本界面的登记与量测面、脚本可弹的现成组件 | 新增宿主为脚本弹出的界面（必须 `enableInspection`）、增删 `win:*` 组件、或改动 `ui.*` / `lua.*` / `script.*` 宿主操作时（同步 `src/script/scripts/lua_api.txt` 与 `docs/MCP接入.md`） |
| `src/script/scripts/lua_api.txt` | Lua 脚本指南（==Meta==/@name 声明规范 + src/editor/win/regex API、params、pecia_lang、folder.ini、--!pui；随 scripts 文件夹复制到 build/script；`doc.api("lua_api.txt")` 也读它；AI 对话窗**不**拼接它，脚本 API 由 agent 通过 MCP 的 `doc.api` 按需读取） | 新增/修改/删除任何 Lua API 或脚本声明语法 |
| `assets/lang/en.ini` `lang/zh-CN.ini` + 其余 14 份（ar/de/es/fr/hi/id/it/ja/ko/pt-BR/ru/tr/vi/zh-TW） | 官方 UI 文案：en/zh-CN 为母本，其余为翻译 | 新增/修改/删除任何 I18n 键——**16 份全改，键集一致**。`test_docs` 会比对**全部 16 份**的键集（不是只比 en↔zh-CN），漏改任何一份都会让门禁变红；键的**顺序**各文件按自己的分节注释排，不参与比对 |
| `THIRD-PARTY-NOTICES.md` | 第三方组件许可证清单、修改说明与分发义务（随发布包分发，含内嵌 gumbo Apache-2.0 与内嵌 KaTeX 字体 OFL-1.1 说明）；完整 Rust 文本在 `assets/licenses/RUST-THIRD-PARTY-NOTICES.txt` | 新增/移除/更换/修改任何第三方依赖（含 Rust crate 版本变化）时；锁文件变化后重新生成 Rust 汇总 |
| `assets/licenses/RUST-THIRD-PARTY-NOTICES.txt` | 两个 Rust FFI 当前依赖图的完整 crate/版权/许可汇总（由 `pecia_copy_licenses` 随包复制；末尾含内嵌 KaTeX 字体 OFL-1.1 小节；不要手工删减） | Cargo.lock 或 Rust 依赖变化后，用 `cargo-about` + `tools/build/cargo-about.toml` 重新生成，并核对后处理的 OFL-1.1 小节 |
| `assets/licenses/KATEX-FONTS-OFL-1.1.txt` | `ratex-katex-fonts` 内嵌 KaTeX TTF 字体的 SIL OFL-1.1 全文、版权行与保留字体名声明（由 `pecia_copy_licenses` 复制为 `licenses/KATEX-FONTS-OFL-1.1.txt`） | 内嵌字体或 crate 版本变化后，从 cargo 缓存原样重新提取 OFL.txt / FONT_NOTICE.txt / TTF name ID 13 |
| `tools/build/cargo-about.toml` | cargo-about 生成 Rust 许可汇总时接受的 SPDX 许可证列表（含 OFL-1.1；内嵌资产须后处理补入） | Rust 依赖引入新许可证或生成策略变化时 |
| `tools/build/FLTK_PATCHES.md` | FLTK 源码修改记录 | 修改 `.thirdparty/fltk-*` 源码时（升级 FLTK 按此重放） |
| `tools/build/LITEHTML_PATCHES.md` | litehtml 源码修改记录（超长非 CJK 词拆词断行） | 修改 `.thirdparty/litehtml-*` 源码时（升级 litehtml 按此重放） |
| `AGENTS.md` | 项目规则 | 本文件自身规则变化 |
| `tools/build/deps.txt` | 第三方库下载清单(2_download.bat 读取,`name=url\|marker\|sha256` 格式,marker 为完整性探针,SHA-256 固定归档摘要) | 新增/移除/更换依赖库、下载地址、探针文件或归档摘要时 |
| `tools/build/full.bat` | 总入口脚本(双击即用,按序调用 1(体检工具链)→2→3→4→5) | 构建总流程/脚本编排变化时 |
| `tools/build/1_check_env.bat` | 只读工具链体检(cmake/cargo/cl/nmake/rc/tar/curl + Rust host 校验) | 工具链要求/检查项变化时 |
| `tools/build/2_download.bat` | 下载+解压第三方库到 .thirdparty/(含探针校验与残缺自动修复) | 下载/解压/完整性校验逻辑变化时 |
| `tools/build/3_patch.bat` | 把 main/tools/patches/ 单向应用到 .thirdparty/，逐文件检查复制结果并做字节校验 | 补丁同步范围/逻辑变化时 |
| `tools/build/copy_builtin_scripts.cmake` | 始终运行的内置脚本同步与旧内置文件清理（保留用户新增脚本）；清单先写 `.tmp` 再原子重命名 | 内置脚本复制/删除清单或目标目录规则变化时 |
| `tools/build/copy_tracked_resources.cmake` | 按清单同步 lang/theme 等资源，只删除源端已移除且由构建跟踪的文件，保留用户自定义文件；清单原子写入 | 资源复制、清单或删除策略变化时 |
| `tools/build/check_link_duplicates.ps1` | 链接日志 `LNK4006` 白名单门禁（只需 `mermaid_ffi.lib`/`ratex_ffi.lib`；其它参与方即失败），由 `5_build_pecia.bat` 在编译后调用 | 白名单库或 `/FORCE:MULTIPLE` 使用目标变化时 |
| `tools/build/4_build_rust.bat` | cargo fetch + cargo build --release 编两个 Rust FFI 静态库 | FFI 依赖拉取/构建逻辑变化时 |
| `tools/build/ensure_header_deps.ps1` | 手动恢复工具：怀疑构建残留陈旧 `.obj` 时删除项目对象（构建脚本不再自动调用；Makefile 依赖现由 `CMAKE_DEPENDS_USE_COMPILER=FALSE` + CMake 自带 include 扫描器负责） | 依赖探测策略或清理范围变化时 |
| `tools/build/5_build_pecia.bat` | 编译 FLTK+Pecia 并跑 ctest(**真门禁**:测试失败即整条构建失败)；编译日志落 `temp/pecia_build.log` 并跑 `check_link_duplicates.ps1` 链接重复符号门禁 | 编译流程/按需重编/依赖校验/链接门禁逻辑变化时 |
| `tools/build/_common.bat` | 编号脚本共用的路径变量、tar/curl 解析、MSVC 环境装载与 `:fetch_rust_deps` 子例程 | 路径变量定义/tool 解析/环境探测入口变化时 |
| `tools/build/pecia_ai.rc` · `build/pecia_lua.rc` | 历史残留：旧 `PeciaAIChat.exe` / `PeciaLua.exe` 的资源脚本，CMakeLists 已无引用、**不再使用**；保留仅为历史归档，勿删 | 无（当前构建不引用） |
| `tools/build/msvc_env.bat` | MSVC/Windows SDK 环境自动探测(vswhere) | 环境探测逻辑变化时 |
| `tools/build/normalize_eol.py` | 以 `.gitattributes` 为唯一真源检查/归一第一方文本行尾（`--check` / `--fix`） | 行尾规则、参与范围或检测逻辑变化时 |
| `tools/build/gen_update_json.py` | 生成更新清单 `docs/update.json`(版本取 CMakeLists、中文说明取 HISTORY.md、英文说明取 docs/history/en.md；清单不含哈希，也不比对两仓——GitHub 是 Gitee 的自动镜像) | 更新清单的字段、下载地址形态、或发布资产命名规则变化时 |
| `tools/build/check_update_gui.py` | 发版前 Gitee 单源 GUI 自动更新实测脚本：`temp/update-smoke/` 隔离 0.0.1 构建 + 真网驱动 GUI 检查/下载/自动重启，验证重启后版本等于线上已发布版本；入口与判据见 `docs/RELEASE_CHECKLIST.md` §二.7 | 发版前更新实测流程、隔离构建方式或判据变化时 |
| `.gitattributes` | 行尾与二进制属性(**.bat/.cmd 强制 CRLF**——cmd.exe 需要, LF 会导致解析错乱) | 新增文件类型/调整行尾策略时 |
| `docs/RELEASE_CHECKLIST.md` | 版本发行流程清单(版本号同步/质量门禁/脚本自动打包与 gitee 发行/自动更新验证) | 发行步骤或自动更新地址规则变化时 |
| `docs/STRESS_TEST_PLAN.md` | 发版前压力测试计划(大文档/大文本/极限结构/多标签/长时/异常/脚本/打包链路,含实测基线与判定边界) | 压力用例、判据、基线数据或已知问题清单变化时 |
| `docs/HISTORY.md` | 更新历史(每版本在顶部增量追加,旧内容保持不变) | 每次发新版本时(见 docs/RELEASE_CHECKLIST.md) |
| `tools/build/build_readme.md` | 构建流程总说明(工具/依赖分类/Rust FFI 归属/编号脚本/常见坑) | 构建流程/依赖分类/工具链要求/FFI 归属说明变化时 |
| `src/script/scripts/` | 内置默认 Lua 脚本（构建时复制到 build/script） | 新增/修改/删除默认脚本时（保持与 build/script 同步） |

规则：
1. **先改代码，后查清单**：任何改动完成后过一遍上表。
2. **test_docs 是门禁**：文档漏改导致的事实不一致（如 API 未记录、
   键集不齐）会直接让构建失败。
