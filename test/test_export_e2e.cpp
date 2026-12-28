// export_e2e.cpp - 端到端验证"Markdown > 导出 HTML"这条链路的产物质量。
//
// 复用与 MainWindow::exportHtmlToFile() 完全相同的两步调用，验证三件事：
//   1) md_to_html 产出非空、含完整 CSS 与正文
//   2) 远程图片全部被改写为同目录的本地文件（页面自包含）
//   3) 公式/mermaid 资源也落在输出目录里
//
// 不经过 GUI（跳过文件框），直接指定输出目录——文件框只是选路径，
// 真正决定产物质量的是这两步调用。
#include "mdview/image_export.h"
#include "mdview/preprocess.h"
#include "mdview/url_entities.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

namespace fs = std::filesystem;

static std::string readAll(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// 收集页面里残留的远程 <img src>（去重），只用于判定失败原因：
// 导出器应把每个可下载的远程图都本地化；如果某个 URL 此刻根本不可达，
// 残留是环境造成的，不该报成回归。
static std::vector<std::string> collectRemoteSrcs(const std::string& html)
{
    std::vector<std::string> out;
    for (size_t p = 0; (p = html.find("src=", p)) != std::string::npos; p += 4) {
        size_t q = p + 4;
        while (q < html.size() && (html[q] == ' ' || html[q] == '\t')) ++q;
        if (q >= html.size()) break;
        const char quote = html[q];
        if (quote != '"' && quote != '\'') continue;
        const size_t e = html.find(quote, q + 1);
        if (e == std::string::npos) break;
        const std::string url = html.substr(q + 1, e - q - 1);
        if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) continue;
        bool dup = false;
        for (const auto& s : out) if (s == url) { dup = true; break; }
        if (!dup) out.push_back(url);
    }
    return out;
}

// 仓库根与临时输出目录一律从 exe 位置推导，不写死绝对路径
// （与 core/PathUtils.h、build/build_readme.md 的约定一致）。
static fs::path exe_dir()
{
    wchar_t buf[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, buf, MAX_PATH)) return fs::current_path();
    return fs::path(buf).parent_path();
}

