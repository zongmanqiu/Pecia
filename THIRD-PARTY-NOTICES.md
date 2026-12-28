# 第三方组件与许可证说明（Third-Party Notices）

本文件列出 Pecia 引用的全部第三方组件、各自许可证、是否被本项目修改
及修改记录位置。**随源码与发布包一起分发**（随发布包分发，与 `LICENSE` 并列）。

> 本项目自身采用 **GNU AGPL-3.0**，见 [LICENSE](LICENSE)。
> 本说明仅作许可证合规提示，不构成法律意见。

---

## 一、直接引用的第三方库（`tools/build/deps.txt` 下载，位于 `.thirdparty/`）

| 组件 | 版本 | 来源 | 许可证 | 本项目修改 |
|------|------|------|--------|-----------|
| FLTK | 1.4.5 | https://github.com/fltk/fltk | FLTK License（LGPL-2.0 + 静态链接例外） | ✅ 7 个文件（见『三、本项目对第三方库源码的修改』；以 `tools/patches/fltk-1.4.5/` 实际归档为准） |
| Lua | 5.5.1 | https://github.com/lua/lua | MIT | 否 |
| PCRE2 | 10.49 | https://github.com/PCRE2Project/pcre2 | BSD-3-Clause | 否 |
| md4c | 2026-10-19 (f9e5eb23) | https://github.com/mity/md4c | MIT | 否 |
| litehtml | 0.10 | https://github.com/litehtml/litehtml | BSD-3-Clause（内嵌 gumbo：Apache-2.0，`Copyright 2010 Google Inc.`，见 `licenses/gumbo-LICENSE.txt`） | ✅ 25 个文件（见『三、本项目对第三方库源码的修改』） |
| stb | 2026-12-11 (21866938) | https://github.com/nothings/stb | MIT（dual：公有领域 / MIT） | 否 |

> 各库完整的版权与许可文本均保留在 `.thirdparty/<库名>/` 对应目录
> （如 `.thirdparty/fltk-1.4.5/COPYING`、`.thirdparty/md4c-2026-10-19/LICENSE.md`、
> `.thirdparty/pcre2-10.49/LICENCE.md`），随源码分发。被修改的文件内
> **保留上游版权头**（如 FLTK 源码头 `Copyright 1998-2024 by Bill Spitzak
> and others`）。修改标记不要求逐字相同：新增改动可写 `PATCH (Pecia)` / `Pecia patch`
> 等说明；无论采用哪种标记，完整修改文件与逐项记录始终以 `tools/patches/` 归档及
> `tools/build/*_PATCHES.md` 为准。

## 二、Rust 依赖树（crates.io 拉取）

代码在 `main/tools/patches/mermaid-rs-renderer-0.3.1/mmdr-ffi/` 与
`main/tools/patches/RaTeX-0.1.16/ratex-ffi/`（**本项目自写的 FFI 壳，MIT**），
依赖由 cargo 从 crates.io 自动拉取，版本锁定于各 crate 的 Cargo.lock。
关键组件：

| 组件 | 版本 | 来源 | 许可证 |
|------|------|------|--------|
| mermaid-rs-renderer（mmdr，Mermaid→SVG 渲染） | 0.3.1 | crates.io | MIT |
| RaTeX 系列（ratex-parser / layout / svg / types 等，LaTeX 公式） | 0.1.16 | crates.io | MIT |
| usvg / resvg（SVG→位图） | 0.47 | crates.io | Apache-2.0 OR MIT |
| fontdb（字体查询） | 0.23 | crates.io | MIT |

审计时用 `cargo-about` 按当前两个 Cargo.lock 重新生成，汇总为 **163 个唯一
crate**（两个 FFI 依赖图的并集，66 段去重后的许可证全文）。当前汇总中的许可证为
MIT / Apache-2.0 / BSD-2/3-Clause / Zlib，以及 MIT + Unicode-3.0 组合；
未发现 GPL/AGPL 等强 copyleft。完整 crate 清单、版权与许可文本见
[`licenses/RUST-THIRD-PARTY-NOTICES.txt`](licenses/RUST-THIRD-PARTY-NOTICES.txt)。
重新生成可使用 `cargo-about` 并读取 `tools/build/cargo-about.toml` 的 SPDX 接受列表；
生成后应核对两个 FFI 依赖图、唯一 crate 数和完整文本，不要只保留本文件中的关键组件表。

