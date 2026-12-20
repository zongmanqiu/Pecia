# Pecia — Trình soạn thảo văn bản tối giản
> Trình soạn thảo văn bản Windows: cực kỳ nhẹ, nhiều tab, mở tức thì tệp lớn, mở rộng bằng script Lua và xem trước Markdown.

> **🌐 Languages**: [中文](../../README.md) | [繁體中文](README.zh-TW.md) | [English](README.en.md) | [日本語](README.ja.md) | [Deutsch](README.de.md) | [Français](README.fr.md) | [Español](README.es.md) | [Русский](README.ru.md) | [Português-BR](README.pt-BR.md) | [Italiano](README.it.md) | [한국어](README.ko.md) | [العربية](README.ar.md) | [हिन्दी](README.hi.md) | [Indonesia](README.id.md) | [Türkçe](README.tr.md) | **Tiếng Việt**

---

**⬇️ Tải 1.3.5: [Gitee](https://gitee.com/qiuzongman/pecia/releases/download/1.3.5/Pecia_x64_1.3.5.zip)**
 ｜ **[GitHub](https://github.com/zongmanqiu/Pecia/releases/download/1.3.5/Pecia_x64_1.3.5.zip)**

> Kho: [Gitee](https://gitee.com/qiuzongman/pecia) | [GitHub](https://github.com/zongmanqiu/Pecia)

> Demo: [Bilibili](https://www.bilibili.com/video/BV144Yo6oEz9/)

## Giao diện phần mềm

- Xem trước Markdown
  - ![0.MD预览](0.Makrodnw预览.png)
- Nhiều tab
  - ![2.多标签页](1.多标签页.png)
- Thanh trạng thái tối giản
  - ![2.极简状态](2.极简状态.png)
- Tùy chọn
  - ![3.选项](3.选项.png)
- Cài đặt phím tắt
  - ![4.快捷键](4.快捷键.png)
- Kịch bản Lua
  - ![7.Lua脚本](7.Lua脚本.gif)


## Bắt đầu nhanh

### Yêu cầu môi trường (môi trường cơ bản, ngoài mã nguồn và thư viện bên thứ ba)

- Windows 10/11 x64 (1803 trở lên, có sẵn curl/tar tải xuống)
- **Visual Studio Build Tools 2022 / VS2022** (bao gồm workload C++ Desktop)
  - Script tự có `tools/build/msvc_env.bat` **tự động phát hiện** MSVC và Windows SDK (không phụ thuộc vào vcvars/vswhere/command prompt developer, chỉ cần click đôi cmd thường); cũng có thể dùng biến môi trường `PECIA_MSVC_ROOT` / `PECIA_SDK_ROOT` để chỉ định vị trí cài đặt tùy chỉnh
- **CMake ≥ 3.16** (cần có trong PATH; generator dùng **NMake Makefiles**, không cần Ninja)
- **Công cụ Rust** (≥ 1.85, hỗ trợ edition 2024; để biên dịch thư viện FFI cho mmdr và RaTeX; cài đặt qua https://rustup.rs, lần build đầu cần mạng để lấy dependency từ crates.io)
- **Kết nối internet** (chỉ cần lần build đầu: 2_download.bat tải dependency + `cargo fetch` trong 4_build_rust.bat lấy crate)
- **git không cần** (dependency dùng curl tải + tar giải nén)

### Build (khuyến nghị: click đôi một bước)

```bat
REM Sau khi tải mã nguồn, chỉ cần click đôi script này.
REM Nó chạy lần lượt: 1 kiểm tra công cụ build → 2 tải 6 thư viện bên thứ ba → 3 áp dụng patch →
REM 4 cargo fetch + biên dịch 2 Rust FFI → 5 biên dịch FLTK + CMake biên dịch Pecia →
REM mặc định: kiểm tra không cửa sổ; PECIA_GUI_TESTS=1 chạy đủ bộ kiểm tra (GUI + MCP thật).
REM Thời gian lần đầu phụ thuộc vào mạng và máy; sau đó dùng lại cache, build tăng dần + test khoảng 1-2 phút.
tools\build\full.bat
```

> Step-by-step build scripts, tests and packaging: see `tools/build/build_readme.md`. Release process: see `docs/RELEASE_CHECKLIST.md`. Thiết kế kiến trúc (mô hình tiến trình/phân lớp/hệ thống con): xem 'Tổng quan kiến trúc' ở đầu `docs/开发指南.md`.

## Cấu trúc thư mục

```
main/
├── CMakeLists.txt  Quy tắc build (điểm vào CMake)
├── main.cpp  Điểm vào chương trình
├── README.md  Tài liệu này (giới thiệu dự án/tải xuống/giao diện/điểm bắt đầu build)
├── LICENSE  Nguyên văn văn bản chính thức AGPL-3.0 (UTF-8, không BOM; không được sửa đổi các điều khoản)
├── THIRD-PARTY-NOTICES.md  Thông báo thư viện bên thứ ba (tên/phiên bản/giấy phép/số bản vá)
├── .gitignore  Quy tắc bỏ qua của hệ thống quản lý phiên bản
├── .gitattributes  Quy tắc ký tự xuống dòng và thuộc tính văn bản
├── AGENTS.md  Bảng định tuyến quy tắc cộng tác AI (đường đỏ/định tuyến thay đổi)
├── src/  Mã nguồn của mọi mô-đun: core / editor / ui / mdview / script / AIChat / agent
├── assets/  Tài nguyên hình ảnh, ví dụ, ngôn ngữ, chủ đề và giấy phép (image / example / lang / theme / licenses)
├── tools/  Script build, công cụ hỗ trợ và lưu trữ bản vá (tools/patches)
├── test/  Mã nguồn unit test
└── docs/  Các phiên bản README bằng ngôn ngữ khác (README.<lang>.md) + ảnh chụp giao diện
```

## Stack kỹ thuật

| Thành phần | Phiên bản | Kho lưu trữ |
|---|---|---|
| C++ | C++17 | — |
| FLTK | 1.4.5 | https://github.com/fltk/fltk |
| Lua | 5.5.1 | https://github.com/lua/lua |
| PCRE2 | 10.49 | https://github.com/PCRE2Project/pcre2 |
| md4c | 2026-10-19 (f9e5eb23) | https://github.com/mity/md4c |
| litehtml | 0.10 | https://github.com/litehtml/litehtml |
| stb | 2026-12-11 (21866938) | https://github.com/nothings/stb |
| mmdr (mermaid-rs-renderer) | 0.3.1 | crates.io (cargo) |
| RaTeX (render công thức, tích hợp sẵn) | 0.1.16 | crates.io (cargo) |
| Rust | ≥ 1.85 | https://rustup.rs |
| Build | CMake + NMake Makefiles + MSVC | — |

> Mẹo: Có thể chỉnh sửa mã nguồn thư viện bên thứ ba cục bộ; file đầy đủ sau khi sửa phải lưu vào
> `main/tools/patches/<tên_thư_mục>/` (tự động ghi đè khi build bởi 3_patch.bat), chỉ ghi chú văn bản là không đủ.
> Khi nâng cấp, lấy phiên bản mới từ kho lưu trữ trên rồi áp dụng lại patch (xem ví dụ trong tools/build/FLTK_PATCHES.md).
> mmdr đi kèm resvg 0.47 (bộ raster hóa SVG duy nhất của dự án: cả sơ đồ mermaid và SVG công thức LaTeX đều được raster hóa thành PNG bởi nó); RaTeX chỉ tạo chuỗi SVG và không phụ thuộc trực tiếp vào resvg.

---

## Giấy phép

[GNU AGPL-3.0](../../LICENSE).

Giấy phép, mô tả thay đổi (patch) và nghĩa vụ phân phối của các thành phần bên thứ ba (FLTK/Lua/PCRE2/md4c/litehtml/stb và các crate Rust) xem tại [THIRD-PARTY-NOTICES.md](../../THIRD-PARTY-NOTICES.md).
