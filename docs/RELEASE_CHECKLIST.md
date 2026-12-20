# Pecia 发行流程清单（RELEASE_CHECKLIST.md）

> 每次发布新版本（如 1.0.0 → 1.0.1）时**按顺序逐项执行**。
> 本文档归并了散落在 `tools/build/build_readme.md` 第六节、`src/core/Updater.cpp`
> 中的发行相关要求。

---

## 一、版本号修改（单一数据源原则）

| 位置 | 改什么 | 说明 |
|---|---|---|
| `main/CMakeLists.txt` | `project(Pecia VERSION x.y.z ...)` | **唯一权威来源**。`PECIA_VERSION` 宏由此注入（见同文件 `target_compile_definitions`），关于页与更新检查自动跟随 |
| `main/README.md` + `main/docs/README/README.<lang>.md` ×15 | 下载链接与版本表述：`releases/download/<ver>/Pecia_x64_<ver>.zip`（Gitee + GitHub 各一条） | 16 份文件**必须同步**（根与 docs/README 内各 2 处下载行） |
| `main/assets/example/ex1.markdown/ex1.md` | 版本表 `Pecia \| x.y.z` | 示例文档中的版本引用 |
| `main/docs/HISTORY.md` | 在文件**顶部**追加新版本小节（日期 + 新增/修复/变更） | **增量原则：只追加，旧内容一律保持原样**，不修改不删除 |

> **Windows 文件属性（VERSIONINFO）自动跟随，不算手工同步项**：exe 的
> 「属性 → 详细信息」版本由 `main/tools/build/version_info.rc.in` 在 CMake 配置阶段
> 经 `configure_file` 注入 `PROJECT_VERSION` 生成（见 CMakeLists 的
> 「Windows VERSIONINFO resources」段）。改完 CMakeLists 里的版本号重新构建即可，
> **不要手工改任何 `.rc`**。（m025 起只发布一个 `Pecia.exe`。）

改完用 `grep -rn "旧版本号" main/` 复核零残留（注意排除 `.thirdparty/`）。

## 二、发行前质量门禁（全部通过才可发行）

1. **全量构建**：双击 `tools/build/full.bat`（它设置 `PECIA_GUI_TESTS=1` 与 `PECIA_MCP_GATE=1`）；
2. **ctest 全绿**：以 `ctest -N` 的实际注册数为准，全部用例必须通过（含无 `gui` 标签的常规门禁；完整发布门禁还需设 `PECIA_GUI_TESTS=1` 跑真实 MCP 等 GUI 用例）。红灯或必需用例的 `SKIP` 均不可发行；`export_e2e` 默认使用本地样例夹具，不依赖外网，只有显式 `--real-network` 巡检才允许在全部图源不可达时跳过，且必须核对跳过原因；
3. **文档门禁**：`build/test_docs.exe` 输出 `0 failures`
   （改过任何文档/API/目录后必跑）；
4. **零 C 警告**（`/W4 /WX` 级别，构建日志无 `warning C`）；
5. **压力测试**：按 `docs/STRESS_TEST_PLAN.md` 跑完 A–H 用例并填写记录表，
   重点确认大文档（`assets/example/ex3.LargeMarkdown/` 3 档）与多标签场景；
6. **文件属性校验**：`build/Pecia.exe`
   右键 → 属性 → 详细信息，`文件版本 / 产品版本` 等于 `CMakeLists.txt`
   的版本号（由 `tools/build/version_info.rc.in` 自动生成；m025 起只发布一个 exe）。

## 三、打包（手动）

本仓库**不提供打包脚本**，打包由发布者手动完成：

- 把项目根 `build/` 里的产物复制到 `release/<版本>/`，再压成
  **`Pecia_x64_<版本>.zip`**；
- zip 内容取自 `build/` 的运行时布局：`Pecia.exe + VC 运行库 DLL + lang/ + theme/ + script/ + docs/ + licenses/ + LICENSE + THIRD-PARTY-NOTICES.md`（对应源码侧 `assets/lang`、`assets/theme`、`src/script`、`assets/licenses`；不要照抄源码目录名进 zip）。REL-1 已由 CMake 的
  `pecia_copy_crt` 从所用 MSVC 的 Redist 目录复制 x64 release CRT DLL；打包前仍须确认实际 `build/`
  包含 `msvcp140.dll`、`vcruntime140.dll`、`vcruntime140_1.dll` 及当前工具集所需的其他运行库，
  并在干净 Windows VM 验证。若 configure 阶段警告找不到 Redist 目录，则该次构建未完成随包复制，
  必须补齐 DLL 或在发布说明中明确要求安装匹配的 VC++ Redistributable，不能声称“无运行库依赖”。
  `docs/` 随 `pecia_copy_docs` 复制到 `build/docs/`，内含
  `使用说明.zh-CN.html`、`使用说明.en.html`、`MCP接入.md`——漏掉会让「帮助」菜单打不开文档。
  `build/` 里还有 `test_*.exe`，那是构建门禁产物，**不要放进发布包**；
- **符号与崩溃定位（REL-2）**：当前 Pecia 保持 x64 默认 ASLR（`/DYNAMICBASE`），链接生成完整
  `Pecia.pdb` 与 `Pecia.map`。每次发布必须按“版本 + exe SHA-256”归档对应 PDB/MAP（放内部符号库，
  不必放进用户 zip），并保存链接日志；`/FORCE:MULTIPLE` 仅用于两个 Rust staticlib 的重复 std 符号，
  需检查 LNK4006 没有扩大到非预期符号。崩溃 dump 的模块基址必须与该版本匹配后才能可靠反查。