> **内嵌字体的实际许可（SIL OFL-1.1）**：`ratex-katex-fonts 0.1.16` 的 crate
> 元数据声明 `MIT`（因此 cargo-about 只按 MIT 记账），但 `ratex-svg` 启用
> `embed-fonts` 后通过 `include_bytes!` 把 20 个 `KaTeX_*.ttf` 字体二进制
> 原样编入 `ratex_ffi.lib` 并链入 `Pecia.exe`。这些字体由 KaTeX 项目以
> **SIL Open Font License, Version 1.1（OFL-1.1）** 发布，不属于 crate 的 MIT
> 授权范围；`RUST-THIRD-PARTY-NOTICES.txt` 中的该 crate 行已注明此区别，
> 并在末尾「Embedded Font Software (SIL OFL-1.1)」小节及独立文件
> [`licenses/KATEX-FONTS-OFL-1.1.txt`](licenses/KATEX-FONTS-OFL-1.1.txt) 中
> 原样附上 `OFL.txt` 全文、`FONT_NOTICE.txt`、TTF 内嵌版权行
> （`Copyright (c) 2009-2010, Design Science, Inc.`、`Copyright (c) 2014-2018
> Khan Academy`）与 12 个保留字体名（Reserved Font Name：`KaTeX_AMS`、
> `KaTeX_Caligraphic`、`KaTeX_Fraktur`、`KaTeX_Main`、`KaTeX_Math`、
> `KaTeX_SansSerif`、`KaTeX_Script`、`KaTeX_Size1`～`KaTeX_Size4`、
> `KaTeX_Typewriter`）。Pecia 原样分发未修改字体，未以保留字体名命名衍生字体。

## 三、本项目对第三方库源码的修改（全部归档，可重放）

| 库 | 内容 | 记录文档 | 归档位置 |
|----|------|----------|----------|
| FLTK | 既有：菜单勾选框填色分离、禁用内部 fakemenu 冗余窗口、菜单高亮切换强制双缓冲、文本撤销事务分组、超链接下划线 1px、垂直滚动量程封顶、滚动条单一整轨道、菜单分隔线扁平化、菜单外发光钩子、CJK/超长 token 折行、禁用内建右键菜单。2026-12-20/21 新增：可见行宽度/最宽行代次缓存、纯 ASCII 等宽零 GDI 快路径、折行行数缓存、不换行物理行与折行显示行稀疏检查点（编辑增量维护/失效重建）、未折行长行按视口右缘裁剪不可见后缀。详见 `tools/build/FLTK_PATCHES.md` | `tools/build/FLTK_PATCHES.md` | `main/tools/patches/fltk-1.4.5/` |
| litehtml | 超长非 CJK 词（长 URL / 长英文）按 8 字符拆词断行；CSS 属性实例共享（预览内存优化，含写时复制与文档级样式池）；`position::round()` 改为边对齐取整；深嵌套输入（数千层嵌套 `var()`）的栈溢出防护；行内盒按索引平移；`prev_sibling` 相邻兄弟优化。详见 `tools/build/LITEHTML_PATCHES.md` | `tools/build/LITEHTML_PATCHES.md` | `main/tools/patches/litehtml-0.10/` |

`main/tools/patches/` 存放的是**修改后完整文件**，构建时由 `3_patch.bat` 自动覆盖到 `.thirdparty/`；将来升级库版本时按两张
`*_PATCHES.md` 重新应用。

## 四、许可证义务摘要

1. **AGPL-3.0（本项目自身）**：发布二进制需附带 [LICENSE](LICENSE) 全文。
2. **FLTK License**（LGPL-2.0 + 例外）：允许静态链接且不要求开源；
   分发时须保留版权声明与 COPYING 文本（本项目发布补丁版，已在
   NOTICES 与归档文件中标明修改）。