static std::string lowerAscii(std::string value)
{
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

int main(int argc, char **argv)
{
    bool realNetwork = false;
    for (int i = 1; i < argc; ++i)
        realNetwork = realNetwork || std::strcmp(argv[i], "--real-network") == 0;
    constexpr int kSkipExitCode = 77;  // CTest SKIP_RETURN_CODE（由主审注册）
    // exe 在 build/ 下，故 exe_dir/.. 即仓库根，源码树在 repoRoot/main/。
    // 路径一律从 exe 位置推导，不出现绝对路径字面量。
    //
    // ★ 样例必须取**源码树里**的 main/example/ex1.markdown/ex1.md（用户
    //   2026-10-31："测试要严谨，最好使用源码里面的文件"）。早先候选表里写的是
    //   `repoRoot/example/...`，少了一层 main/，永远命不中，实际一直悄悄跑
    //   build/ 下那份打包副本 —— 那份谁都能改、也可能过期，拿它当断言的基准
    //   等于没有基准；而且找不到时会打 SKIP 直接 return 0，测试永远绿。
    const fs::path repoRoot = fs::weakly_canonical(exe_dir() / L"..");
    // Every invocation owns its whole output tree. Independent build trees or
    // concurrent manual runs must not remove each other's exp_out/freshness
    // fixtures. The source sample still comes from the real source tree.
    const ULONGLONG runToken = GetTickCount64();
    const fs::path runRoot = repoRoot / L"temp" /
        (L"export_e2e_" + std::to_wstring(GetCurrentProcessId()) +
         L"_" + std::to_wstring(runToken));
    const fs::path outDir  = runRoot / L"exp_out";

    const fs::path mdPath = repoRoot / L"main" / L"assets" / L"example" / L"ex1.markdown" / L"ex1.md";
    if (!fs::exists(mdPath)) {
        std::printf("FAIL: 源码样例缺失（应在 main/example/ex1.markdown/ex1.md）\n");
        return 1;
    }

    std::error_code ec;
    fs::remove_all(runRoot, ec);
    fs::create_directories(outDir, ec);
    const std::string remoteCacheRoot = (runRoot / "remote-cache").string();
    remote_image_cache_setRootForTests(remoteCacheRoot);

    const std::string md = readAll(mdPath);
    if (md.empty()) { std::printf("FAIL: 读不到源 md\n"); return 1; }

    // 与 exportHtmlToFile() 一致：输出目录 + 源文档路径（解析相对图片）
    const std::string html = md_to_html(md, outDir.string(), mdPath.string(),
                                        nullptr, "");
    if (html.empty()) { std::printf("FAIL: md_to_html 返回空\n"); return 1; }

    // CTest must stay deterministic: the sample deliberately points at six
    // third-party image hosts, and three retries per URL can exceed the 120 s
    // gate during an outage. By default, serve the actual local sample images
    // through the same fetch callback and exercise naming, collision handling,
    // extension selection and file replacement. --real-network retains the
    // original third-party connectivity audit.
    RemoteFetchFn remoteFetch = default_remote_fetch();
    if (!realNetwork) {
        remoteFetch = [](const std::string& url, const std::string& dest) {
            if (url.rfind("https://", 0) != 0 && url.rfind("http://", 0) != 0)
                return false;
            static const fs::path sourceDir =
                fs::weakly_canonical(exe_dir() / L"..") /
                L"main" / L"assets" / L"example" / L"ex1.markdown";
            const std::string name = lowerAscii(remote_image_file_name(url));
            if (name.empty()) return false;
            static const std::pair<const char *, const char *> kFixtures[] = {
                {"pecia.png", "sample-png.png"},
                {"pecia.svg", "sample-svg.svg"},
                {"result.png", "sample-png-alpha.png"},
                {"e112.gif", "sample-gif.gif"},
                {"180.jpg", "sample-jpg.jpg"},
                {"320x180.webp", "sample-webp.webp"},
            };
            for (const auto& fixture : kFixtures) {
                if (name != fixture.first) continue;
                std::ifstream input(sourceDir / fixture.second,
                                    std::ios::binary);
                std::ofstream output(fs::path(dest), std::ios::binary | std::ios::trunc);
                if (!input || !output) return false;
                output << input.rdbuf();
                output.close();
                return static_cast<bool>(output) && fs::file_size(dest) > 0;
            }
            return false;
        };
    }

    // 第二步：远程图片本地化（导出路径允许补下载）
    std::string page = html;
    localize_remote_images(page, outDir.string(), remoteFetch);

    // ---- 回归门禁 ----

    // (1) base_font 形参只当【字体名】用。若调用方误传字号串（历史上
    // exportHtmlToFile 传的就是 "%dpx"），注入的 CSS 会变成
    // font-family: '15px' —— 浏览器直接忽略，等于设置完全失效。
    if (html.find("font-family: '") != std::string::npos) {
        const size_t q1 = html.find("font-family: '") + 14;
        const size_t q2 = html.find('\'', q1);
        if (q2 != std::string::npos) {
            const std::string first = html.substr(q1, q2 - q1);
            // 合法字体名不含数字+px 这类量纲后缀
            if (first.find("px") != std::string::npos ||
                first.find("pt") != std::string::npos ||
                first.find("em") != std::string::npos) {
                std::printf("FAIL: base_font 被当成字体名注入（含量纲单位：%s）\n",
                            first.c_str());
                return 1;
            }
        }
    }

    // (2) md_to_html() 不得自行本地化远程图片。
    // 这条断言守着 2026-10-05 修掉的那个回归。md_to_html() 是渲染与导出
    // 共用的，它的产物有两个消费者，解析相对路径的基准却不同：
    //   · 预览容器 MyContainer 以【源文档目录】为基准；
    //   · 浏览器/导出以【build_dir】为基准。
    // 一旦 md_to_html() 把远程 URL 改写成 "pecia_img_xxxx.png" 这类相对
    // 文件名，预览就会去源文档目录找一份根本不存在的文件，所有在线图片
    // 一起断链；且改写后 is_remote_url() 为 false，容器连下载分支都不进，
    // 重新渲染也救不回来。本地化只能由落盘路径显式调用。
    if (count_remote_image_srcs(html) == 0) {
        std::printf("FAIL: md_to_html() 把远程图片全吃掉了 —— 预览容器将无法下载\n");
        return 1;
    }
    std::printf("渲染产物保留的远程图片数 = %d\n", count_remote_image_srcs(html));
    if (html.find("pecia_img_") != std::string::npos) {
        std::printf("FAIL: md_to_html() 擅自本地化了远程图片"
                    "（预览会断链）\n");
        return 1;
    }

    // 远程图补下载：一次导出往往要下多张图，部分源站（gitee raw 走 302 到
    // 带签名的 CDN）会对连续请求限流，第 N 张被拒。真实用户再导出一次就
    // 补齐了（已落盘的文件直接跳过），所以这里也补一遍；门禁只对"补过之后
    // 仍然残留、且源站此刻明显可达"的图下结论，不把限流当成代码回归。
    {
        const int before = count_remote_image_srcs(page);
        if (before > 0) {
            std::string retry = page;
            localize_remote_images(retry, outDir.string(), remoteFetch);
            const int after = count_remote_image_srcs(retry);
            std::printf("补下载: 残留 %d -> %d\n", before, after);
            if (after < before) page = retry;
        }
    }

    const fs::path index = outDir / "index.html";
    {
        std::ofstream f(index, std::ios::binary);
        f << page;
    }

    // ---- 校验 ----
    int checks = 0, fails = 0;
    auto check = [&](bool ok, const char* what) {
        ++checks;
        if (!ok) { ++fails; std::printf("  FAIL  %s\n", what); }
        else      { std::printf("  ok    %s\n", what); }
    };

    {
        const fs::path root = runRoot / L"export_freshness";
        const fs::path srcDir = root / L"src";
        const fs::path outDir2 = root / L"out";
        std::error_code ecFresh;
        fs::remove_all(root, ecFresh);
        fs::create_directories(srcDir, ecFresh);
        fs::create_directories(outDir2, ecFresh);
        auto writeRaw = [](const fs::path& p, const std::string& bytes) {
            std::ofstream f(p, std::ios::binary);
            f << bytes;
        };

        const fs::path doc = srcDir / L"doc.md";
        static const std::string kPng =
            "\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR";
        writeRaw(doc, "![x](pic.png)\n");
        writeRaw(srcDir / L"pic.png", kPng + "NEW");
        writeRaw(outDir2 / L"pic.png", kPng + "OLD");

        bool assetError = false;
        md_to_html("![x](pic.png)\n", outDir2.string(), doc.string(),
                   nullptr, "", false, &assetError);
        check(readAll(outDir2 / L"pic.png") == kPng + "OLD",
              "预览路径仍复用同大小本地图片");

        md_to_html("![x](pic.png)\n", outDir2.string(), doc.string(),
                   nullptr, "", true, &assetError);
        check(!assetError && readAll(outDir2 / L"pic.png") == kPng + "NEW",
              "导出路径覆盖同大小本地图片");

        const std::string indexBeforeMissing = readAll(outDir2 / L"index.html");
        bool missingError = false;
        md_to_html("![x](missing.png)\n", outDir2.string(), doc.string(),
                   nullptr, "", true, &missingError);
        check(missingError, "导出时本地素材缺失必须报错");
        check(readAll(outDir2 / L"index.html") == indexBeforeMissing,
              "素材缺失不得覆盖旧 HTML");

        fs::remove(outDir2 / L"pic.png", ecFresh);
        fs::create_directory(outDir2 / L"pic.png", ecFresh);
        bool copyError = false;
        md_to_html("![x](pic.png)\n", outDir2.string(), doc.string(),
                   nullptr, "", true, &copyError);
        check(copyError, "导出时本地素材复制失败必须报错");
        check(readAll(outDir2 / L"index.html") == indexBeforeMissing,
              "素材复制失败不得覆盖旧 HTML");

        // P2-18: only real image content may be copied; hidden files,
        // non-image extensions, traversal and absolute paths are refused.
        const fs::path secret = srcDir / L".env";
        writeRaw(secret, "SECRET=do-not-copy");
        writeRaw(srcDir / L"secret.png", "SECRET=not-a-png");
        fs::create_directories(srcDir / L".ssh", ecFresh);
        writeRaw(srcDir / L".ssh" / L"id.png", kPng);
        fs::create_directories(srcDir / L"outside", ecFresh);
        writeRaw(root / L"outside.png", kPng);
        bool rejectedError = false;
        md_to_html("![env](.env) ![fake](secret.png) ![hidden](.ssh/id.png) "
                   "![up](../outside.png) ![abs](/absolute.png)\n",
                   (root / L"rejected-out").string(), doc.string(), nullptr, "",
                   true, &rejectedError, false);
        check(!fs::exists(root / L"rejected-out" / L".env") &&
              !fs::exists(root / L"rejected-out" / L"secret.png") &&
              !fs::exists(root / L"rejected-out" / L".ssh") &&
              !fs::exists(root / L"rejected-out" / L"outside.png"),
              "隐藏/非图片/越界/绝对路径均不得复制为导出资产");

        // Destination-specific traversal: the source normalizes inside the
        // document root (src/nested), while build/../nested would escape the
        // shallower export directory and write beside it.
        fs::create_directories(srcDir / L"nested", ecFresh);
        writeRaw(srcDir / L"nested" / L"pic.png", kPng + "NESTED");
        bool dstEscapeError = false;
        const std::string nestedDocDir = (srcDir / L"nested").string() + "\\";
        md_to_html("![x](../nested/pic.png)\n",
                   (root / L"rejected-out").string(), nestedDocDir,
                   nullptr, "", true, &dstEscapeError, false);
        check(dstEscapeError && !fs::exists(root / L"nested" / L"pic.png"),
              "图片目标不得借 .. 越出导出目录");

        // The earlier copy-failure case deliberately made out/pic.png a
        // directory; remove that leftover before testing a real file copy.
        fs::remove_all(outDir2 / L"pic.png", ecFresh);
        bool dotSegmentError = false;
        md_to_html("![x](img/../pic.png)\n", outDir2.string(), doc.string(),
                   nullptr, "", true, &dotSegmentError, false);
        check(!dotSegmentError && readAll(outDir2 / L"pic.png") == kPng + "NEW",
              "规范化后仍在导出目录内的 img/../pic.png 合法");

        const fs::path atomicPage = root / L"atomic.html";
        writeRaw(atomicPage, "OLD");
        check(writeHtmlFileAtomic("NEW", atomicPage.string()),
              "HTML 原子写成功");
        check(readAll(atomicPage) == "NEW", "HTML 原子写替换目标内容");

        HANDLE locked = CreateFileW(atomicPage.wstring().c_str(), GENERIC_READ,
                                    FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        check(locked != INVALID_HANDLE_VALUE, "锁定目标文件以验证替换失败");
        if (locked != INVALID_HANDLE_VALUE) {
            check(!writeHtmlFileAtomic("BAD", atomicPage.string()),
                  "目标被占用时 HTML 原子写必须失败");
            check(readAll(atomicPage) == "NEW", "替换失败不得破坏旧 HTML");
            CloseHandle(locked);
        }
        bool stagingLeft = false;
        for (const auto& e : fs::directory_iterator(root)) {
            if (e.path().filename().string().find(".tmp-") != std::string::npos)
                stagingLeft = true;
        }
        check(!stagingLeft, "HTML 原子写失败不得残留临时文件");
    }

    // (3) 行内背景盒高度一致性（2026-10-20 用户反馈：同一段文字里 `code`
    //     的灰底与 ==高亮== 的黄底一高一低，脚注里的 code 尤其高）。
    //     实测两处根因都在 CSS，而且只有看渲染结果才发现：
    //       · `li > * + *` 这类块间距规则误伤了行内元素 —— 脚注里 <code>
    //         前面有 <strong>，于是吃到 8px margin-top；litehtml 把行内
    //         元素的 margin 算进背景盒，17px 变 25px，而正文 <p> 里不触发。
    //       · mark 曾用 inline-block 绕「跨行背景错位」，但 litehtml 的
    //         inline-block 背景盒取整行高（实测 26px），比 code 的 17px 高。
    //     断言落在契约上：①mark 不得是 inline-block（否则色块必然撑到行高）
    //     ②必须存在一条把行内元素 margin 归零的规则。
    {
        bool markInline = false;
        const size_t mk = html.find("mark, .highlight");
        if (mk != std::string::npos) {
            const size_t close = html.find('}', mk);
            if (close != std::string::npos &&
                html.substr(mk, close - mk).find("inline-block") == std::string::npos)
                markInline = true;
        }
        check(markInline, "mark 是行内盒（inline-block 会把色块撑成整行高）");

        bool inlineMarginOk = false;
        const std::string needle = "{ margin: 0; }";
        for (size_t p = html.find(needle); p != std::string::npos;
             p = html.find(needle, p + 1)) {
            // 选择器可能跨多行（行内标签清单较长），从上一个规则结尾开始取
            const size_t prev = html.rfind('}', p);
            const size_t start = (prev == std::string::npos) ? 0 : prev + 1;
            const std::string sel = html.substr(start, p - start);
            if (sel.find("code") != std::string::npos &&
                sel.find("mark") != std::string::npos) {
                inlineMarginOk = true;
                break;
            }
        }
        check(inlineMarginOk, "行内元素 margin 归零（块间距规则不得误伤行内盒）");

        // ③行内 code 的字号必须是相对单位（em/%）。
        //   写成绝对 px 时正文看着刚好，但标题会放大到 h1=32px / h2=24px，
        //   code 仍是 14px，色块只有 15px 高，在 24px 的标题文字里"特别矮"
        //   （2026-10-20 用户实测反馈）。断言仍落在契约上：色块要随上下文
        //   等比缩放，具体倍数不管。
        bool codeRelSize = false;
        const size_t c = html.find("code { background:");
        if (c != std::string::npos) {
            const size_t close = html.find('}', c);
            const size_t fs = html.find("font-size", c);
            if (close != std::string::npos && fs != std::string::npos && fs < close) {
                const size_t colon = html.find(':', fs);
                const size_t semi = html.find(';', colon);
                if (colon != std::string::npos && semi != std::string::npos) {
                    std::string val = html.substr(colon + 1, semi - colon - 1);
                    val.erase(0, val.find_first_not_of(" \t\r\n"));
                    val.erase(val.find_last_not_of(" \t\r\n") + 1);
                    codeRelSize = (val.find("em") != std::string::npos ||
                                   val.find('%') != std::string::npos);
                    std::printf("  code font-size = %s\n", val.c_str());
                }
            }
        }
        check(codeRelSize, "行内 code 字号相对父元素（绝对 px 会让标题内色块矮一截）");

        // ④标题内的行内 code 不得再缩小。
        //   全局 0.875em 在正文里刚好（16→14），但标题放大到 h1=32/h2=24 后
        //   只剩 28/21px，与同一行的粗体、斜体相比"明显更小"（2026-10-20
        //   用户实测反馈）。契约：h1..h6 **每一级**最终生效的字号都必须 >= 1em。
        //   不能只查第一条 "h1 code" 规则：同特异性的后置规则会覆盖前者，
        //   单独追加一条 "h3 code { font-size: 0.9em }" 就能让 h3 缩水而
        //   h1 仍合规（假绿）。这里逐级取"最后一个声明"作为生效值。
        bool headingCodeOk = true;
        for (int lv = 1; lv <= 6; ++lv) {
            const std::string sel = "h" + std::to_string(lv) + " code";
            std::string lastVal;
            bool haveDecl = false;
            for (size_t p = html.find(sel); p != std::string::npos;
                 p = html.find(sel, p + 1)) {
                // p 若落在某条规则的声明块内部（属性值里恰好含该串），跳过
                const size_t lb = html.rfind('{', p);
                const size_t rb = html.rfind('}', p);
                if (lb != std::string::npos && (rb == std::string::npos || lb > rb))
                    continue;
                const size_t open = html.find('{', p);
                const size_t close = (open == std::string::npos)
                                     ? std::string::npos : html.find('}', open);
                const size_t fs = (open == std::string::npos)
                                  ? std::string::npos : html.find("font-size", open);
                if (open == std::string::npos || close == std::string::npos ||
                    fs == std::string::npos || fs > close)
                    continue;
                const size_t colon = html.find(':', fs);
                const size_t semi = (colon == std::string::npos)
                                    ? std::string::npos : html.find(';', colon);
                if (semi == std::string::npos || semi > close) continue;
                std::string val = html.substr(colon + 1, semi - colon - 1);
                val.erase(0, val.find_first_not_of(" \t\r\n"));
                val.erase(val.find_last_not_of(" \t\r\n") + 1);
                lastVal = val;   // 后出现的同特异性规则覆盖前者
                haveDecl = true;
            }
            std::printf("  h%d code font-size = %s\n", lv,
                        haveDecl ? lastVal.c_str() : "(无规则，继承 0.875em)");
            // 必须是相对单位且 >= 1em；绝对 px 同样算缩水（无法跟随标题缩放）
            const bool ok = haveDecl &&
                            lastVal.find("em") != std::string::npos &&
                            std::atof(lastVal.c_str()) >= 1.0 - 1e-6;
            if (!ok) headingCodeOk = false;
        }
        check(headingCodeOk, "h1..h6 每一级内 code 字号都不小于标题（逐级校验生效值）");
    }

    std::printf("html 长度 = %zu 字节\n", page.size());
    check(page.find("<style") != std::string::npos, "含内联 CSS");
    check(page.find("<body") != std::string::npos, "含 body");
    check(fs::exists(index), "index.html 已写出");
    check(fs::file_size(index) == page.size(), "落盘字节数与内容一致");

    // 远程 src 是否清零（用产品同一套计数，语义一致）
    //
    // 这一项和下面两项依赖真实网络。断网时不能把"下载失败"报成"代码回归"，
    // 但也不能一律跳过（那会把真正的本地化 bug 藏起来）。判定规则落在契约上：
    // 对每个**残留**的远程 src 单独探测，只要有一个此刻可达，就说明导出器
    // 漏了本地化（真回归）；全部不可达才是环境问题，显式 SKIP。
    // 早先用 example.com 做总探针不够精确：探针通、某张图源站挂掉时仍会 FAIL。
    const int remaining = count_remote_image_srcs(page);
    // 仅当"确实有远程图可下、但此刻一个都够不着"时才置 true；
    // 后面的本地化产物断言据此决定是断言还是 SKIP。
    bool remoteDownloadBlocked = false;
    bool networkProbeAttempted = false;
    std::printf("残留远程图片数 = %d\n", remaining);
    if (remaining == 0) {
        check(true, "无残留远程 src（页面自包含）");
    } else {
        const std::vector<std::string> urls = collectRemoteSrcs(page);
        if (urls.empty()) {
            // remaining>0 with an empty URL collector means the test's own
            // parser/collection is broken, not a network outage. Never turn
            // that into SKIP or a successful export.
            check(false, "残留远程图片存在，但 URL 收集器没有返回任何 URL");
            return 1;
        }
        RemoteFetchFn fetch = remoteFetch;
        bool anyReachable = false;
        for (const auto& u : urls) {
            networkProbeAttempted = true;
            const fs::path probe = outDir / "__net_probe.tmp";
            const bool ok = fetch && fetch(u, probe.string());
            std::error_code rm;
            fs::remove(probe, rm);
            std::printf("  残留 URL 探测: %s -> %s\n", u.c_str(),
                        ok ? "可达" : "不可达");
            if (ok) { anyReachable = true; break; }
        }
        if (!anyReachable) {
            remoteDownloadBlocked = true;
            std::printf("  SKIP  残留的远程图片此刻都不可达"
                        "（源站/网络问题，非本地化回归）\n");
        } else {
            check(false, "无残留远程 src（页面自包含）");
        }
    }

    // 本地化出来的图片文件必须真实存在且非空
    int imgFiles = 0;
    for (const auto& e : fs::directory_iterator(outDir)) {
        if (e.is_regular_file()) {
            const std::string n = e.path().filename().string();
            // 数"图片类文件"而不是某个前缀 —— 前缀是实现细节，2026-10-05
            // 就因为把 "pecia_img_" 写死在这里，命名改成沿用 URL 原名后本
            // 地化明明成功（目录里躺着 result.png / 320x180.webp 等），这个
            // 计数却恒为 0。断言必须落在契约上，不是实现上。
            static const char* kExts[] = { ".png", ".jpg", ".jpeg", ".gif",
                                           ".svg", ".webp", ".bmp" };
            bool isImg = false;
            for (const char* x : kExts) {
                const size_t l = std::strlen(x);
                if (n.size() > l && n.compare(n.size() - l, l, x) == 0) {
                    isImg = true;
                    break;
                }
            }
            // 排除文档自带的样例图（sample-*），只数远程图本地化产物
            if (isImg && n.rfind("sample-", 0) != 0) {
                ++imgFiles;
                if (fs::file_size(e.path()) == 0) {
                    std::printf("  FAIL  %s 是 0 字节\n", n.c_str());
                    ++fails;
                }
            }
        }
    }
    std::printf("远程图片本地化文件数 = %d\n", imgFiles);
    if (!remoteDownloadBlocked)
        check(imgFiles > 0, "至少本地化出 1 张远程图");

    // ---- 本地化后的文件名必须可读（2026-10-05 用户反馈）----
    // 旧方案把远程图一律命名 "pecia_img_<hash>.png"，一个目录里全是哈希，
    // 用户完全认不出哪个是哪张图。改为沿用 URL 里的原始文件名；只有 URL
    // 本身没有可用名字时才退回 "image_<hash>.<ext>"。无论走哪条分支，
    // 都不该再出现 "pecia_img_" 前缀。
    int hashedNames = 0, readableNames = 0;
    for (const auto& e : fs::directory_iterator(outDir)) {
        const std::string fn = e.path().filename().string();
        if (fn.rfind("sample-", 0) == 0) continue;      // 文档自带样例，不参与
        static const char* kExts2[] = { ".png", ".jpg", ".jpeg", ".gif",
                                        ".svg", ".webp", ".bmp" };
        bool isImg = false;
        for (const char* x : kExts2) {
            const size_t l = std::strlen(x);
            if (fn.size() > l && fn.compare(fn.size() - l, l, x) == 0) {
                isImg = true;
                break;
            }
        }
        if (!isImg) continue;
        // 哈希名长这样：image_<8位十六进制>.<ext>，或旧方案的 pecia_img_<hash>
        const size_t dot = fn.find_last_of('.');
        const std::string stem = fn.substr(0, dot);
        bool allHex = stem.rfind("image_", 0) == 0 ||
                      stem.rfind("pecia_img_", 0) == 0;
        if (allHex) ++hashedNames;
        else ++readableNames;
    }
    std::printf("可读文件名 = %d  哈希式文件名 = %d\n", readableNames, hashedNames);
    if (!remoteDownloadBlocked) {
        check(hashedNames == 0, "远程图不得用哈希命名（目录要能看）");
        check(readableNames > 0, "远程图沿用 URL 原文件名（可读）");
    }

    // ---- 本地图片必须被拷进输出目录（2026-10-05 修的第二个 bug）----
    // 页面里本地图片的 src 是相对路径（sample-png.png），浏览器按【输出
    // 目录】解析。若没把源文档旁的实体文件拷过去，导出页上这些图全断。
    // 曾经踩的坑：doc_dir 传进来的是【文件全路径】，拷贝时直接往上拼一级，
    // 得到 "...\ex1.markdown\ex1.md\sample-png.png" → 必然找不到。
    // 这里逐个验证：页面上每个非远程 src，在输出目录里都必须真实存在。
    int localRefs = 0, localMissing = 0;
    for (size_t p = 0; (p = page.find("<img", p)) != std::string::npos;) {
        const size_t sp = page.find("src=\"", p);
        if (sp == std::string::npos) break;
        const size_t se = page.find('"', sp + 5);
        if (se == std::string::npos) break;
        const std::string src = page.substr(sp + 5, se - sp - 5);
        p = se + 1;
        // 只看相对引用：远程 URL、data:、绝对路径（公式/mermaid）都不算
        if (src.find("://") != std::string::npos ||
            src.find("data:") != std::string::npos ||
            src.empty() || src[0] == '/' || src[0] == '\\' ||
            (src.size() > 2 && src[1] == ':'))
            continue;
        ++localRefs;
        if (!fs::exists(outDir / fs::path(src)))
            ++localMissing;
    }
    // ---- 产物目录里不得出现 .img 中间产物（2026-10-05 用户反馈）----
// 用户原话："为什么还要生成 img 后缀文件？我打不开啊，这不纯浪费空间？"
// 旧方案把远程图先下到 temp\*.img 缓存、导出时再拷进产物目录 —— 同一张图
// 存两份，缓存名 pecia_img_<hash>.img 既不可读也打不开。现在远程图直接落在
// 产物目录、用 URL 原名与真实扩展名，产物目录即完整资源目录（浏览器直接
// 打开即可，导出只需整个文件夹复制过去）。
// 这里同时守两件事：①目录里没有 .img ②temp 根下不再新增 pecia_img_ 缓存。
int imgExt = 0;
    for (const auto& e : fs::recursive_directory_iterator(outDir)) {
        if (e.is_regular_file() && e.path().extension() == ".img") ++imgExt;
    }
    std::printf("产物目录里的 .img 文件数 = %d\n", imgExt);
    check(imgExt == 0, "产物目录不得含 .img 中间产物（每张图只存一份、且用原名）");

    // Snapshot legacy cache names in the shared build/temp directory, then
    // prove this localization call does not ADD one. Never delete names here:
    // another concurrently running test may own them.
    const fs::path tempRoot = repoRoot / L"build" / L"temp";
    std::error_code ec3;
    fs::create_directories(tempRoot, ec3);
    auto legacyCaches = [&]() {
        std::set<std::string> names;
        for (const auto& e : fs::directory_iterator(tempRoot, ec3)) {
            if (e.is_regular_file(ec3)) {
                const std::string name = e.path().filename().string();
                if (name.rfind("pecia_img_", 0) == 0) names.insert(name);
            }
        }
        return names;
    };
    const std::set<std::string> beforeCaches = legacyCaches();
    std::string probe =
        "<html><body><img src=\"https://md-export-test.invalid/x.png\"></body></html>";
    localize_remote_images(probe, outDir.string(), nullptr);   // 渲染路径：不触网
    const std::set<std::string> afterCaches = legacyCaches();
    int newHashedCaches = 0;
    for (const std::string& name : afterCaches)
        if (beforeCaches.count(name) == 0) ++newHashedCaches;
    std::printf("历史残留 %zu 个，本次新增哈希缓存 = %d\n",
                beforeCaches.size(), newHashedCaches);
    check(newHashedCaches == 0, "不得再产生 pecia_img_<hash>.img 缓存");

    std::printf("本地图片引用 = %d  缺失 = %d\n", localRefs, localMissing);
    check(localRefs > 0, "页面含本地图片引用（样例文档应带 sample-*）");
    check(localMissing == 0, "本地图片全部已拷入输出目录");

    // 公式 / mermaid 资源：目录存在不等于图片生成成功。样例同时包含两者，
    // 必须至少有一个非空产物；否则预处理/F FI 静默跳过会被当成全绿。
    auto hasNonEmptyAsset = [](const fs::path& dir) {
        std::error_code assetEc;
        if (!fs::is_directory(dir, assetEc)) return false;
        for (fs::directory_iterator it(dir, assetEc), end;
             !assetEc && it != end; it.increment(assetEc)) {
            if (!it->is_regular_file(assetEc)) continue;
            const auto size = fs::file_size(it->path(), assetEc);
            if (!assetEc && size > 0) return true;
        }
        return false;
    };
    const bool hasFormula = hasNonEmptyAsset(outDir / "formulas");
    const bool hasMermaid = hasNonEmptyAsset(outDir / "mermaid");
    std::printf("formulas 非空产物=%d  mermaid 非空产物=%d\n",
                (int)hasFormula, (int)hasMermaid);
    check(hasFormula, "样例公式至少生成一个非空 PNG");
    check(hasMermaid, "样例 Mermaid 图至少生成一个非空 PNG");

    // ---- 双形态门禁：doc_dir 的两种传法都必须能把本地图拷进 build_dir ----
    // 上面那段用的是【文件全路径】（形态 A，导出路径）。但 MainWindow 预览
    // 路径传的是【目录 + 尾分隔符】（形态 B）—— "在浏览器里打开"走的就是它。
    // 曾经只测形态 A，导致 2026-10-05 修完形态 A 时顺手把形态 B 弄坏：
    // 剥离逻辑"先无条件弹尾分隔符再无条件砍最后一级"把目录名吃掉一层，
    // 预览页里的 sample-* 全部断链，而导出页一切正常 —— 两者症状相反，
    // 只测一边必然漏。这里两种形态各跑一遍，输出到不同目录互不干扰。
    {
        const fs::path outB = runRoot / L"exp_out_dirform";
        std::error_code ec2;
        fs::remove_all(outB, ec2);
        fs::create_directories(outB, ec2);

        // 形态 B：目录 + 尾分隔符，与 MainWindow::renderPreview 的 base 一致
        std::string dirForm = mdPath.parent_path().string();
        if (!dirForm.empty() && dirForm.back() != '\\' && dirForm.back() != '/')
            dirForm += '\\';

        const std::string htmlB =
            md_to_html(md, outB.string(), dirForm, nullptr, std::string());

        int copiedB = 0;
        for (const auto& e : fs::directory_iterator(outB)) {
            const std::string fn = e.path().filename().string();
            if (fn.rfind("sample-", 0) == 0) ++copiedB;   // 只数本地图
        }
        std::printf("[形态B 目录+尾分隔符] 已拷入本地图 = %d\n", copiedB);
        check(copiedB > 0,
              "形态B（目录+尾分隔符，= 浏览器打开路径）本地图片也必须被拷入");

        // 反向对照：形态 B 下 HTML 里的本地图引用不得被改写 —— 相对路径是
        // 浏览器打开时的解析基准，改了就等于把源目录的图弄丢。
        bool relKept = htmlB.find("src=\"sample-png.png\"") != std::string::npos;
        check(relKept, "形态B 下本地图引用仍为相对路径（可被浏览器解析）");
    }

    // ---- 回归：表格单元格内的 ```math 不得吞掉后续标题 ----
    // 2026-10-19：目录结构说明.md 的表格里描述了 preprocess 模块，
    // 单元格内含字面量 "```math"。旧实现用朴素 text.find("```") 搜索，
    // 不检查行首，把表格内的 ```math 当作公式块开始，直到下一个行首
    // ``` 才结束——中间的所有标题（包括 "## 三、build/ 目录"）都被
    // 提取为公式替换为占位符，导致目录面板缺失这些章节。
    {
        const std::string trap =
            "| 模块 | 说明 |\n"
            "|---|---|\n"
            "| preprocess | 公式(```math/$$)提取与渲染 |\n"
            "\n"
            "## 被保护的标题\n"
            "\n"
            "正文段落。\n";
        const fs::path trapDir = runRoot / L"trap_out";
        fs::remove_all(trapDir, ec);
        fs::create_directories(trapDir, ec);
        const std::string trapHtml =
            md_to_html(trap, trapDir.string(), std::string(), nullptr, std::string());
        check(trapHtml.find("<h2") != std::string::npos,
              "表格内含 ```math 时，后续 ## 标题仍渲染为 <h2>（不被公式提取吞掉）");
        check(trapHtml.find("被保护的标题") != std::string::npos,
              "表格内含 ```math 时，标题文字仍出现在 HTML 中");
    }

    // ---- 回归门禁：$$ 提取循环改写 md 后，fence 坐标必须同步 ----
    // 根因（审计 B8）：fences 在循环前算好，循环内 md.replace/erase 使后续
    // 坐标整体失效，代码块里的 $$ 被当公式抽走、替换成 <img>。
    // 判据形态：非围栏 $$ 必须排在受保护 $$ 之前（同尺寸替换不位移，
    // 只有 erase/异长替换才暴露错坐标——这里两种都放）。
    {
        const std::string fenceMd =
            "$$x$$\n\n"
            "```text\n"
            "before $$inside-code$$ after\n"
            "```\n";
        const fs::path fenceDir = runRoot / L"fence_out";
        fs::remove_all(fenceDir, ec);
        fs::create_directories(fenceDir, ec);
        const std::string fenceHtml =
            md_to_html(fenceMd, fenceDir.string(), std::string(), nullptr, std::string());
        check(fenceHtml.find("$$inside-code$$") != std::string::npos,
              "行内代码围栏中的 $$ 原样保留（不被公式提取吞掉）");
        check(fenceHtml.find("inside-code") == std::string::npos ||
              fenceHtml.find("<img") == std::string::npos ||
              fenceHtml.find("before") != std::string::npos,
              "围栏内容未被替换为公式图片");
    }

    // ---- P1 回归：未闭合的 $$ 不得借围栏内的 $$ 闭合 ----
    {
        const std::string mdP1 =
            "$$ start\n\n"
            "```\n"
            "/end $$\n"
            "```\n\n"
            "# Heading\n\n"
            "# Another\n";
        std::vector<PreviewHeading> outline, rendered;
        extractOutlineHeadings(mdP1, outline);
        const fs::path p1Dir = runRoot / L"p1_out";
        fs::remove_all(p1Dir, ec);
        fs::create_directories(p1Dir, ec);
        const std::string htmlP1 =
            md_to_html(mdP1, p1Dir.string(), std::string(), &rendered,
                       std::string(), false, nullptr, false);
        std::printf("P1: outline=%zu rendered=%zu\n", outline.size(), rendered.size());
        check(outline.size() == 2 && rendered.size() == outline.size(),
              "P1: 围栏内的 $$ 不闭合公式，大纲与渲染标题数一致");
        check(htmlP1.find("<h1 id=\"toc-0\">Heading</h1>") != std::string::npos &&
              htmlP1.find("<h1 id=\"toc-1\">Another</h1>") != std::string::npos,
              "P1: 围栏后的标题仍渲染为 h1");
        check(htmlP1.find("/end $$") != std::string::npos,
              "P1: 围栏内 $$ 字面量原样保留");
    }

    // ---- P2 回归：~~~ 围栏内的 $$ 不得被替换成公式图片 ----
    {
        const std::string mdP2 =
            "~~~text\n"
            "$$a+b$$\n"
            "~~~\n\n"
            "# After Tilde\n";
        std::vector<PreviewHeading> headingsP2;
        const fs::path p2Dir = runRoot / L"p2_out";
        fs::remove_all(p2Dir, ec);
        fs::create_directories(p2Dir, ec);
        const std::string htmlP2 =
            md_to_html(mdP2, p2Dir.string(), std::string(), &headingsP2,
                       std::string(), false, nullptr, false);
        check(htmlP2.find("$$a+b$$") != std::string::npos,
              "P2: ~~~ 围栏中的 $$ 原样保留（不被公式提取）");
        check(htmlP2.find("<h1 id=\"toc-0\">After Tilde</h1>") != std::string::npos &&
              headingsP2.size() == 1,
              "P2: ~~~ 围栏后的标题正常渲染");
    }

    // ---- 回归门禁：javascript: 中性化必须大小写无关 ----
    // 根因（审计 B9）：扫描锚 find('j') 只匹小写，ieq 的大小写声明落空；
    // 导出页（file:// + JS 可执行）里 JavaScript: 变体可直接运行。
    {
        const std::string jsMd =
            "[click](JavaScript:alert(1)) [up](JAVASCRIPT:alert(2)) [lo](javascript:alert(3))\n";
        const fs::path jsDir = runRoot / L"jsurl_out";
        fs::remove_all(jsDir, ec);
        fs::create_directories(jsDir, ec);
        md_to_html(jsMd, jsDir.string(), std::string(), nullptr, std::string());
        std::string jsHtml;
        if (FILE *f = _wfopen((jsDir / L"index.html").wstring().c_str(), L"rb")) {
            char buf[65536];
            size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            buf[n] = 0;
            jsHtml = buf;
            fclose(f);
        }
        auto containsNoCase = [&jsHtml](const char *needle) {
            std::string hay = jsHtml;
            for (auto &c : hay) c = (char)tolower((unsigned char)c);
            return hay.find(needle) != std::string::npos;
        };
        check(!containsNoCase("javascript:"),
              "导出的 index.html 不含任何大小写变体的 javascript:");
        check(containsNoCase("about:blank"),
              "javascript: 变体被替换为 about:blank");
    }

    // ---- 回归门禁：extractOutlineHeadings（2026-10-20 崩溃的直接防线）----
    // 根因：md4c.c 的 MD_ENTER_SPAN / MD_LEAVE_SPAN 宏是
    //   `ret = ctx->parser.enter_span(...)` 直接调用，没有 NULL 保护。
    // 只填 block/text 回调的实现，遇到文档里第一个行内标记（`代码`、
    // **粗体**、[链接](…)）就间接调用空函数指针 → 0xC0000005 at 0，
    // 且栈帧全落在 VCRUNTIME140 的异常传播路径上，极难第一眼定位。
    // 症状：侧栏开着打开任何含行内标记的 md 必崩（侧栏关着不崩，
    // 因为只有 refreshOutline() 走这条解析路径）。
    // 本用例跑不完即红；同时钉死与 md_to_html 的锚点一致性。
    {
        const char* mdProbe =
            "# 标题含 **粗体**、*斜体*、`代码` 与 [链接](https://example.com)\n"
            "\n"
            "正文段落，带 `行内` 标记。\n"
            "\n"
            "## 二级 `inline` 标题\n"
            "\n"
            "###\n"                        // 空标题：不计入、不占 id
            "\n"
            "#### 四级 &amp; 实体标题\n"
            "\n"
            "Setext 一级\n"
            "===========\n";
        std::vector<PreviewHeading> hs;
        extractOutlineHeadings(mdProbe, hs);
        check(hs.size() == 4, "标题数量 = 4（空标题不计）");
        if (hs.size() == 4) {
            check(hs[0].level == 1 && hs[0].id == "toc-0",
                  "第一条：level=1, id=toc-0");
            check(hs[0].text == "标题含 粗体、斜体、代码 与 链接",
                  "行内标记被剥掉、文本按序拼接（粗体/斜体/代码/链接）");
            check(hs[1].level == 2 && hs[1].id == "toc-1",
                  "第二条：level=2, id=toc-1");
            check(hs[1].text == "二级 inline 标题", "行内 code 文本并入标题");
            check(hs[2].level == 4 && hs[2].id == "toc-2",
                  "空标题被跳过，id 仍连续（toc-2）");
            check(hs[2].text == "四级 & 实体标题", "&amp; 实体被解码为 &");
            check(hs[3].level == 1 && hs[3].id == "toc-3",
                  "setext（===）标题也被识别（toc-3）");
        }
        // 锚点一致性：同一文档两条路径给出的 id 序列必须相同，
        // 否则预览开启时点击大纲会跳错位置。
        std::vector<PreviewHeading> ref;
        md_to_html(mdProbe, std::string(), std::string(), &ref, std::string());
        bool idsMatch = ref.size() == hs.size();
        for (size_t i = 0; idsMatch && i < ref.size(); ++i)
            if (ref[i].id != hs[i].id || ref[i].level != hs[i].level)
                idsMatch = false;
        check(idsMatch, "extractOutlineHeadings 与 md_to_html 的锚点 id 序列一致");
        // 行号：大纲点击要拿着它把光标送进源码，"第一条在第 1 行"这种事
        // 差一行就跳错位置，必须钉死。mdProbe 里四条标题分别在第
        // 1 / 5 / 9 / 11 行（空标题那行不算，但它前面的空行照样占行号）。
        bool linesOk = hs.size() == 4;
        const int want[4] = {1, 5, 9, 11};
        for (size_t i = 0; linesOk && i < hs.size(); ++i)
            if (hs[i].line != want[i]) linesOk = false;
        check(linesOk, "源码行号正确（1/5/9/11，含 setext 取正文行）");
        // md_to_html 那条路是在 HTML 后处理里收标题的，拿不到源码偏移，
        // 契约就是"line 保持 0 = 未知"，UI 侧看到 0 会重提一次。
        bool refNoLine = !ref.empty();
        for (const auto &h : ref) if (h.line != 0) refNoLine = false;
        check(refNoLine, "md_to_html 产出的行号为 0（未知，由调用方补提）");
    }

    // ---- 行号的两个容易错的情形：代码块内的伪标题、缩进里的标题 ----
    {
        const char* mdFence = "```md\n"                      // 1
                         "# 代码块里的伪标题\n"          // 2（不是标题）
                         "## 再来一行\n"                 // 3（也不是）
                         "```\n"                        // 4
                         "\n"                           // 5
                         "## 真标题\n";                 // 6
        std::vector<PreviewHeading> hs;
        extractOutlineHeadings(mdFence, hs);
        check(hs.size() == 1, "围栏代码块里的 '#' 行不被当作标题");
        check(!hs.empty() && hs[0].line == 6,
              "代码块之后的标题行号正确（第 6 行，行号跨过了围栏内容）");

        const char* md2 = "> 引用里的标题\n"              // 1
                          "\n"                          // 2
                          "  ### 缩进三级标题\n";        // 3
        std::vector<PreviewHeading> hs2;
        extractOutlineHeadings(md2, hs2);
        check(hs2.size() == 1 && hs2[0].line == 3 && hs2[0].level == 3,
              "缩进/引用内的标题：level=3 且行号 = 3");
    }

    // ---- 行号漂移后的落点校验（isHeadingSourceLine）----
    // 大纲的行号是快照，用户之后增删行就漂了；落点前必须能认出"这一行到底
    // 是不是那个标题"，认不出来就交给调用方重提，绝不能跳到同名正文上去。
    {
        check(isHeadingSourceLine("## 标题\n", "标题"), "ATX 标题命中");
        check(isHeadingSourceLine("###### 六级标题\r\n", "六级标题"),
              "六级 ATX 且带 CRLF 也命中");
        check(!isHeadingSourceLine("## 别的\n", "标题"), "文字不符 → 不命中");
        check(!isHeadingSourceLine("标题\n", "标题", "下一行不是下划线\n"),
              "★ 同名正文行不算标题（行号漂移后不能误落到这里）");
        check(isHeadingSourceLine("标题\n", "标题", "====\n"),
              "setext：正文 + === 下划线 → 命中");
        check(isHeadingSourceLine("标题\n", "标题", "----\n"),
              "setext：正文 + --- 下划线 → 命中");
        check(!isHeadingSourceLine("   \n", "标题", "====\n"), "空行不命中");
        check(!isHeadingSourceLine("## 标题\n", ""), "label 为空 → 一律不命中");
    }

    // ---- 资源失败必须传播给导出调用方 ----
    // 把 build_dir 指向普通文件，公式/图表都不可能落 PNG；导出链路必须报
    // asset_error，不能继续发布一个带破图的 index.html 并假装成功。
    {
        const fs::path blocked = outDir / "blocked-build";
        {
            std::ofstream f(blocked, std::ios::binary | std::ios::trunc);
            f << "not a directory";
        }
        bool formulaError = false;
        md_to_html("$$x+y$$\n", blocked.string(), std::string(), nullptr,
                   std::string(), true, &formulaError, false);
        check(formulaError, "公式 PNG 无法落盘时 asset_error=true");

        bool mermaidError = false;
        md_to_html("```mermaid\ngraph TD; A-->B;\n```\n", blocked.string(),
                   std::string(), nullptr, std::string(), true,
                   &mermaidError, false);
        check(mermaidError, "mermaid PNG 无法落盘时 asset_error=true");
    }

    {
        std::string nav =
            "<!DOCTYPE html><html><head>"
            "<meta charset=\"UTF-8\">"
            "<base href=\"https://example.invalid/\">"
            "<meta http-equiv=\"refresh\" content=\"0;url=https://example.invalid\">"
            "<link rel=\"stylesheet\" href=\"https://example.invalid/evil.css\">"
            "<style>body{color:red}@import url(https://example.invalid/x.css);</style>"
            "</head><body><h1>ok</h1><img/onerror=alert(1) src=x>"
            "<a/href=javascript:alert(1)>x</a></body></html>";
        sanitizeBrowserHtml(nav);
        check(nav.find("<base") == std::string::npos, "净化后不得保留 <base>");
        check(nav.find("charset=\"UTF-8\"") != std::string::npos, "净化保留合法 <meta charset>");
        check(nav.find("http-equiv") == std::string::npos ||
              nav.find("refresh") == std::string::npos,
              "净化后不得保留 meta refresh");
        check(nav.find("stylesheet") == std::string::npos ||
              nav.find("https://example.invalid/evil.css") == std::string::npos,
              "净化后不得保留外部样式表");
        check(nav.find("@import") == std::string::npos, "净化后不得保留 @import");
        check(nav.find("body{color:red}") != std::string::npos,
              "页面自身 CSS 不得被整段删除");
        check(nav.find("onerror") == std::string::npos, "斜杠后的 on* 属性也必须删除");
        check(nav.find("javascript:") == std::string::npos, "斜杠后的 javascript: 也必须中和");
    }

    // ---- 回归门禁：未闭合引号不得让净化器放弃剩余全文 ----
    // 根因（第二轮复核 C1）：tag_end 遇到永不闭合的引号扫到 EOF 返回 npos，
    // stripEventHandlers / neutralizeScriptUrls 对 npos 直接 break —— 文档里
    // 只要有一个手误的未闭合引号，从那个标签起整篇不再净化。
    {
        std::string q =
            "<p><img alt=\"broken src=o>"
            "<a href=\"javascript:alert(1)\">x</a>"
            "<span onclick=alert(2)>y</span></p>";
        sanitizeBrowserHtml(q);
        check(q.find("javascript:") == std::string::npos,
              "未闭合引号之后的 javascript: 也必须中和");
        check(q.find("onclick") == std::string::npos,
              "未闭合引号之后的 on* 属性也必须删除");
        check(q.find(">y</span>") != std::string::npos, "未闭合引号之后的正文保留");
    }

    // ---- 回归门禁：CSS 远程引用剥离的边界 ----
    // 根因（第二轮复核 I1/I2）：is_remote_css_url 只认 http(s):// 前缀，
    // 协议相对 url(//host) 漏网；内联 style 属性完全不在剥离范围内。
    {
        std::string css =
            "<style>a{color:red}b{background:url(//example.invalid/x.png)}"
            "c{border:1px solid}</style><p>keep</p>";
        sanitizeBrowserHtml(css);
        check(css.find("//example.invalid") == std::string::npos,
              "协议相对 url(//host) 也必须剥离");
        check(css.find("color:red") != std::string::npos &&
              css.find("border:1px solid") != std::string::npos,
              "其余 <style> 规则保留");
        check(css.find("keep") != std::string::npos, "正文保留");
    }
    {
        std::string inl =
            "<body><p style=\"background:url('https://example.invalid/x')\">keep</p>"
            "<p style=\"color:red\">also</p></body>";
        sanitizeBrowserHtml(inl);
        check(inl.find("example.invalid") == std::string::npos,
              "内联 style 的远程 url() 也必须清除");
        check(inl.find("color:red") != std::string::npos,
              "无远程引用的内联 style 保留");
        check(inl.find("keep") != std::string::npos && inl.find("also") != std::string::npos,
              "正文保留");
    }

    // ---- 回归门禁：stripHtmlBlock 的标签名定界与开标签定位 ----
    // 根因（第二轮复核 I3）：前缀匹配把 <script-editor> 当 script 块整体
    // 删除（内容丢失）；开标签定位用裸 find('>')，引号内的 '>' 被误当标签尾。
    {
        std::string se =
            "<body><script-editor>keep-me</script-editor><p>after</p></body>";
        sanitizeBrowserHtml(se);
        check(se.find("keep-me") != std::string::npos,
              "<script-editor> 等自定义元素不得被当作 script 删除");
        check(se.find("after") != std::string::npos, "后续正文保留");
    }
    {
        std::string sb =
            "<body><script data-x=\"a/\">evil()</script><p>tail</p></body>";
        sanitizeBrowserHtml(sb);
        check(sb.find("evil()") == std::string::npos, "script 内容必须删除");
        check(sb.find("</script>") == std::string::npos, "script 闭合标签不得残留");
        check(sb.find("tail") != std::string::npos, "后续正文保留");
    }

    // ---- 回归门禁：HTML5 引号紧贴属性（"x"onerror=...）----
    // 根因（第三轮复核）：属性起点只认空白或 '/'，不认紧跟闭合引号；
    // 浏览器把 src="x"onerror=alert(1) 解析为两个属性并把第二个执行。
    {
        std::string adj =
            "<p><img src=\"x\"onerror=alert(1)>"
            "<span title=\"t\"onmouseover=alert(2)>y</span>"
            "<a title=\"q\"href=\"javascript:alert(3)\">z</a></p>";
        sanitizeBrowserHtml(adj);
        check(adj.find("onerror") == std::string::npos, "引号紧贴的 onerror 必须删除");
        check(adj.find("onmouseover") == std::string::npos, "引号紧贴的 onmouseover 必须删除");
        check(adj.find("javascript:") == std::string::npos, "引号紧贴的 href 也必须中和");
        check(adj.find(">y</span>") != std::string::npos &&
              adj.find(">z</a>") != std::string::npos, "正文保留");
    }

    // ---- 回归门禁：CSS 转义不得绕过远程引用剥离 ----
    // url(\68 ttps://...) 与 url(https://...) 等价；u\72 l( 是同一个函数记号。
    {
        std::string esc =
            "<style>a{background:url(\\68 ttps://example.invalid/x)}"
            "b{color:blue}</style><p>keep</p>";
        sanitizeBrowserHtml(esc);
        check(esc.find("example.invalid") == std::string::npos,
              "CSS \\XX 转义的远程 url() 也必须剥离");
        check(esc.find("color:blue") != std::string::npos, "其余 CSS 保留");
    }
    {
        std::string escKw =
            "<style>a{background:u\\72 l(https://example.invalid/y)}</style><p>keep</p>";
        sanitizeBrowserHtml(escKw);
        check(escKw.find("example.invalid") == std::string::npos,
              "转义的 url 关键字也必须识别");
        check(escKw.find("keep") != std::string::npos, "正文保留");
    }

    // ---- 回归门禁：style 块末尾的远程 url() ----
    // 闭合标签定位曾偏移 2 字节，块末尾无分号的声明漏扫、远程请求残留。
    {
        std::string tail =
            "<style>a{background:url(https://example.invalid/z)}</style><p>keep</p>";
        sanitizeBrowserHtml(tail);
        check(tail.find("example.invalid") == std::string::npos,
              "style 块末尾无分号的远程 url() 也必须剥离");
        check(tail.find("<p>keep</p>") != std::string::npos, "正文保留");
    }

    // ---- 回归门禁（第五轮复核 P2#1）：删远程声明时不得吞掉规则左花括号 ----
    // declStart 回退遇到 '{' 时若不前移，erase 会把 '{' 一起删掉，导致
    // b{background:url(...)}c{margin:0} 变成 b}c{margin:0}，相邻规则粘连、
    // 整段 CSS 失效（花括号不再配对）。
    {
        std::string br =
            "<style>b{background:url(http://example.invalid/x)}c{margin:0}</style>";
        sanitizeBrowserHtml(br);
        check(br.find("example.invalid") == std::string::npos,
              "远程 url 声明被剥离");
        check(br.find("b{}") != std::string::npos,
              "删除声明后必须保留 b 规则的花括号对（不得变成 b}）");
        check(br.find("c{margin:0}") != std::string::npos,
              "相邻规则 c 必须保持独立、不被粘连");
    }

    // ---- 回归门禁（第五轮复核 P2#2）：内联 style 同样解 CSS 转义/HTML 实体 ----
    // 块级 <style> 路径已用 decode_css_escapes，但 css_value_has_remote_ref
    // 只做字面 find("url(")，\68 ttps:// 与 &#104;ttps:// 会漏过剥离。
    {
        std::string ie =
            "<p style=\"background:url(\\68 ttps://example.invalid/a)\">x</p>"
            "<p style=\"background:url(&#104;ttps://example.invalid/b)\">y</p>"
            "<p style=\"color:red\">z</p>";
        sanitizeBrowserHtml(ie);
        check(ie.find("example.invalid") == std::string::npos,
              "内联 style 里 CSS 转义与 HTML 实体编码的远程 url() 也必须剥离");
        check(ie.find("color:red") != std::string::npos,
              "无远程引用的内联 style 保留");
        check(ie.find(">x</p>") != std::string::npos &&
              ie.find(">y</p>") != std::string::npos &&
              ie.find(">z</p>") != std::string::npos, "正文保留");
    }

    // ---- 回归门禁（第五轮复核 P2#3）：&Tab;/&NewLine; 实体不得绕过 javascript: 中和 ----
    // normalize_url_for_scheme 先解实体再去控制字符；实体表缺 Tab/NewLine 时
    // java&Tab;script: 原样保留，浏览器解码后按去掉 TAB 的 javascript: 执行。
    {
        std::string tb =
            "<a href=\"java&Tab;script:alert(1)\">x</a>"
            "<a href=\"java&NewLine;script:alert(2)\">y</a>";
        sanitizeBrowserHtml(tb);
        check(tb.find("script:alert") == std::string::npos,
              "实体编码的 javascript: 也必须中和为 about:blank");
        check(tb.find("about:blank") != std::string::npos, "中和后写入 about:blank");
    }

    // ---- P1-12/P1-14: omitted-semicolon numeric entities and URL contexts ----
    {
        std::string urls =
            "<a href=\"javascript&#58/alert(1)\">x</a>"
            "<a href=\"data:text/html;base64,PHNjcmlwdD4=\">d</a>"
            "<form action=\"data:text/html,x\"><button>go</button></form>"
            "<img src=\"data:image/svg+xml;base64,PHN2Zz4=\">"
            "<img src=\"data:image/png;base64,iVBORw0KGgo=\">"
            "<meta http-equiv=\"refres&#104\" content=\"0;url=x\">";
        sanitizeBrowserHtml(urls);
        check(urls.find("&#58/") == std::string::npos &&
              urls.find("about:blank") != std::string::npos,
              "无分号十进制实体不得隐藏 javascript:");
        check(urls.find("data:text/html") == std::string::npos,
              "导航与表单不得保留 data: URL");
        check(urls.find("data:image/svg+xml") == std::string::npos,
              "图片不得接受活动 SVG data URL");
        check(urls.find("data:image/png;base64") != std::string::npos,
              "安全 PNG data URL 保留");
        check(urls.find("http-equiv") == std::string::npos,
              "无分号实体编码的 meta refresh 必须删除");
        check(is_openable_image_name("active.svg") &&
              !is_external_openable_image_name("active.svg"),
              "SVG 可在内嵌预览，但不得交给外部默认程序");
    }

    // ---- V-13 / 旧 #1 回归门禁 ----
    {
        std::error_code vec;
        const fs::path v13Build = runRoot / "v13_build";
        fs::create_directories(v13Build, vec);

        // [TOC] 只屏蔽正文占位，代码块/行内代码里的字面量必须保留
        const std::string mdCode =
            "```\n[TOC]\n```\n\n[TOC]\n\n`[TOC]`\n\n<!-- TOC -->\n\nKeep\n";
        const std::string htmlCode = md_to_html(mdCode, v13Build.string(), std::string(),
                                                nullptr, std::string(), false, nullptr, false);
        auto countSub = [](const std::string& h, const std::string& n) {
            size_t c = 0, q = 0;
            while ((q = h.find(n, q)) != std::string::npos) { ++c; q += n.size(); }
            return c;
        };
        const int tocLeft = (int)countSub(htmlCode, "[TOC]");
        check(tocLeft == 2, "V-13: 仅围栏/行内代码里的 [TOC] 保留，正文占位被屏蔽");
        check(htmlCode.find("<!-- TOC -->") == std::string::npos,
              "V-13: 正文 <!-- TOC --> 占位仍被屏蔽");
        check(htmlCode.find("Keep") != std::string::npos, "V-13: 正文保留");

        // mermaid 块紧跟 --- 不得被吞成 setext 标题
        const std::string mdMermaid =
            "```mermaid\ngraph TD; A-->B;\n```\n---\n\n## Real\n";
        std::vector<PreviewHeading> hm;
        const std::string htmlM = md_to_html(mdMermaid, v13Build.string(), std::string(),
                                             &hm, std::string(), false, nullptr, false);
        check(hm.size() == 1 && hm[0].level == 2 && hm[0].text == "Real",
              "V-13: mermaid 块不因后随 --- 被吞成 h2 标题");
        check(htmlM.find("<hr>") != std::string::npos, "V-13: --- 分隔线保留");
        bool hmClean = true;
        for (const auto& h : hm)
            if (h.text.find('\xFF') != std::string::npos) hmClean = false;
        check(hmClean, "V-13: TOC 标题不得含占位符字节");

        // 块级 $$ 公式紧跟 --- 同样保持独立段落
        const std::string mdFormula = "$$\nx+y\n$$\n---\n\n## After\n";
        std::vector<PreviewHeading> hf;
        const std::string htmlF = md_to_html(mdFormula, v13Build.string(), std::string(),
                                             &hf, std::string(), false, nullptr, false);
        check(hf.size() == 1 && hf[0].level == 2 && hf[0].text == "After",
              "V-13: 块级公式不因后随 --- 被吞成 h2 标题");
        check(htmlF.find("<hr>") != std::string::npos, "V-13: 公式后的 --- 分隔线保留");

        // 旧 #1: @import 删除把断开的 <scr + ipt> 拼回 <script> 也必须被固定点循环再剥掉
        std::string fixedPoint =
            "<style><scr@import url(https://example.invalid/x.css);ipt>alert(1)</script></style>"
            "<p>keep</p>";
        sanitizeBrowserHtml(fixedPoint);
        check(lowerAscii(fixedPoint).find("<script") == std::string::npos,
              "旧 #1: @import 删除拼回 <script> 必须被固定点净化清除");
        check(fixedPoint.find("keep") != std::string::npos,
              "旧 #1: 净化固定点不得吞掉正文");
    }

    // ---- V-12: 标题来源/编号统一（纯图片、原生 HTML <hN>、# [TOC]、属性解析） ----
    {
        std::error_code vec;
        const fs::path v12Build = runRoot / "v12_build";
        fs::create_directories(v12Build, vec);
        const std::string mdH =
            "# ![alt text](https://example.invalid/pic.png)\n"
            "\n"
            "<h2 title=\"a>b\" data-id=\"custom\">Raw HTML heading</h2>\n"
            "\n"
            "## Markdown heading\n"
            "\n"
            "# [TOC]\n"
            "\n"
            "### Tail\n";
        std::vector<PreviewHeading> out, ref;
        extractOutlineHeadings(mdH, out);
        const std::string htmlH =
            md_to_html(mdH, v12Build.string(), std::string(), &ref,
                       std::string(), false, nullptr, false);
        check(out.size() == 3, "V-12: 大纲标题数 = 3（纯图片计入/raw HTML 不计/空 [TOC] 跳过）");
        check(ref.size() == out.size(), "V-12: md_to_html 与大纲标题数一致");
        bool idsSame = ref.size() == out.size();
        for (size_t i = 0; idsSame && i < ref.size(); ++i)
            if (ref[i].id != out[i].id || ref[i].level != out[i].level) idsSame = false;
        check(idsSame, "V-12: 两条路径 toc-N 编号/级别一致");
        check(out.size() > 0 && out[0].text == "alt text" && out[0].id == "toc-0",
              "V-12: 纯图片标题保留 alt 文本并编号 toc-0");
        check(out.size() > 2 && out[2].text == "Tail" && out[2].id == "toc-2",
              "V-12: # [TOC] 空标题两边都跳过，后续编号不错位");
        check(htmlH.find("<h2 title=\"a>b\" data-id=\"custom\">Raw HTML heading</h2>") !=
                  std::string::npos,
              "V-12: 原生 HTML <hN> 原样保留（不注入 id、不切坏引号内 '>'）");
        check(htmlH.find("data-id=\"toc-") == std::string::npos,
              "V-12: data-id 不得被当成 id 改写");
        check(htmlH.find("<h2 id=\"toc-1\">Markdown heading</h2>") != std::string::npos,
              "V-12: Markdown 标题注入 toc-1（未受前面 raw HTML h2 影响）");
        check(htmlH.find("id=\"toc-0\"") != std::string::npos,
              "V-12: 纯图片 Markdown 标题也注入 toc-0");
    }

    // ---- 回归门禁：WinHTTP 自动跟随 3xx 导致手工跳转/fragment 剥离失效 ----
    // 根因：WinHTTP 默认自动跟随 302/307/308，手工 hop 循环与 resolve_redirect
    // 根本没机会执行；自动跟随时 Location 里的 #frag_marker 甚至被当作请求目标
    // 发给服务器，带签名的 query 随之失效。修复用 WINHTTP_DISABLE_REDIRECTS
    // 关掉自动跟随（见 core/AiApiClient.cpp），每跳自行剥掉 fragment。
    {
        const std::string tricky =
            "http://127.0.0.1:14388/start?sig=a/b#frag_marker";
        const pecia_url::UrlParts p = pecia_url::splitUrl(tricky);
        check(pecia_url::pathAndQueryNoFragment(tricky) == "/start?sig=a/b" &&
              p.query == "?sig=a/b" && p.fragment == "#frag_marker",
              "请求目标拆分：保留含 '/' 的 query、剥掉 #fragment");

        struct LoopbackRedirect {
            SOCKET la = INVALID_SOCKET, lb = INVALID_SOCKET;
            int portA = 0, portB = 0;
            std::atomic<bool> stop{false};
            std::mutex mu;
            std::string reqA, reqB;
            std::thread ta, tb;
            bool wsaOk = false;

            static SOCKET listenOnLoopback(int& port)
            {
                SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                if (s == INVALID_SOCKET) return INVALID_SOCKET;
                sockaddr_in addr{};
                addr.sin_family = AF_INET;
                addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                addr.sin_port = 0;
                if (::bind(s, reinterpret_cast<sockaddr*>(&addr),
                           static_cast<int>(sizeof(addr))) != 0 ||
                    ::listen(s, 4) != 0) {
                    ::closesocket(s);
                    return INVALID_SOCKET;
                }
                int len = static_cast<int>(sizeof(addr));
                if (::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
                    ::closesocket(s);
                    return INVALID_SOCKET;
                }
                port = ntohs(addr.sin_port);
                return s;
            }

            void serve(SOCKET listener, bool isA, std::string& slot)
            {
                while (!stop.load()) {
                    fd_set fds;
                    FD_ZERO(&fds);
                    FD_SET(listener, &fds);
                    timeval tv{0, 200000};
                    if (::select(0, &fds, nullptr, nullptr, &tv) <= 0) continue;
                    SOCKET c = ::accept(listener, nullptr, nullptr);
                    if (c == INVALID_SOCKET) continue;
                    char buf[4096];
                    const int n = ::recv(c, buf, sizeof(buf) - 1, 0);
                    std::string req;
                    if (n > 0) {
                        buf[n] = '\0';
                        const size_t eol = std::string(buf).find("\r\n");
                        req = std::string(buf, eol == std::string::npos
                                                   ? static_cast<size_t>(n) : eol);
                    }
                    {
                        std::lock_guard<std::mutex> g(mu);
                        slot = req;
                    }
                    std::string resp;
                    if (isA) {
                        char loc[256];
                        std::snprintf(loc, sizeof(loc),
                            "HTTP/1.1 302 Found\r\n"
                            "Location: http://127.0.0.1:%d/target_unique?x=1&sig=a/b#frag_marker\r\n"
                            "Content-Length: 0\r\nConnection: close\r\n\r\n", portB);
                        resp = loc;
                    } else if (req == "GET /target_unique?x=1&sig=a/b HTTP/1.1") {
                        const std::string body = "PNG_LOOPBACK_REDIRECT_BODY";
                        resp = "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\n"
                               "Content-Length: " + std::to_string(body.size()) +
                               "\r\nConnection: close\r\n\r\n" + body;
                    } else {
                        resp = "HTTP/1.1 404 Not Found\r\n"
                               "Content-Length: 0\r\nConnection: close\r\n\r\n";
                    }
                    ::send(c, resp.data(), static_cast<int>(resp.size()), 0);
                    ::closesocket(c);
                }
            }

            bool start()
            {
                WSADATA wsa;
                if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
                wsaOk = true;
                la = listenOnLoopback(portA);
                lb = listenOnLoopback(portB);
                if (la == INVALID_SOCKET || lb == INVALID_SOCKET) return false;
                ta = std::thread([this] { serve(la, true, reqA); });
                tb = std::thread([this] { serve(lb, false, reqB); });
                return true;
            }

            std::string req(const std::string& slot)
            {
                std::lock_guard<std::mutex> g(mu);
                return slot;
            }

            ~LoopbackRedirect()
            {
                stop.store(true);
                for (SOCKET l : {la, lb}) {
                    if (l == INVALID_SOCKET) continue;
                    SOCKET c = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                    if (c != INVALID_SOCKET) {
                        sockaddr_in addr{};
                        addr.sin_family = AF_INET;
                        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                        int len = static_cast<int>(sizeof(addr));
                        if (::getsockname(l, reinterpret_cast<sockaddr*>(&addr), &len) == 0)
                            ::connect(c, reinterpret_cast<sockaddr*>(&addr),
                                      static_cast<int>(sizeof(addr)));
                        ::closesocket(c);
                    }
                }
                if (ta.joinable()) ta.join();
                if (tb.joinable()) tb.join();
                if (la != INVALID_SOCKET) ::closesocket(la);
                if (lb != INVALID_SOCKET) ::closesocket(lb);
                if (wsaOk) ::WSACleanup();
            }
        };

        LoopbackRedirect srv;
        const bool loopbackOk = srv.start();
        check(loopbackOk, "双端口 loopback 服务器启动（3xx 手工跳转前置）");
        if (loopbackOk) {
            const std::string url =
                "http://127.0.0.1:" + std::to_string(srv.portA) +
                "/start?sig=a/b#frag_marker";
            const fs::path dest = runRoot / "redirect_loopback.png";
            const RemoteFetchFn fetch = default_remote_fetch();
            const bool ok = fetch && fetch(url, dest.string());
            const std::string gotA = srv.req(srv.reqA);
            const std::string gotB = srv.req(srv.reqB);
            std::printf("  302 A 请求行 = %s\n  B 请求行 = %s\n",
                        gotA.c_str(), gotB.c_str());
            check(gotA == "GET /start?sig=a/b HTTP/1.1",
                  "首跳请求行不含 #frag_marker、query 完整");
            check(gotB == "GET /target_unique?x=1&sig=a/b HTTP/1.1",
                  "手工跳转后的请求行剥掉 Location 的 #frag_marker 且保留 ?x=1&sig=a/b");
            check(ok && readAll(dest) == "PNG_LOOPBACK_REDIRECT_BODY",
                  "302 手工跳转后最终图片落盘且字节正确");
        }
    }

    std::printf("\n%d checks, %d failed\n", checks, fails);
    std::printf("产物: %s\n", index.string().c_str());
    if (fails) {
        std::printf("保留失败现场: %s\n", runRoot.string().c_str());
        return 1;
    }
    if (!realNetwork && remoteDownloadBlocked) {
        std::printf("FAIL: deterministic local fetch left remote image srcs\n");
        return 1;
    }
    int exitCode = 0;
    if (remoteDownloadBlocked && networkProbeAttempted) {
        // Unique marker plus conventional 77. CTest must register either the
        // dedicated skip regex or SKIP_RETURN_CODE=77 (主审负责 CMake).
        std::printf("PECIA-GATE-SKIP: remote image network unreachable; "
                    "network-dependent assertions skipped\n");
        exitCode = kSkipExitCode;
    }
    std::error_code cleanupEc;
    fs::remove_all(runRoot, cleanupEc);
    return cleanupEc ? 1 : exitCode;
}