- **第三方许可（REL-3）**：`assets/licenses/` 收录直接链接的 C/C++ 库文本，并新增
  `RUST-THIRD-PARTY-NOTICES.txt`（源在 `main/assets/licenses/`，由 `pecia_copy_licenses` 复制）。
  当前生成文件列出 **163** 个唯一 crate、正文摘要为 cargo-about 落盘口径；独立按两个当前
  `Cargo.lock` 的 `name@version` 并集得到 **166**，其中 `autocfg`、`euclid`、`num-traits` 未出现在
  当前文本。该差异登记在 `docs/开发候选.md` R11，**发版前必须用 `cargo-about` +
  `tools/build/cargo-about.toml` 重生成并核实口径，补齐/解释差异后统一本处、`THIRD-PARTY-NOTICES.md`
  与该文本的数量**；不要手写伪造缺失许可正文。发布前确认汇总确实进入 `build/licenses/` 和 zip。
  同时核对 FLTK 归档数（当前 7）、litehtml（当前 25）与 `THIRD-PARTY-NOTICES.md` 一致。
- **依赖完整性（REL-8）**：`deps.txt` 已固定归档 SHA-256；`2_download.bat` 对新下载和缓存归档在解压前强校验，
  缺摘要或摘要不符直接失败。缺口是已存在且 marker 完整的 `.thirdparty` 目录会跳过校验（未逐文件复验），
  且没有发布签名/信任根；仍需人工确认版本/commit、锁文件与下载来源，不要把归档摘要描述成完整供应链验证。
- **无人值守构建（REL-10）**：CI/自动化调用设置 `PECIA_NO_PAUSE=1`（或让 `full.bat` 设置
  `PECIA_CHAINED=1`），避免失败时停在 `pause`；发布机仍应保留完整退出码与日志。
- ⚠️ **zip 文件名不可改**：清单里的下载地址由 `gen_update_json.py` 按
  `releases/download/<tag>/Pecia_x64_<tag>.zip` 拼出（程序只读清单，不自己拼名），
  名字对不上清单就指向 404。

## 四、gitee 发行（自动更新的生效点）

> **顺序铁律（2026-12-15 拍板）**：所有源码和文档（含更新清单 `docs/update.json`）
> **预先写好**，随版本一起提交并推送源码，**最后**才创建 release、上传附件。
> 不要等附件传完才补清单——清单属于源码，不是发布后产物。
> （源码推送后、附件上传完成前，用户此时检查更新会得到 404——这是预先更新
> 的必然窗口，尽快完成上传即可。）

1. 先在 `docs/history/en.md` 顶部补上这个版本的英文小节（标题写成
   `## <版本> (<日期>)`）——更新页的英文说明就是从这里取的，缺小节生成器会报错，
   不会悄悄退回中文；
2. 生成更新清单：`python tools/build/gen_update_json.py` → 写 `docs/update.json`。
   版本取 CMakeLists、中文说明取 docs/HISTORY.md、英文说明取 `docs/history/en.md`、
   下载地址按 §三 的命名规则拼出；**清单里没有哈希**，所以不需要把 zip 交给生成器，
   手动打的包也能直接写清单；
3. 提交并推送源码：把本版全部源码、文档（**含 `docs/update.json`**）一起 commit → push；
4. 在 gitee 与 GitHub 两个仓库创建 release，**tag 名 = 版本号**（如 `1.0.1`），
   上传第三节的 `Pecia_x64_<版本>.zip` 作为附件（附件名不可改，下载地址与 §三 同源）；
   两仓内容不需要人工比对——GitHub 是 Gitee 的自动镜像，一致是结构上的保证；
5. 清单文件**不要进发布包**（包里是 exe + lang/ + theme/ + script/ + docs/ + licenses/ + 许可，见 §三）：
   程序运行时的缓存放 exe 同级的 `update.cache.json`，名字刻意不同，
   robocopy 覆盖安装目录时不会把出厂清单盖回用户机器上；
6. **自动更新验证要用旧版本 exe 点"检查更新"**——远端产物会覆盖被测 exe（本机实测教训）。

## 五、发行后验证

1. 下载链接抽查：README（根 + 至少一个语言版）里的链接能下到新 zip；
2. 自动更新链路：旧版本启动 → 帮助 > 检查更新 打开更新页 → 显示新版本与说明 →
   下载 → 进度走到 100% 并解压（清单不含哈希，包完整性只剩 zip 自身结构 + bat 里
   「解压后 `Pecia.exe` 必须存在」这一道兜底；传输截断已在下载阶段按 `Content-Length`
   拦住，见 `docs/开发指南.md` §十.4）→ 覆盖（`robocopy /e /is /it`：同名覆盖、
   多余文件保留）→ 重启后关于页版本号正确；
   失败路径也要看一眼：把 `update_url_gitee` 改成一个不存在的路径，页面状态行应报
   「联网检查失败」，而不是谎报「已是最新版本」。原因（HTTP 404 / 超时）留在
   `UpdateCheckResult::error` 里，更新页既不显示也不落日志——短文案是刻意的，代价就是
   发布侧排错要自己加打印。下载阶段再试一次中途断网：状态行应报「更新失败」、半包被删掉，
   不能进入解压。
3. settings.ini 兼容性：新版本首启后，旧配置键保留、新增键补默认值、
   用户数据（`ai_api_key`、最近文件等）无损。

## 六、职责边界

- `git commit / push` 未经用户下令不执行；
- release 的创建与附件上传需用户登录 gitee 操作（或明示授权后进行）。

---

*本文档由 2026-09-17 版本 1.0.0 → 1.0.1 升级实践整理而成。*