3. **MIT / BSD / Apache-2.0**：分发源码或二进制时须保留各版权与许可
   声明；本项目以各自上游许可使用，未做任何超出许可范围的改动。内嵌 gumbo
   （`litehtml-0.10/src/gumbo/`，Apache-2.0）按第 4(c) 条保留
   `Copyright 2010 Google Inc.` 与 Apache-2.0 全文（`licenses/gumbo-LICENSE.txt`）。
4. **SIL OFL-1.1（内嵌 KaTeX TTF 字体）**：允许随软件捆绑、嵌入与再分发，
   但每份副本须附版权声明、保留字体名（Reserved Font Name）与 OFL-1.1 全文；
   字体不得单独出售，衍生版本不得使用保留字体名。对应文本见
   `licenses/KATEX-FONTS-OFL-1.1.txt` 与
   `licenses/RUST-THIRD-PARTY-NOTICES.txt` 的「Embedded Font Software」小节。
5. 修改第三方库不改变其上游许可证；本项目补丁以同一许可证继续分发
   （FLTK 修改版仍按 FLTK License，litehtml 修改版仍按 BSD-3-Clause）。

## 五、发布包（项目根 `release/`）内容

发布目录 / zip **输出到项目根 `release/`**
（`main/` 上一级，与 `.thirdparty/`、`build/` 同级；`main/` 内只放源码，
不存放任何发布产物）。发布包中与许可证相关的文件：

> **`build/` 输出目录同样可分发**：每次构建成功后会自动把
> 下列 LICENSE、THIRD-PARTY-NOTICES.md 与 `licenses/` 同步进 `build/`
> （由 `main/CMakeLists.txt` 的 `pecia_copy_licenses` 目标完成，
> 源文件取自 `main/` 与 `.thirdparty/`），
> 因此 `build/` 与 `release/` 的许可证内容保持一致，任取其一分发均可。

| 文件 | 说明 |
|------|------|
| `LICENSE` | AGPL-3.0 全文（本项目，自 `main/LICENSE` 拷贝） |
| `THIRD-PARTY-NOTICES.md` | 本文件（组件清单、修改说明、义务摘要、Lua 许可全文附录） |
| `licenses/` | 各直接链接 C/C++ 库的许可证原文（自 `.thirdparty/` 拷贝）：`FLTK-COPYING.txt`、`litehtml-LICENSE.txt`、`gumbo-LICENSE.txt`（`Copyright 2010 Google Inc.` + Apache-2.0 全文）、`lua-LICENSE.html`、`md4c-LICENSE.md`、`pcre2-LICENCE.md`、`pcre2-COPYING.txt`、`stb-LICENSE.txt`；以及随源码 `main/assets/licenses/` 维护并由 CMake 复制的 `RUST-THIRD-PARTY-NOTICES.txt`（当前锁文件 163 个唯一 crate 的完整版权/许可汇总，含内嵌 KaTeX 字体 OFL-1.1 小节）与 `KATEX-FONTS-OFL-1.1.txt`（OFL-1.1 全文、版权行与保留字体名声明） |

> Lua 上游 tar 包根目录未随附独立 LICENSE 文件，其 MIT 声明位于
> `doc/readme.html`（已按上表原样拷贝），本文件附录中也复现了一份
> （权威文本以源码 `lua.h` 末尾声明为准）。
> Rust crate 的完整版权与许可文本已汇总到
> [`licenses/RUST-THIRD-PARTY-NOTICES.txt`](licenses/RUST-THIRD-PARTY-NOTICES.txt)，
> 源文件位于 `main/assets/licenses/`，CMake 的 `pecia_copy_licenses` 会将其复制到 `build/licenses/`；
> 发布 zip 必须保留该文件。依赖或锁文件变化后须按第二节的方法重新生成并复核。
> VC 运行库 DLL 随包分发时，同样须遵守其附带的 Redist 许可条款。

## 附录：Lua 许可全文（MIT）

以下为 `lua.h` 文件末尾的官方版权与许可声明（权威文本以源码为准）：

```
Copyright (C) 1994-2026 Lua.org, PUC-Rio.

Permission is hereby granted, free of charge, to any person obtaining
a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice shall be
included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```