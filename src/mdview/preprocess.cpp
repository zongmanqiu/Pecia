#include "preprocess.h"
#include "image_export.h"
#include "url_entities.h"
#include <md4c.h>
#include <md4c-html.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <cstdint>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <algorithm>
#include <atomic>
#include <set>
#include <thread>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "core/PathUtils.h"
#include "mmdr_ffi.h"
#include "ratex_ffi.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

// 预处理阶段耗时诊断（PECIA_PROFILE=1）：追加到 %TEMP%/pecia_pp_profile.log。
// 与 container.cpp 的 mdv_prof_ms 分开实现，避免 preprocess.cpp（同时也被
// 导出/测试目标使用）依赖 FLTK。
struct PpProf {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    void mark(const char* tag) const;
};
void PpProf::mark(const char* tag) const
{
    static const bool on = [] {
        const char* v = getenv("PECIA_PROFILE");
        return v && *v && *v != '0';
    }();
    if (!on) return;
    double ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    const char* tmp = getenv("TEMP");
    std::string p = std::string(tmp ? tmp : ".") + "/pecia_pp_profile.log";
    if (FILE* f = fopen(p.c_str(), "a")) {
        fprintf(f, "[pp] %-30s %9.1f ms\n", tag, ms);
        fclose(f);
    }
};

/* md4c 回调 */static void collect_html(const MD_CHAR* chunk, MD_SIZE chunk_size, void* userdata)
{
    auto* out = static_cast<std::string*>(userdata);
    out->append(chunk, chunk_size);
}

/* Emoji 简码 → Unicode 映射 */
#include <unordered_map>

/* UTF-8 -> UTF-16：本文件内所有落盘/拷贝都经它转宽，路径源字符串
   （exe 目录、文档目录）在 UI 层已按 UTF-8 生成，中文路径安全。 */
// Export/preview policy diagnostics. preprocess.cpp is also linked by the
// standalone export_e2e target without core/OpLog.cpp, so keep this sink
// self-contained. It records only a fixed reason/code, never paths or bodies.
static void imagePolicyLog(const char* reason)
{
    if (!reason) return;
    static const bool enabled = [] {
        const char* v = getenv("PECIA_IMAGE_POLICY_LOG");
        return v && *v && *v != '0';
    }();
    if (!enabled) return;
    std::fprintf(stderr, "[image-policy] %s\n", reason);
}

static std::wstring widen(const std::string& utf8)
{
    if (utf8.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &w[0], n);
    while (!w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}

// CreateDirectoryW 只建一层：build_dir 本身可能还不存在（首次预览/导出）。
// 先逐段建父目录，最后建目标；已存在时 ERROR_ALREADY_EXISTS 无副作用。
static void create_dirs_recursive(const std::string& dir)
{
    if (dir.empty()) return;
    std::wstring w = widen(dir);
    for (size_t i = 0; i < w.size(); ++i) {
        if (w[i] == L'\\' || w[i] == L'/') {
            if (i > 0) CreateDirectoryW(std::wstring(w.data(), i).c_str(), NULL);
        }
    }
    CreateDirectoryW(w.c_str(), NULL);
}

// base_font 来自字体对话框/配置，直接拼进 CSS 的单引号字符串会破坏样式表
// （引号闭合、反斜杠转义、< 提前闭合 <style>）。转义引号与反斜杠、剔除
// < > 和控制字符；字体名本身仍按原样进 CSS 转义序列。
static std::string css_font_literal(const std::string& name)
{
    std::string out;
    out.reserve(name.size());
    for (unsigned char c : name) {
        if (c == '<' || c == '>' || c < 0x20 || c == 0x7f) continue;
        if (c == '\\' || c == '\'') { out += '\\'; out += (char)c; continue; }
        out += (char)c;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Browser-copy HTML sanitizer.
// Markdown may embed raw HTML (<script>, <iframe>, on* handlers, javascript:
// URLs). The inline litehtml preview never executes scripts, so it renders
// the markup verbatim - but the index.html written for "Open in browser"
// runs under file:// in a real browser, where those elements would execute
// with local-file privileges. Sanitize only the on-disk browser copy.
// ---------------------------------------------------------------------------
static bool ieq(const std::string& hay, size_t pos, const char* needle)
{
    size_t n = 0;
    while (needle[n]) {
        if (pos + n >= hay.size()) return false;
        if (toupper((unsigned char)hay[pos + n]) != toupper((unsigned char)needle[n]))
            return false;
        ++n;
    }
    return true;
}

// HTML 属性分隔符：空白 + ASCII 控制字符。净化时只认 ' ' 会让
// <div\tonclick=...> / 换行分隔的属性/大写 ONCLICK 绕过。
static bool html_attr_sep(unsigned char c)
{
    return c <= ' ' || c == 0x7f;
}

static bool html_attr_start(unsigned char c)
{
    return html_attr_sep(c) || c == '/';
}

// 从 p 推进到属性名起点；p 必须是分隔符（'/' 也算），或者是紧跟在带引号
// 值收尾引号之后的名字首字符 —— HTML5 允许 src="x"onerror=alert(1)，不
// 要求引号与下一个属性名之间有分隔符，只查分隔符会让这种写法整体绕过
// on* 剥离和 URL 中和。
static size_t html_attr_name_begin(const std::string& html, size_t p, size_t gt)
{
    if (html_attr_start((unsigned char)html[p])) {
        while (p < gt && html_attr_start((unsigned char)html[p])) ++p;
        return p < gt ? p : std::string::npos;
    }
    if (p > 0 && (html[p - 1] == '"' || html[p - 1] == '\'') &&
        (isalnum((unsigned char)html[p]) || html[p] == '_' ||
         html[p] == '-' || html[p] == ':'))
        return p;
    return std::string::npos;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// 标签结尾：跳过引号内的 '>'。否则 title=">" onclick="..." 会把后面的
// 属性藏到标签外，按 find('>') 截断的净化就看不见它了。
//
// 引号永不闭合时（手误或恶意构造都能触发）退化到第一个 '>'，绝不返回
// npos 让调用方放弃：以前调用方拿到 npos 直接 break，从那个标签起整篇
// 文档都不再净化，一个引号就能整体绕过净化器。未闭合引号说明标签结构
// 已不可信，按第一个 '>' 截断只会把浏览器当属性文本的内容多删一层，
// 不会漏删。
static size_t tag_end(const std::string& html, size_t lt)
{
    char quote = 0;
    for (size_t i = lt + 1; i < html.size(); ++i) {
        char c = html[i];
        if (quote) { if (c == quote) quote = 0; }
        else if (c == '"' || c == '\'') quote = c;
        else if (c == '>') return i;
    }
    if (quote == 0) return std::string::npos;   // 没有 '>'，也没有未闭合引号
    for (size_t i = lt + 1; i < html.size(); ++i)
        if (html[i] == '>') return i;
    return std::string::npos;
}

// Remove one <tag ...> ... </tag> block (case-insensitive), including
// self-closing <tag .../> and unterminated opening tags.
//
// 开标签用 find_html_tag 定位（标签名后必须跟定界符）：裸前缀匹配会把
// <script-editor> 这类自定义元素连同内容整块删掉。标签尾用 tag_end：
// 裸 find('>') 会把引号内的 '>' 当标签尾，让开/闭标签的判定对不上。
static size_t find_html_tag(const std::string& html, const char* tag, size_t from);

static void stripHtmlBlock(std::string& html, const char* tag)
{
    size_t from = 0;
    while (true) {
        const size_t open = find_html_tag(html, tag, from);
        if (open == std::string::npos) return;
        const size_t gt = tag_end(html, open);
        if (gt == std::string::npos) { html.erase(open); return; }
        // Self-closing <tag .../>.
        size_t scan = gt;
        while (scan > open && (html[scan - 1] == ' ' || html[scan - 1] == '\t')) --scan;
        if (scan > open && html[scan - 1] == '/') {
            html.erase(open, gt - open + 1);
            from = open;
            continue;
        }
        // Match the closing tag (case-insensitive, delimiter-terminated).
        const std::string closeName = std::string("/") + tag;
        const size_t ce = find_html_tag(html, closeName.c_str(), gt + 1);
        if (ce == std::string::npos) {
            // Unterminated block: strip only the opening tag.
            html.erase(open, gt - open + 1);
            from = open;
            continue;
        }
        const size_t cgt = tag_end(html, ce);
        const size_t cEnd = (cgt == std::string::npos) ? html.size() : cgt + 1;
        html.erase(open, cEnd - open);
        from = open;
    }
}

// Remove on*="..." event handler attributes inside any tag.
//
// 结构化属性行走：名字 → 可选 '=' → 值（带引号整体消费 / 无引号到空白）。
// 逐字符猜测会同时踩两个坑：引号紧贴的名字（HTML5 允许 "x"onerror=...）
// 不走分隔符分支；而"引号后的名字首字符"规则用在起始引号上会把值内文本
// 误当属性。只有完整消费每个值，引号邻接才只在"真值尾"处生效。
static void stripEventHandlers(std::string& html)
{
    size_t i = 0;
    while (i < html.size()) {
        size_t lt = html.find('<', i);
        if (lt == std::string::npos) break;
        size_t gt = tag_end(html, lt);      // 引号内的 '>' 不算标签结尾
        if (gt == std::string::npos) break;
        size_t p = lt + 1;
        bool changed = false;
        while (p < gt && (isalnum((unsigned char)html[p]) || html[p] == '_' ||
                          html[p] == '-' || html[p] == ':')) ++p;   // 标签名
        while (p < gt) {
            while (p < gt && (html_attr_sep((unsigned char)html[p]) || html[p] == '/')) ++p;
            if (p >= gt) break;
            const size_t ns = p;
            while (p < gt && (isalnum((unsigned char)html[p]) || html[p] == '_' ||
                              html[p] == '-' || html[p] == ':')) ++p;
            if (p == ns) { ++p; continue; }
            const bool isOn = (p - ns > 2) &&
                              toupper((unsigned char)html[ns]) == 'O' &&
                              toupper((unsigned char)html[ns + 1]) == 'N';
            size_t eq = p;
            while (eq < gt && html_attr_sep((unsigned char)html[eq])) ++eq;
            if (eq >= gt || html[eq] != '=') continue;   // 布尔属性：只需跳过名字
            size_t v = eq + 1;
            while (v < gt && html_attr_sep((unsigned char)html[v])) ++v;
            if (v >= gt) break;
            const char quote = (html[v] == '"' || html[v] == '\'') ? html[v] : 0;
            const size_t vs = quote ? v + 1 : v;
            size_t ve;
            if (quote) {
                ve = html.find(quote, vs);
                if (ve == std::string::npos || ve > gt) break;
                ++ve;                       // 连同结尾引号一起算
            } else {
                ve = vs;
                while (ve < gt && !html_attr_sep((unsigned char)html[ve]) &&
                       html[ve] != '>') ++ve;
            }
            if (isOn) {
                html.erase(ns, ve - ns);
                changed = true;
                break;
            }
            p = ve;
        }
        if (changed) continue;      // positions shifted; re-scan from this tag
        i = gt + 1;
    }
}

// 与图片本地化共用同一套 URL 实体解码，避免 sanitizer 与下载器对同一属性
// 得出不同的 scheme/文件名结论。
static std::string decode_url_entities(const std::string& s)
{
    return pecia_url::decodeEntities(s);
}

// 归一化只用于 scheme 判定：丢空白/控制字符、解 %XX。判定结果只决定要不要
// 中和，安全 URL 的属性值原样保留 —— 相对链接/图片、带空格的文件名都不受影响。
static std::string normalize_url_for_scheme(const std::string& raw)
{
    std::string dec = decode_url_entities(raw);
    std::string out;
    out.reserve(dec.size());
    for (size_t i = 0; i < dec.size(); ++i) {
        unsigned char c = (unsigned char)dec[i];
        if (html_attr_sep(c)) continue;
        if (c == '%' && i + 2 < dec.size()) {
            int hi = hex_digit(dec[i + 1]), lo = hex_digit(dec[i + 2]);
            if (hi >= 0 && lo >= 0) { out += (char)((hi << 4) | lo); i += 2; continue; }
        }
        out += (char)c;
    }
    return out;
}

// 只在 "scheme:" 出现在开头（前面没有 / ? #）时才算 scheme：
// "./a:b.png" 这类相对文件名不能被误判成自定义协议。
static std::string url_scheme_of(const std::string& u)
{
    size_t colon = u.find(':');
    if (colon == std::string::npos || colon == 0) return {};
    for (size_t i = 0; i < colon; ++i) {
        unsigned char c = (unsigned char)u[i];
        if (!(isalnum(c) || c == '+' || c == '-' || c == '.')) return {};
    }
    if (!isalpha((unsigned char)u[0])) return {};
    std::string s = u.substr(0, colon);
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

static std::string lower_ascii(std::string s)
{
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

enum class UrlContext { Navigation, Image, Form };

static bool safe_url_scheme(const std::string& u, UrlContext context)
{
    std::string s = url_scheme_of(u);
    if (s.empty()) return true;                   // 相对路径 / 锚点 / 无 scheme
    if (s == "http" || s == "https") return true;
    if (s == "about" && u.rfind("about:blank", 0) == 0) return true;
    if (context != UrlContext::Image) {
        // Navigation and form submission have no reason to accept data:.
        // mailto/tel remain valid only for user-initiated links, not forms.
        if (context == UrlContext::Navigation && (s == "mailto" || s == "tel"))
            return true;
        return false;
    }
    if (s == "data") {
        const size_t colon = u.find(':');
        if (colon == std::string::npos || !ieq(u, colon + 1, "image/"))
            return false;
        // Active SVG is not accepted as a data image. Raster MIME types only;
        // URL-encoded SVG ("image/svg+xml") must not bypass this check.
        std::string mime = lower_ascii(u.substr(colon + 1));
        const size_t semi = mime.find(';');
        if (semi != std::string::npos) mime.resize(semi);
        static const char* const kRaster[] = {
            "image/png", "image/jpeg", "image/gif", "image/webp",
            "image/bmp", "image/x-icon", "image/vnd.microsoft.icon",
            "image/avif"
        };
        for (const char* allowed : kRaster)
            if (mime == allowed) return true;
        return false;
    }
    // mailto/tel/file and unknown protocols never load as image resources.
    return false;
}

static bool is_url_attr(const std::string& name)
{
    return name == "href" || name == "src" || name == "action" ||
           name == "formaction" || name == "poster" || name == "background" ||
           name == "cite" || name == "longdesc" || name == "data" ||
           name == "xlink:href";
}

static UrlContext url_context_for_attr(const std::string& tag, const std::string& name)
{
    if (name == "action" || name == "formaction") return UrlContext::Form;
    if (name == "src" || name == "poster" || name == "background")
        return UrlContext::Image;
    // <a href>, <area href>, <link href> etc. are navigation. For <link> the
    // rel=stylesheet path is removed separately; data: is still unnecessary.
    (void)tag;
    return UrlContext::Navigation;
}

// Neutralize script-bearing URLs in href/src/... (scheme whitelist after
// entity decoding + normalization). 只改属性值，安全链接与图片原样保留。
static void neutralizeScriptUrls(std::string& html)
{
    size_t i = 0;
    while (i < html.size()) {
        size_t lt = html.find('<', i);
        if (lt == std::string::npos) break;
        size_t gt = tag_end(html, lt);
        if (gt == std::string::npos) break;
        size_t p = lt + 1;
        const size_t tagNs = p;
        while (p < gt && (isalnum((unsigned char)html[p]) || html[p] == '_' ||
                          html[p] == '-' || html[p] == ':')) ++p;
        const std::string tagName = lower_ascii(html.substr(tagNs, p - tagNs));
        bool changed = false;
        while (p < gt) {
            const size_t ns = html_attr_name_begin(html, p, gt);
            if (ns == std::string::npos) { ++p; continue; }
            size_t ne = ns;
            while (ne < gt && (isalnum((unsigned char)html[ne]) || html[ne] == '_' ||
                               html[ne] == '-' || html[ne] == ':')) ++ne;
            if (ne == ns) { ++p; continue; }
            std::string name = html.substr(ns, ne - ns);
            for (char& c : name) c = (char)tolower((unsigned char)c);
            size_t eq = ne;
            while (eq < gt && html_attr_sep((unsigned char)html[eq])) ++eq;
            if (eq >= gt || html[eq] != '=') { p = ne; continue; }
            size_t v = eq + 1;
            while (v < gt && html_attr_sep((unsigned char)html[v])) ++v;
            if (v >= gt) break;
            char quote = (html[v] == '"' || html[v] == '\'') ? html[v] : 0;
            size_t vs, ve;
            if (quote) {
                vs = v + 1;
                ve = html.find(quote, vs);
                if (ve == std::string::npos || ve > gt) break;
            } else {
                vs = v;
                ve = vs;
                while (ve < gt && !html_attr_sep((unsigned char)html[ve])) ++ve;
            }
            if (is_url_attr(name)) {
                std::string norm = normalize_url_for_scheme(html.substr(vs, ve - vs));
                if (!safe_url_scheme(norm, url_context_for_attr(tagName, name))) {
                    const size_t oldLen = ve - vs;
                    html.replace(vs, oldLen, "about:blank");
                    gt = gt - oldLen + 11;         // 替换后标签尾随长度缩短
                    p = vs + 11;                   // 从替换末尾继续
                    changed = true;
                    continue;
                }
            }
            p = quote ? ve + 1 : ve;
        }
        if (changed) continue;      // 边界变了，从当前标签重新扫
        i = gt + 1;
    }
}

/* URL 百分号解码（与 container.cpp 的 url_decode 同语义）：
   md4c-html 对 src 里的非 ASCII 字节输出 %XX，磁盘文件名是解码后的原文。 */
static std::string url_decode(const std::string& s)
{
    if (s.find('%') == std::string::npos) return s;
    auto hexval = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int hi = hexval(s[i + 1]), lo = hexval(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

static bool html_tag_delimiter(unsigned char c)
{
    return html_attr_sep(c) || c == '>' || c == '/';
}

static size_t find_html_tag(const std::string& html, const char* tag, size_t from)
{
    const size_t tagLen = strlen(tag);
    size_t i = from;
    while ((i = html.find('<', i)) != std::string::npos) {
        const size_t nameEnd = i + 1 + tagLen;
        if (ieq(html, i + 1, tag) &&
            (nameEnd >= html.size() || html_tag_delimiter((unsigned char)html[nameEnd])))
            return i;
        ++i;
    }
    return std::string::npos;
}

struct HtmlImageSource {
    size_t lt = 0;
    size_t srcBegin = 0;
    size_t srcEnd = 0;
    std::string raw;
};

// Walk actual IMG attributes instead of searching for "<img" then the next
// literal src=": alt="src=..." and other tags' text cannot be mistaken for it.
static std::vector<HtmlImageSource> collect_img_sources(const std::string& html)
{
    std::vector<HtmlImageSource> out;
    size_t from = 0;
    while (true) {
        const size_t lt = find_html_tag(html, "img", from);
        if (lt == std::string::npos) break;
        const size_t gt = tag_end(html, lt);
        if (gt == std::string::npos) break;
        size_t p = lt + 4;
        while (p < gt) {
            const size_t ns = html_attr_name_begin(html, p, gt);
            if (ns == std::string::npos) { ++p; continue; }
            size_t ne = ns;
            while (ne < gt && (isalnum((unsigned char)html[ne]) || html[ne] == '_' ||
                               html[ne] == '-' || html[ne] == ':')) ++ne;
            if (ne == ns) { ++p; continue; }
            const bool isSrc = lower_ascii(html.substr(ns, ne - ns)) == "src";
            size_t eq = ne;
            while (eq < gt && html_attr_sep((unsigned char)html[eq])) ++eq;
            if (eq >= gt || html[eq] != '=') { p = ne; continue; }
            size_t v = eq + 1;
            while (v < gt && html_attr_sep((unsigned char)html[v])) ++v;
            if (v >= gt) break;
            const char quote = (html[v] == '"' || html[v] == '\'') ? html[v] : 0;
            const size_t vs = quote ? v + 1 : v;
            size_t ve = vs;
            if (quote) {
                while (ve < gt && html[ve] != quote) ++ve;
                if (ve >= gt) break;
                p = ve + 1;
            } else {
                while (ve < gt && !html_attr_sep((unsigned char)html[ve]) &&
                       html[ve] != '>') ++ve;
                p = ve;
            }
            if (isSrc && ve > vs)
                out.push_back({lt, vs, ve, html.substr(vs, ve - vs)});
        }
        from = gt + 1;
    }
    return out;
}

static bool local_image_extension(const std::string& path)
{
    const size_t slash = path.find_last_of("/\\");
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
        return false;
    std::string ext = lower_ascii(path.substr(dot));
    return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".gif" ||
           ext == ".webp" || ext == ".bmp" || ext == ".ico" || ext == ".avif" ||
           ext == ".svg";
}

// Verify a few unambiguous signatures so a predictable .env renamed to .png
// is not copied merely because its extension looks like an image. SVG is XML
// text and gets a separate conservative marker check.
static bool looks_like_image_file(const std::wstring& path, const std::string& ext)
{
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    unsigned char buf[512]{};
    DWORD got = 0;
    const bool read = ReadFile(file, buf, sizeof(buf), &got, nullptr) != 0;
    CloseHandle(file);
    if (!read || got < 4) return false;
    auto bytes = [&](std::initializer_list<unsigned char> sig, size_t off = 0) {
        if (off + sig.size() > got) return false;
        size_t i = 0;
        for (unsigned char c : sig) if (buf[off + i++] != c) return false;
        return true;
    };
    if (ext == ".png") return bytes({0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a});
    if (ext == ".jpg" || ext == ".jpeg") return bytes({0xff, 0xd8, 0xff});
    if (ext == ".gif") return bytes({'G', 'I', 'F', '8', '7', 'a'}) ||
                              bytes({'G', 'I', 'F', '8', '9', 'a'});
    if (ext == ".webp") return bytes({'R', 'I', 'F', 'F'}) &&
                              got >= 12 && bytes({'W', 'E', 'B', 'P'}, 8);
    if (ext == ".bmp") return bytes({'B', 'M'});
    if (ext == ".ico") return bytes({0, 0, 1, 0});
    if (ext == ".avif") return got >= 12 && bytes({'f', 't', 'y', 'p'}, 4);
    if (ext == ".svg") {
        std::string head((const char*)buf, got);
        for (char& c : head) c = (char)tolower((unsigned char)c);
        return head.find("<svg") != std::string::npos ||
               (head.find("<?xml") != std::string::npos &&
                head.find("<svg") != std::string::npos);
    }
    return false;
}

static std::string trim_ascii(std::string s)
{
    size_t b = 0;
    while (b < s.size() && html_attr_sep((unsigned char)s[b])) ++b;
    size_t e = s.size();
    while (e > b && html_attr_sep((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}

static bool get_html_tag_attribute(const std::string& html, size_t lt, size_t gt,
                                   const char* name, std::string& value)
{
    const size_t nameLen = strlen(name);
    size_t p = lt + 1;
    while (p < gt && (isalnum((unsigned char)html[p]) || html[p] == '_' ||
                      html[p] == '-' || html[p] == ':')) ++p;   // 标签名
    while (p < gt) {
        const size_t ns = html_attr_name_begin(html, p, gt);
        if (ns == std::string::npos) { ++p; continue; }
        size_t ne = ns;
        while (ne < gt && (isalnum((unsigned char)html[ne]) || html[ne] == '_' ||
                           html[ne] == '-' || html[ne] == ':')) ++ne;
        if (ne == ns) { ++p; continue; }
        const bool match =
            (ne - ns == nameLen) && lower_ascii(html.substr(ns, ne - ns)) == name;
        size_t eq = ne;
        while (eq < gt && html_attr_sep((unsigned char)html[eq])) ++eq;
        if (eq >= gt || html[eq] != '=') { p = ne; continue; }   // 布尔属性
        size_t v = eq + 1;
        while (v < gt && html_attr_sep((unsigned char)html[v])) ++v;
        if (v >= gt) break;
        const char quote = (html[v] == '"' || html[v] == '\'') ? html[v] : 0;
        const size_t vs = quote ? v + 1 : v;
        size_t ve;
        if (quote) {
            ve = html.find(quote, vs);
            if (ve == std::string::npos || ve > gt) return false;
            p = ve + 1;
        } else {
            ve = vs;
            while (ve < gt && !html_attr_sep((unsigned char)html[ve]) && html[ve] != '>')
                ++ve;
            p = ve;
        }
        if (match) {
            value = trim_ascii(html.substr(vs, ve - vs));
            return true;
        }
    }
    return false;
}

static void remove_html_void_tag(std::string& html, const char* tag)
{
    size_t p = 0;
    while (true) {
        const size_t lt = find_html_tag(html, tag, p);
        if (lt == std::string::npos) return;
        const size_t gt = tag_end(html, lt);
        if (gt == std::string::npos) {
            html.erase(lt);
            return;
        }
        html.erase(lt, gt - lt + 1);
        p = lt;
    }
}

static void remove_meta_refresh(std::string& html)
{
    size_t p = 0;
    while (true) {
        const size_t lt = find_html_tag(html, "meta", p);
        if (lt == std::string::npos) return;
        const size_t gt = tag_end(html, lt);
        if (gt == std::string::npos) return;
        std::string equiv;
        if (get_html_tag_attribute(html, lt, gt, "http-equiv", equiv)) {
            equiv = decode_url_entities(equiv);
            for (char& c : equiv)
                if (html_attr_sep((unsigned char)c)) c = ' ';
        }
        if (lower_ascii(trim_ascii(equiv)) == "refresh") {
            html.erase(lt, gt - lt + 1);
            p = lt;
        } else {
            p = gt + 1;
        }
    }
}

// CSS 反斜杠转义解码：\XX（1-6 位十六进制，可带一个尾随空白）与 \c。
// 只用于远程引用判定：url(\68 ttps://...) 在浏览器里就是 url(https://...)，
// 不解码的话 scheme 判定永远看不见它。安全 URL 与页面 CSS 原样保留。
static std::string decode_css_escapes(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] != '\\' || i + 1 >= s.size()) { out += s[i++]; continue; }
        size_t j = i + 1;
        int cp = 0;
        size_t digits = 0;
        while (j < s.size() && digits < 6 && hex_digit(s[j]) >= 0) {
            cp = cp * 16 + hex_digit(s[j]);
            ++j;
            ++digits;
        }
        if (digits > 0) {
            if (j < s.size() && html_attr_sep((unsigned char)s[j])) ++j;
            out += (cp > 0 && cp < 0x80) ? (char)cp : '\x01';
            i = j;
        } else {
            out += s[i + 1];
            i += 2;
        }
    }
    return out;
}

// 在 [from,to) 里找 CSS 标识符 ident（大小写不敏感；标识符内部允许 \XX
// 转义：u\72 l( 与 url( 是同一个函数记号，只做字面匹配会漏）。返回起点，
// *after 为标识符结束位置。
static size_t find_css_ident(const std::string& html, const char* ident,
                             size_t from, size_t to, size_t* after)
{
    const size_t n = strlen(ident);
    if (n == 0) return std::string::npos;
    for (size_t i = from; i < to; ++i) {
        size_t j = i;
        size_t k = 0;
        while (k < n && j < to) {
            char c;
            size_t next;
            if (html[j] == '\\') {
                if (j + 1 >= to) break;
                size_t h = j + 1;
                int cp = 0;
                size_t digits = 0;
                while (h < to && digits < 6 && hex_digit(html[h]) >= 0) {
                    cp = cp * 16 + hex_digit(html[h]);
                    ++h;
                    ++digits;
                }
                if (digits > 0) {
                    if (h < to && html_attr_sep((unsigned char)html[h])) ++h;
                    c = (cp > 0 && cp < 0x80) ? (char)cp : '\x01';
                    next = h;
                } else {
                    c = html[j + 1];
                    next = j + 2;
                }
            } else {
                c = html[j];
                next = j + 1;
            }
            if (tolower((unsigned char)c) != ident[k]) break;
            j = next;
            ++k;
        }
        if (k == n) { if (after) *after = j; return i; }
    }
    return std::string::npos;
}

static bool is_remote_css_url(const std::string& url)
{
    const std::string lower = lower_ascii(trim_ascii(url));
    return lower.rfind("http://", 0) == 0 || lower.rfind("https://", 0) == 0 ||
           lower.rfind("//", 0) == 0;   // 协议相对 url(//host)：file:// 里同样发出远程请求
}

// 内联 style 属性值里是否含远程引用（@import 或 url(远程地址)）。
// 与块级 <style> 路径同口径：关键字允许 CSS 反斜杠转义（u\72 l(、@\69 mport），
// 地址允许 CSS \XX 转义与 HTML 实体编码（\68 ttps://、&#104;ttps://）。
static bool css_value_has_remote_ref(const std::string& value)
{
    // 解码两轮：HTML 实体先于 CSS 解析（与浏览器一致），这样 &#92;68 之类
    // 混合编码解出反斜杠后还能被 CSS 解码继续处理，不留下绕过缝隙。
    const std::string decoded =
        decode_css_escapes(decode_url_entities(value));
    const std::string lower = lower_ascii(decoded);
    size_t imp = 0;
    if ((imp = lower.find("@import")) != std::string::npos) {
        (void)imp;
        return true;
    }
    // 关键字本体也允许转义：@\69 mport 解码后已是 @import，上面的 find 覆盖。
    size_t p = 0;
    while ((p = lower.find("url(", p)) != std::string::npos) {
        size_t q = p + 4;
        while (q < lower.size() && html_attr_sep((unsigned char)lower[q])) ++q;
        const char quote = (q < lower.size() && (lower[q] == '"' || lower[q] == '\''))
                               ? lower[q++] : 0;
        const size_t vs = q;
        size_t ve = q;
        while (ve < lower.size()) {
            if (quote && lower[ve] == quote) break;
            if (!quote && lower[ve] == ')') break;
            ++ve;
        }
        if (is_remote_css_url(lower.substr(vs, ve - vs))) return true;
        p = ve;
    }
    return false;
}

// 内联 style 属性（style="..."）里的远程引用：file:// 页面会照单全收。
// 属性值内的声明边界与 <style> 块不同（引号收尾、没有 '}'），不能复用
// 块级剥离 —— 命中远程引用时整条 style 属性删掉，宁可多删。
static void strip_remote_inline_styles(std::string& html)
{
    size_t i = 0;
    while (i < html.size()) {
        const size_t lt = html.find('<', i);
        if (lt == std::string::npos) return;
        size_t gt = tag_end(html, lt);
        if (gt == std::string::npos) return;
        size_t p = lt + 1;
        bool removed = false;
        while (p < gt) {
            const size_t ns = html_attr_name_begin(html, p, gt);
            if (ns == std::string::npos) { ++p; continue; }
            size_t ne = ns;
            while (ne < gt && (isalnum((unsigned char)html[ne]) || html[ne] == '_' ||
                               html[ne] == '-' || html[ne] == ':')) ++ne;
            if (ne == ns) { ++p; continue; }
            const std::string name = lower_ascii(html.substr(ns, ne - ns));
            size_t eq = ne;
            while (eq < gt && html_attr_sep((unsigned char)html[eq])) ++eq;
            if (eq >= gt || html[eq] != '=') { p = ne; continue; }
            size_t v = eq + 1;
            while (v < gt && html_attr_sep((unsigned char)html[v])) ++v;
            if (v >= gt) break;
            const char quote = (html[v] == '"' || html[v] == '\'') ? html[v] : 0;
            size_t vs, ve;
            if (quote) {
                vs = v + 1;
                ve = html.find(quote, vs);
                if (ve == std::string::npos || ve > gt) break;
            } else {
                vs = v;
                ve = vs;
                while (ve < gt && !html_attr_sep((unsigned char)html[ve])) ++ve;
            }
            if (name == "style" &&
                css_value_has_remote_ref(html.substr(vs, ve - vs))) {
                html.erase(ns, (quote ? ve + 1 : ve) - ns);
                removed = true;
                break;
            }
            p = quote ? ve + 1 : ve;
        }
        if (removed) continue;      // 属性被删，边界变了，从当前标签重扫
        i = gt + 1;
    }
}

static void strip_remote_style_references(std::string& html)
{
    size_t tagPos = 0;
    while ((tagPos = find_html_tag(html, "style", tagPos)) != std::string::npos) {
        const size_t openEnd = tag_end(html, tagPos);
        if (openEnd == std::string::npos) return;
        const size_t blockStart = openEnd + 1;
        const size_t closePos = find_html_tag(html, "/style", blockStart);
        size_t blockEnd = closePos == std::string::npos ? html.size() : closePos;
        if (blockEnd < blockStart) blockEnd = blockStart;

        size_t pos = blockStart;
        while (pos < blockEnd) {
            const size_t at = html.find('@', pos);
            if (at == std::string::npos || at >= blockEnd) break;
            size_t after = 0;
            // @import 的标识符同样允许转义（@\69 mport）。
            if (find_css_ident(html, "import", at + 1, blockEnd, &after) != at + 1) {
                pos = at + 1;
                continue;
            }
            char quote = 0;
            size_t ruleEnd = after;
            for (; ruleEnd < blockEnd; ++ruleEnd) {
                if (quote) {
                    if (html[ruleEnd] == quote) quote = 0;
                } else if (html[ruleEnd] == '"' || html[ruleEnd] == '\'') {
                    quote = html[ruleEnd];
                } else if (html[ruleEnd] == ';') {
                    ++ruleEnd;
                    break;
                }
            }
            html.erase(at, ruleEnd - at);
            blockEnd -= ruleEnd - at;
            pos = at;
        }

        pos = blockStart;
        while (pos < blockEnd) {
            size_t after = 0;
            const size_t url = find_css_ident(html, "url", pos, blockEnd, &after);
            if (url == std::string::npos) break;
            size_t q = after;
            while (q < blockEnd && html_attr_sep((unsigned char)html[q])) ++q;
            if (q >= blockEnd || html[q] != '(') { pos = after; continue; }
            ++q;
            while (q < blockEnd && html_attr_sep((unsigned char)html[q])) ++q;
            const char quote = (q < blockEnd && (html[q] == '"' || html[q] == '\'')) ? html[q++] : 0;
            const size_t valueStart = q;
            size_t valueEnd = q;
            while (valueEnd < blockEnd) {
                if (quote && html[valueEnd] == quote) break;
                if (!quote && html[valueEnd] == ')') break;
                ++valueEnd;
            }
            // 转义解码后再判 scheme：url(\68 ttps://...) 与字面写法等价。
            if (valueEnd >= blockEnd ||
                !is_remote_css_url(decode_css_escapes(
                    html.substr(valueStart, valueEnd - valueStart)))) {
                pos = after;
                continue;
            }

            size_t close = valueEnd;
            while (close < blockEnd && html[close] != ')') ++close;
            size_t declEnd = close + 1;
            while (declEnd < blockEnd && html[declEnd] != ';' && html[declEnd] != '}') ++declEnd;
            if (declEnd < blockEnd && html[declEnd] == ';') ++declEnd;

            size_t declStart = url;
            while (declStart > blockStart) {
                --declStart;
                if (html[declStart] == ';' || html[declStart] == '{') {
                    // 分隔符本身保留：只删声明体。尤其 '{' 不能一起删，
                    // 否则 b{background:url(...)}c{...} 变成 b}c{...}，规则粘连。
                    ++declStart;
                    break;
                }
            }
            html.erase(declStart, declEnd - declStart);
            blockEnd -= declEnd - declStart;
            pos = declStart;
        }
        tagPos = blockEnd;
    }
}

void sanitizeBrowserHtml(std::string& html)
{
    // 旧 #1: 单次按固定顺序净化存在「删除拼接复活」向量 —— 先剥 <script>
    // 后删 CSS @import/远程 url() 时，删掉的片段可能把原本被拆开的
    // <scr + ipt> 重新拼成 <script>，而后面不再复查 script；反过来按其它
    // 顺序也可能有别的组合向量（属性改写同样会改变标签文本）。因此迭代
    // 净化到字符串不再变化（固定点）才退出，正常文档一轮即稳定，上限 8 轮
    // 兜底防止任何意外振荡。
    for (int round = 0; round < 8; ++round)
    {
        const std::string before = html;
        stripHtmlBlock(html, "script");
        stripHtmlBlock(html, "iframe");
        stripHtmlBlock(html, "object");
        stripHtmlBlock(html, "embed");
        stripHtmlBlock(html, "frame");
        remove_html_void_tag(html, "base");
        remove_html_void_tag(html, "link");
        remove_meta_refresh(html);
        strip_remote_style_references(html);
        strip_remote_inline_styles(html);
        stripEventHandlers(html);
        neutralizeScriptUrls(html);
        if (html == before) break;
    }
}

static const std::unordered_map<std::string, std::string>& emoji_map()
{
    static const std::unordered_map<std::string, std::string> m = {
        {":smile:", "\xF0\x9F\x98\x8A"}, {":smiley:", "\xF0\x9F\x98\x83"},
        {":laughing:", "\xF0\x9F\x98\x86"}, {":wink:", "\xF0\x9F\x98\x89"},
        {":blush:", "\xF0\x9F\x98\x8A"}, {":heart_eyes:", "\xF0\x9F\x98\x8D"},
        {":kissing_heart:", "\xF0\x9F\x98\x98"}, {":sob:", "\xF0\x9F\x98\xAD"},
        {":cry:", "\xF0\x9F\x98\xA2"}, {":angry:", "\xF0\x9F\x98\xA0"},
        {":joy:", "\xF0\x9F\x98\x82"}, {":sweat:", "\xF0\x9F\x98\x85"},
        {":disappointed:", "\xF0\x9F\x98\x9E"}, {":sleeping:", "\xF0\x9F\x98\xB4"},
        {":worried:", "\xF0\x9F\x98\x9F"}, {":frowning:", "\xF0\x9F\x98\xA6"},
        {":expressionless:", "\xF0\x9F\x98\x91"}, {":sweat_smile:", "\xF0\x9F\x98\x85"},
        {":stuck_out_tongue:", "\xF0\x9F\x98\x9B"}, {":sunglasses:", "\xF0\x9F\x98\x8E"},
        {":heart:", "\xE2\x9D\xA4"}, {":yellow_heart:", "\xF0\x9F\x92\x9B"},
        {":blue_heart:", "\xF0\x9F\x92\x99"}, {":purple_heart:", "\xF0\x9F\x92\x9C"},
        {":green_heart:", "\xF0\x9F\x92\x9A"}, {":broken_heart:", "\xF0\x9F\x92\x94"},
        {":two_hearts:", "\xF0\x9F\x92\x95"}, {":sparkles:", "\xE2\x9C\xA8"},
        {":star:", "\xE2\xAD\x90"}, {":star2:", "\xF0\x9F\x8C\x9F"},
        {":fire:", "\xF0\x9F\x94\xA5"}, {":zap:", "\xE2\x9A\xA1"},
        {":+1:", "\xF0\x9F\x91\x8D"}, {":-1:", "\xF0\x9F\x91\x8E"},
        {":ok_hand:", "\xF0\x9F\x91\x8C"}, {":wave:", "\xF0\x9F\x91\x8B"},
        {":clap:", "\xF0\x9F\x91\x8F"}, {":muscle:", "\xF0\x9F\x92\xAA"},
        {":pray:", "\xF0\x9F\x99\x8F"}, {":point_up:", "\xF0\x9F\x91\x86"},
        {":point_down:", "\xF0\x9F\x91\x87"}, {":thumbsup:", "\xF0\x9F\x91\x8D"},
        {":thumbsdown:", "\xF0\x9F\x91\x8E"}, {":tada:", "\xF0\x9F\x8E\x89"},
        {":confetti:", "\xF0\x9F\x8E\x8A"}, {":balloon:", "\xF0\x9F\x8E\x88"},
        {":gift:", "\xF0\x9F\x8E\x81"}, {":cake:", "\xF0\x9F\x8E\x82"},
        {":beers:", "\xF0\x9F\x8D\xBB"}, {":beer:", "\xF0\x9F\x8D\xBA"},
        {":coffee:", "\xE2\x98\x95"}, {":tea:", "\xF0\x9F\x8D\xB5"},
        {":pizza:", "\xF0\x9F\x8D\x95"}, {":hamburger:", "\xF0\x9F\x8D\x94"},
        {":fries:", "\xF0\x9F\x8D\x9F"}, {":apple:", "\xF0\x9F\x8D\x8E"},
        {":rocket:", "\xF0\x9F\x9A\x80"}, {":airplane:", "\xE2\x9C\x88"},
        {":car:", "\xF0\x9F\x9A\x97"}, {":bus:", "\xF0\x9F\x9A\x8C"},
        {":train:", "\xF0\x9F\x9A\x84"}, {":bike:", "\xF0\x9F\x9A\xB2"},
        {":check:", "\xE2\x9C\x85"}, {":x:", "\xE2\x9D\x8C"},
        {":warning:", "\xE2\x9A\xA0"}, {":no_entry:", "\xF0\x9F\x9A\xAB"},
        {":100:", "\xF0\x9F\x92\xAF"}, {":chart:", "\xF0\x9F\x93\x8A"},
        {":book:", "\xF0\x9F\x93\x96"}, {":email:", "\xE2\x9C\x89"},
        {":phone:", "\xE2\x98\x8E"}, {":computer:", "\xF0\x9F\x92\xBB"},
        {":clock:", "\xF0\x9F\x95\x90"}, {":calendar:", "\xF0\x9F\x93\x85"},
        {":memo:", "\xF0\x9F\x93\x9D"}, {":pushpin:", "\xF0\x9F\x93\x8C"},
        {":link:", "\xF0\x9F\x94\x97"}, {":mag:", "\xF0\x9F\x94\x8D"},
        {":bulb:", "\xF0\x9F\x92\xA1"}, {":wrench:", "\xF0\x9F\x94\xA7"},
        {":lock:", "\xF0\x9F\x94\x92"}, {":unlock:", "\xF0\x9F\x94\x93"},
        {":key:", "\xF0\x9F\x94\x91"}, {":bell:", "\xF0\x9F\x94\x94"},
        {":dog:", "\xF0\x9F\x90\xB6"}, {":cat:", "\xF0\x9F\x90\xB1"},
        {":mouse:", "\xF0\x9F\x90\xAD"}, {":rabbit:", "\xF0\x9F\x90\xB0"},
        {":frog:", "\xF0\x9F\x90\xB8"}, {":panda:", "\xF0\x9F\x90\xBC"},
        {":monkey:", "\xF0\x9F\x90\xB5"}, {":snake:", "\xF0\x9F\x90\x8D"},
        {":sunny:", "\xE2\x98\x80"}, {":rainbow:", "\xF0\x9F\x8C\x88"},
        {":cloud:", "\xE2\x98\x81"}, {":snowflake:", "\xE2\x9D\x84"},
        {":moon:", "\xF0\x9F\x8C\x99"}, {":earth:", "\xF0\x9F\x8C\x8D"},
        {":jp:", "\xF0\x9F\x87\xAF\xF0\x9F\x87\xB5"}, {":us:", "\xF0\x9F\x87\xBA\xF0\x9F\x87\xB8"},
        {":cn:", "\xF0\x9F\x87\xA8\xF0\x9F\x87\xB3"}, {":kr:", "\xF0\x9F\x87\xB0\xF0\x9F\x87\xB7"},
    };
    return m;
}

// True if pos is at the start of a line (only whitespace between the
// preceding newline and pos, or pos == 0). Markdown code fences must
// start at the beginning of a line — a "```" inside a table cell or
// inline code span is not a fence and must not be treated as one.
static bool is_at_line_start(const std::string& text, size_t pos)
{
    size_t p = pos;
    while (p > 0) {
        char c = text[p - 1];
        if (c == '\n') return true;
        if (c != ' ' && c != '\t') return false;
        --p;
    }
    return true;
}

// Fenced code-block ranges ("```" ... "```" or "~~~" ... "~~~", including the
// fences). Content inside these must be treated as literal: emoji shorthand and
// $$ formulas should NOT be substituted there (it would corrupt code samples).
// Only fences at line start count (CommonMark: up to 3 spaces indent).
static std::vector<std::pair<size_t, size_t>> find_fenced_ranges(const std::string& text)
{
    std::vector<std::pair<size_t, size_t>> ranges;
    size_t i = 0;
    while (i < text.size()) {
        const char ch = text[i];
        if (ch != '`' && ch != '~') { ++i; continue; }
        size_t openEnd = i;
        while (openEnd < text.size() && text[openEnd] == ch) ++openEnd;
        const size_t openLen = openEnd - i;
        if (openLen < 3 || !is_at_line_start(text, i)) { i = openEnd; continue; }
        // closing fence: same char, at least as long, at line start
        size_t close = std::string::npos, closeEnd = std::string::npos;
        size_t j = openEnd;
        while (j < text.size()) {
            if (text[j] != ch) { ++j; continue; }
            size_t runEnd = j;
            while (runEnd < text.size() && text[runEnd] == ch) ++runEnd;
            if (runEnd - j >= openLen && is_at_line_start(text, j)) {
                close = j; closeEnd = runEnd; break;
            }
            j = runEnd;
        }
        if (close == std::string::npos) break;   // unterminated fence: ignore rest
        ranges.push_back({i, closeEnd});         // inclusive of closing fence
        i = closeEnd;
    }
    return ranges;
}

// True if pos falls inside any fenced code-range (or before i's next range).
//
// Ranges are produced in ascending, non-overlapping order by
// find_fenced_ranges(), so this is a binary search. It used to be a linear
// scan, and both call sites invoke it once per scanned position (every ':'
// candidate, every "$$"): with ~1800 fenced blocks in a 1 MB document that is
// ~10^9 range comparisons, which alone accounted for 6 s of the preview's
// preprocess stage.
static bool in_any_fence(const std::vector<std::pair<size_t, size_t>>& r,
                         size_t pos)
{
    size_t lo = 0, hi = r.size();
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (pos < r[mid].first)      hi = mid;
        else if (pos >= r[mid].second) lo = mid + 1;
        else                         return true;
    }
    return false;
}

// Start of the first fenced range after pos (npos if none). Used to keep a
// $$ formula from closing on a fence line or spanning across a code block.
static size_t next_fence_start(const std::vector<std::pair<size_t, size_t>>& r,
                               size_t pos)
{
    size_t lo = 0, hi = r.size();
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (r[mid].second <= pos) lo = mid + 1;
        else hi = mid;
    }
    return lo < r.size() ? r[lo].first : std::string::npos;
}

static std::string replace_emoji(const std::string& text,
                                 const std::vector<std::pair<size_t, size_t>>& fences)
{
    // 单遍扫描：遇到 ':' 才尝试匹配简码（原实现 100 个简码逐个 find+replace
    // 全文，O(100×N)；改为 O(N) 单遍，长文档明显更快）。
    const auto& m = emoji_map();
    std::string result;
    result.reserve(text.size() + 16);
    size_t i = 0;
    while (i < text.size()) {
        if (text[i] == ':' && !in_any_fence(fences, i)) {
            size_t j = text.find(':', i + 1);
            if (j != std::string::npos && j - i <= 32) {
                auto it = m.find(text.substr(i, j - i + 1));
                if (it != m.end()) {
                    result += it->second;
                    i = j + 1;
                    continue;
                }
            }
        }
        result += text[i];
        ++i;
    }
    return result;
}
// ---------------------------------------------------------------------------
// Shared Markdown preprocessing / heading collection (V-12 / V-13)
// ---------------------------------------------------------------------------

static const unsigned kPeciaMdFlags =
    MD_FLAG_TABLES | MD_FLAG_PERMISSIVEAUTOLINKS | MD_FLAG_TASKLISTS |
    MD_FLAG_STRIKETHROUGH | MD_FLAG_SUPERSCRIPTS | MD_FLAG_SUBSCRIPTS |
    MD_FLAG_HIGHLIGHT | MD_FLAG_FOOTNOTES | MD_FLAG_ADMONITIONS;

// 把 [begin,end) 替换为空格（保留 CR/LF），用于在不改变行号与字节偏移的
// 前提下屏蔽占位文本（extractOutlineHeadings 的行号依赖原文偏移）。
static void blank_range_preserving_lines(std::string& text, size_t begin, size_t end)
{
    if (begin > text.size()) return;
    if (end > text.size()) end = text.size();
    for (size_t i = begin; i < end; ++i)
        if (text[i] != '\n' && text[i] != '\r') text[i] = ' ';
}

// V-13: 屏蔽正文里的 [TOC] / <!-- TOC --> 占位文本，但只处理非代码区间：
// 围栏代码块（```...```）与行内代码（`...`）里的字面量是示例内容，必须
// 原样保留。用空格屏蔽而不是删除，保持行号与字节偏移不变。
static void blank_toc_markers(std::string& md)
{
    const std::vector<std::pair<size_t, size_t>> fences = find_fenced_ranges(md);
    size_t i = 0;
    size_t fenceIdx = 0;
    while (i < md.size())
    {
        while (fenceIdx < fences.size() && fences[fenceIdx].second <= i) ++fenceIdx;
        if (fenceIdx < fences.size() &&
            i >= fences[fenceIdx].first && i < fences[fenceIdx].second)
        {
            i = fences[fenceIdx].second;
            continue;
        }
        if (md[i] == '`')
        {
            size_t run = 0;
            while (i + run < md.size() && md[i + run] == '`') ++run;
            size_t closeAt = std::string::npos;
            size_t j = i + run;
            while (j < md.size())
            {
                const size_t bt = md.find('`', j);
                if (bt == std::string::npos) break;
                size_t r2 = 0;
                while (bt + r2 < md.size() && md[bt + r2] == '`') ++r2;
                if (r2 == run) { closeAt = bt; break; }
                j = bt + r2;
            }
            if (closeAt != std::string::npos)
            {
                i = closeAt + run;
                continue;
            }
            i += run;
            continue;
        }
        if (md.compare(i, 12, "<!-- TOC -->") == 0)
        {
            blank_range_preserving_lines(md, i, i + 12);
            i += 12;
            continue;
        }
        if (md.compare(i, 5, "[TOC]") == 0)
        {
            blank_range_preserving_lines(md, i, i + 5);
            i += 5;
            continue;
        }
        ++i;
    }
}

// 单一标题来源：md_to_html 注入 toc-N 与 extractOutlineHeadings 都走这里，
// 两边编号/文本判定完全同源（原生 HTML <hN> 不是 MD_BLOCK_H，两边都不计入；
// 纯图片标题的 alt 文本由 md4c 以文本回调送出，两边都按同一文本判定）。
struct CollectedHeading {
    int level = 0;
    std::string text;
    int line = 0;
};

struct MarkdownCollectCtx {
    std::vector<CollectedHeading>* headings = nullptr;
    std::vector<std::string>* rawHtmlBlocks = nullptr;
    bool inHeading = false;
    unsigned level = 0;
    std::string headingText;
    const char* src = nullptr;
    size_t scanned = 0;
    int curLine = 1;
    bool haveLine = false;
    int headingLine = 0;
    bool inHtmlBlock = false;
    std::string htmlBlock;
};

static int mc_enter_block(MD_BLOCKTYPE type, void* detail, void* userdata)
{
    auto* c = static_cast<MarkdownCollectCtx*>(userdata);
    if (type == MD_BLOCK_H && detail)
    {
        c->inHeading = true;
        c->level = static_cast<const MD_BLOCK_H_DETAIL*>(detail)->level;
        c->headingText.clear();
        c->haveLine = false;
        c->headingLine = 0;
    }
    else if (type == MD_BLOCK_HTML)
    {
        c->inHtmlBlock = true;
        c->htmlBlock.clear();
    }
    return 0;
}

static int mc_leave_block(MD_BLOCKTYPE type, void*, void* userdata)
{
    auto* c = static_cast<MarkdownCollectCtx*>(userdata);
    if (type == MD_BLOCK_H && c->inHeading)
    {
        c->inHeading = false;
        const size_t first = c->headingText.find_first_not_of(" \t\r\n");
        if (first != std::string::npos)
        {
            const size_t last = c->headingText.find_last_not_of(" \t\r\n");
            CollectedHeading h;
            h.level = (int)c->level;
            h.text = c->headingText.substr(first, last - first + 1);
            h.line = c->headingLine;
            if (c->headings) c->headings->push_back(std::move(h));
        }
    }
    else if (type == MD_BLOCK_HTML && c->inHtmlBlock)
    {
        c->inHtmlBlock = false;
        if (c->rawHtmlBlocks && !c->htmlBlock.empty())
            c->rawHtmlBlocks->push_back(c->htmlBlock);
        c->htmlBlock.clear();
    }
    return 0;
}

static int mc_text(MD_TEXTTYPE type, const MD_CHAR* text, MD_SIZE size, void* userdata)
{
    auto* c = static_cast<MarkdownCollectCtx*>(userdata);
    if (c->inHtmlBlock)
    {
        // 原样 HTML 块内容：md4c-html 也是 verbatim 输出，收集后可在生成的
        // body_html 中定位并跳过这些区间里的 <hN>（V-12）。
        if (type == MD_TEXT_HTML || type == MD_TEXT_NORMAL || type == MD_TEXT_NULLCHAR)
            c->htmlBlock.append(text, size);
        return 0;
    }
    if (!c->inHeading) return 0;
    // 首个文本回调指针定位标题所在行：text 指向原文内部，指针差即偏移。
    if (!c->haveLine && c->src && text >= c->src)
    {
        const size_t off = static_cast<size_t>(text - c->src);
        if (off >= c->scanned)
        {
            for (size_t i = c->scanned; i < off; ++i)
                if (c->src[i] == '\n') ++c->curLine;
            c->scanned = off;
        }
        c->haveLine = true;
        c->headingLine = c->curLine;
    }
    switch (type)
    {
    case MD_TEXT_NORMAL:
    case MD_TEXT_CODE:
    case MD_TEXT_LATEXMATH:
    case MD_TEXT_NULLCHAR:
        c->headingText.append(text, size);
        break;
    case MD_TEXT_ENTITY:
    {
        const std::string ent(text, size);
        if      (ent == "&amp;")  c->headingText.push_back('&');
        else if (ent == "&lt;")   c->headingText.push_back('<');
        else if (ent == "&gt;")   c->headingText.push_back('>');
        else if (ent == "&quot;") c->headingText.push_back('"');
        else if (ent == "&#39;")  c->headingText.push_back('\'');
        else if (ent == "&nbsp;") c->headingText.push_back(' ');
        else                      c->headingText += ent;
        break;
    }
    case MD_TEXT_BR:
    case MD_TEXT_SOFTBR:
        c->headingText.push_back(' ');
        break;
    default:
        break;
    }
    return 0;
}

static int mc_noop_span(MD_SPANTYPE, void*, void*) { return 0; }
static void mc_noop_log(const char*, void*) {}

static void collect_markdown_headings(const std::string& md,
                                      std::vector<CollectedHeading>& out,
                                      std::vector<std::string>* rawHtmlBlocks)
{
    out.clear();
    MarkdownCollectCtx ctx;
    ctx.headings = &out;
    ctx.rawHtmlBlocks = rawHtmlBlocks;
    ctx.src = md.data();
    MD_PARSER parser{};
    parser.abi_version = 0;
    parser.flags = kPeciaMdFlags;
    parser.enter_block = mc_enter_block;
    parser.leave_block = mc_leave_block;
    // span 回调必须非 NULL（md4c.c 直接调用，无空指针保护）。
    parser.enter_span = mc_noop_span;
    parser.leave_span = mc_noop_span;
    parser.text = mc_text;
    parser.debug_log = mc_noop_log;
    parser.syntax = nullptr;
    md_parse(md.data(), (MD_SIZE)md.size(), &parser, &ctx);
}

// 在生成的 body_html 中给 Markdown 标题（且仅给 Markdown 标题）注入 toc-N。
// `headings` 来自同一个 md 的 md4c 收集器；`rawHtmlBlocks` 是 md4c 原样输出
// 的 HTML 块内容，先在 body_html 中定位这些区间并跳过，避免给原生 HTML
// <hN> 编号/改写 id（两路径编号一致）。属性解析跳过引号内 '>'，按属性名
// 边界匹配 id（不把 data-id 当 id）。
static void inject_heading_ids(std::string& body_html,
                               const std::vector<CollectedHeading>& headings,
                               const std::vector<std::string>& rawHtmlBlocks)
{
    if (!headings.empty())
    {
        std::vector<std::pair<size_t, size_t>> rawRanges;
        size_t searchFrom = 0;
        for (const std::string& raw : rawHtmlBlocks)
        {
            if (raw.empty()) continue;
            const size_t at = body_html.find(raw, searchFrom);
            if (at == std::string::npos) continue;
            rawRanges.push_back({at, at + raw.size()});
            searchFrom = at + raw.size();
        }

        std::string out;
        out.reserve(body_html.size() + headings.size() * 24);
        size_t copied = 0;
        size_t sp = 0;
        size_t rawIdx = 0;
        size_t headingIdx = 0;
        while (sp < body_html.size() && headingIdx < headings.size())
        {
            const size_t p = body_html.find('<', sp);
            if (p == std::string::npos) break;
            while (rawIdx < rawRanges.size() && rawRanges[rawIdx].second <= p) ++rawIdx;
            if (rawIdx < rawRanges.size() && p >= rawRanges[rawIdx].first)
            {
                sp = rawRanges[rawIdx].second;
                continue;
            }
            // md4c-html 的块级标题总是从输出行首开始；行内原生 HTML
            // （如段落里的 <h2> 片段）不在此列，避免被误当成 Markdown 标题。
            if (p > 0 && body_html[p - 1] != '\n') { sp = p + 1; continue; }
            if (p + 3 >= body_html.size()) break;
            const char hc = body_html[p + 1];
            if (hc != 'h' && hc != 'H') { sp = p + 1; continue; }
            const char lc = body_html[p + 2];
            if (lc < '1' || lc > '6') { sp = p + 1; continue; }
            const char sep = body_html[p + 3];
            if (!(sep == '>' || sep == '/' || html_attr_sep((unsigned char)sep)))
            {
                sp = p + 1;
                continue;
            }
            const int level = lc - '0';
            const size_t te = tag_end(body_html, p);
            if (te == std::string::npos) break;
            if (level != headings[headingIdx].level)
            {
                sp = te + 1;
                continue;
            }

            // 只认属性名恰好为 id（大小写不敏感）的属性；引号内 '>' 不切坏。
            size_t idValStart = std::string::npos;
            size_t idValEnd = std::string::npos;
            bool idSeen = false;
            bool malformed = false;
            size_t q = p + 3;
            while (q < te)
            {
                while (q < te && (html_attr_sep((unsigned char)body_html[q]) ||
                                  body_html[q] == '/')) ++q;
                if (q >= te) break;
                const size_t ns = q;
                while (q < te && (isalnum((unsigned char)body_html[q]) ||
                                  body_html[q] == '_' || body_html[q] == '-' ||
                                  body_html[q] == ':')) ++q;
                if (q == ns) { ++q; continue; }
                const size_t ne = q;
                size_t eq = q;
                while (eq < te && html_attr_sep((unsigned char)body_html[eq])) ++eq;
                if (eq >= te || body_html[eq] != '=') continue;
                size_t v = eq + 1;
                while (v < te && html_attr_sep((unsigned char)body_html[v])) ++v;
                if (v >= te) break;
                size_t vs, ve;
                if (body_html[v] == '"' || body_html[v] == '\'')
                {
                    const char quote = body_html[v];
                    vs = v + 1;
                    const size_t close = body_html.find(quote, vs);
                    if (close == std::string::npos || close >= te)
                    {
                        if (ne - ns == 2 &&
                            (body_html[ns] == 'i' || body_html[ns] == 'I') &&
                            (body_html[ns + 1] == 'd' || body_html[ns + 1] == 'D'))
                        {
                            idSeen = true;
                            malformed = true;
                        }
                        break;
                    }
                    ve = close;
                    q = ve + 1;
                }
                else
                {
                    vs = v;
                    ve = vs;
                    while (ve < te && !html_attr_sep((unsigned char)body_html[ve]) &&
                           body_html[ve] != '>') ++ve;
                    q = ve;
                }
                if (ne - ns == 2 &&
                    (body_html[ns] == 'i' || body_html[ns] == 'I') &&
                    (body_html[ns + 1] == 'd' || body_html[ns + 1] == 'D'))
                {
                    idSeen = true;
                    idValStart = vs;
                    idValEnd = ve;
                    break;
                }
            }

            const std::string id_val = "toc-" + std::to_string(headingIdx);
            if (idValStart != std::string::npos && idValEnd != std::string::npos)
            {
                out.append(body_html, copied, idValStart - copied);
                out += id_val;
                copied = idValEnd;
            }
            else if (!idSeen && !malformed)
            {
                out.append(body_html, copied, te - copied);
                out += " id=\"";
                out += id_val;
                out += '"';
                copied = te;
            }
            ++headingIdx;
            sp = te + 1;
        }
        out.append(body_html, copied, body_html.size() - copied);
        body_html.swap(out);
    }
}

static std::atomic<unsigned long long> g_fileSeq{0};

/* 把 RGBA 位图写入 PNG 文件（stb_image_write，stride 须为 w*4）。
   stbi_write_png_to_func 编码到宽字符 HANDLE；先写唯一 staging，再原子替换。 */
static bool write_png_file(const char* path, const unsigned char* pixels, int w, int h, int stride)
{
    std::wstring wpath = widen(path);
    if (wpath.empty()) return false;
    // Unique staging name: identical formulas can be rendered by more than
    // one preview/export concurrently. Never truncate the final PNG directly.
    const std::wstring staging = wpath + L".tmp-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(g_fileSeq.fetch_add(1));
    HANDLE file = CreateFileW(staging.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    struct Ctx { HANDLE file; bool ok; } ctx{file, true};
    auto writer = [](void *context, void *data, int size) {
        Ctx *c = static_cast<Ctx*>(context);
        if (!c->ok || size <= 0) return;
        const DWORD want = (DWORD)size;
        DWORD written = 0;
        if (!WriteFile(c->file, data, want, &written, nullptr) || written != want)
            c->ok = false;
    };
    bool ok = stbi_write_png_to_func(writer, &ctx, w, h, 4, pixels, stride) != 0 && ctx.ok;
    if (ok && !FlushFileBuffers(file)) ok = false;
    if (!CloseHandle(file)) ok = false;
    if (ok && !MoveFileExW(staging.c_str(), wpath.c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        ok = false;
    if (!ok) DeleteFileW(staging.c_str());
    return ok;
}

static bool publish_empty_file_atomic(const std::string& path)
{
    const std::wstring target = widen(path);
    if (target.empty()) return false;
    const std::wstring staging = target + L".tmp-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(g_fileSeq.fetch_add(1));
    HANDLE file = CreateFileW(staging.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const bool flushed = FlushFileBuffers(file) != 0;
    const bool closed = CloseHandle(file) != 0;
    bool moved = flushed && closed && MoveFileExW(staging.c_str(), target.c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    if (!moved) DeleteFileW(staging.c_str());
    return moved;
}

/* FNV-1a 64：公式/mermaid 内容哈希 → PNG 缓存文件名 */
static uint64_t fnv64(const std::string& s)
{
    uint64_t h = 1469598103934665603ULL;
    for (unsigned char c : s) { h ^= c; h *= 1099511628211ULL; }
    return h;
}

/* 并行执行渲染任务：FFI（ratex/mmdr）线程安全（各自 lib.rs 头注释声明
   无全局可变状态），最多 4 线程并发；每任务独立输出文件，无共享写。 */
template <typename Fn>
static void run_parallel(size_t n, Fn&& fn)
{
    if (n == 0) return;
    size_t nt = std::min<size_t>(n, 4);
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    pool.reserve(nt);
    try {
        for (size_t t = 0; t < nt; t++) {
            pool.emplace_back([&]() {
                try {
                    for (;;) {
                        size_t idx = next.fetch_add(1);
                        if (idx >= n) break;
                        fn(idx);
                    }
                } catch (...) {
                    // V-45: an exception escaping a std::thread calls
                    // std::terminate; swallow it and let the caller's
                    // results show the failed item instead.
                }
            });
        }
    } catch (...) {
        // V-45: thread creation failed (system_error/bad_alloc). Stop handing
        // out work and join the started workers before returning; otherwise
        // ~vector<std::thread> would terminate on a joinable thread.
        next.store(n);
        for (auto& th : pool) {
            if (th.joinable()) th.join();
        }
        return;
    }
    for (auto& th : pool) th.join();
}

struct FormulaItem { std::string text; bool display; };   // display=true 块级大图 / false 行内小图

static bool render_formulas(const std::vector<FormulaItem>& formulas,
                            const std::string& out_dir,
                            std::vector<uint64_t>& hashes)
{
    if (formulas.empty()) return false;

    create_dirs_recursive(out_dir);   // build_dir 可能尚未存在（递归建父目录）

    // 哈希命名缓存：内容未变的公式命中 <hash>.png 直接跳过 FFI 渲染；
    // 渲染失败写 <hash>.fail（内容变了哈希变 → 自然重试）。
    // 哈希含模式前缀（d:/i:）：同一公式块级/行内渲染参数不同，缓存须区分。
    struct Task { std::string key; bool display; uint64_t hash; };
    std::vector<Task> tasks;
    std::set<uint64_t> scheduled;
    hashes.resize(formulas.size());
    for (size_t i = 0; i < formulas.size(); i++) {
        std::string single_line = formulas[i].text;
        size_t p = 0;
        while ((p = single_line.find('\n', p)) != std::string::npos)
            single_line.replace(p, 1, " ");
        p = 0;
        while ((p = single_line.find('\r', p)) != std::string::npos)
            single_line.replace(p, 1, " ");
        std::string hkey = (formulas[i].display ? "d:" : "i:") + single_line;
        uint64_t h = fnv64(hkey);
        hashes[i] = h;
        char out_path[MAX_PATH], fail_path[MAX_PATH];
        snprintf(out_path, sizeof(out_path), "%s\\%016llx.png", out_dir.c_str(), (unsigned long long)h);
        if (GetFileAttributesW(widen(out_path).c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        snprintf(fail_path, sizeof(fail_path), "%s\\%016llx.fail", out_dir.c_str(), (unsigned long long)h);
        if (GetFileAttributesW(widen(fail_path).c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        if (!scheduled.insert(h).second) continue;   // same content: one owner
        tasks.push_back({std::move(single_line), formulas[i].display, h});
    }
    if (tasks.empty()) return true;

    // 进程内并行渲染：ratex_ffi（LaTeX → SVG）→ mmdr_svg_to_png（resvg → PNG）
    // 块级字号 16 自然尺寸；行内字号 14 控制高度（与文字行协调）。
    run_parallel(tasks.size(), [&](size_t idx) {
        const Task& tk = tasks[idx];
        char* svg = nullptr;
        bool ok = false;
        // 块级/行内统一字号 16（与预览正文同号，行内公式与正文看不出大小差别）；
        // 行内模式（display_mode=0）为 Text style：嵌套分数逐层缩小属 KaTeX 固有行为
        if (pecia_ratex_svg(tk.key.c_str(), tk.display ? 1 : 0, 16.0, &svg) != 0 || !svg)
            goto fail;
        {
            MmdrBitmap bmp = {0};
            // 返回 0 即取得位图所有权：即便像素/尺寸校验不通过也必须 free，
            // 否则这条失败路径会泄漏 FFI 分配的内存。校验只决定是否写 PNG。
            if (mmdr_svg_to_png(svg, 0, 0, &bmp) == 0) {
                if (bmp.pixels && bmp.width > 0 && bmp.height > 0) {
                    char out_path[MAX_PATH];
                    snprintf(out_path, sizeof(out_path), "%s\\%016llx.png", out_dir.c_str(), (unsigned long long)tk.hash);
                    ok = write_png_file(out_path, bmp.pixels, bmp.width, bmp.height, bmp.stride);
                }
                mmdr_bitmap_free(&bmp);
            }
        }
        pecia_ratex_free(svg);
    fail:
        if (!ok) {
            char fail_path[MAX_PATH];
            snprintf(fail_path, sizeof(fail_path), "%s\\%016llx.fail", out_dir.c_str(), (unsigned long long)tk.hash);
            publish_empty_file_atomic(fail_path);
        }
    });
    return true;
}

static std::wstring stagingPath(const std::wstring& target)
{
    return target + L".tmp-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
           std::to_wstring(g_fileSeq.fetch_add(1));
}

static void setWin32Errno(DWORD error)
{
    switch (error) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
        errno = ENOENT;
        break;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
        errno = EACCES;
        break;
    case ERROR_DISK_FULL:
        errno = ENOSPC;
        break;
    default:
        errno = EIO;
        break;
    }
}

bool writeHtmlFileAtomic(const std::string& html, const std::string& path)
{
    if (path.empty()) {
        errno = EINVAL;
        return false;
    }
    const std::wstring target = widen(path);
    const std::wstring staging = stagingPath(target);
    HANDLE file = CreateFileW(staging.c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        setWin32Errno(GetLastError());
        return false;
    }

    DWORD error = 0;
    size_t offset = 0;
    while (offset < html.size()) {
        const DWORD chunk = (DWORD)std::min<size_t>(html.size() - offset, 1u << 20);
        DWORD written = 0;
        if (!WriteFile(file, html.data() + offset, chunk, &written, nullptr) ||
            written != chunk) {
            error = GetLastError();
            if (!error) error = ERROR_WRITE_FAULT;
            break;
        }
        offset += written;
    }
    if (!error && !FlushFileBuffers(file)) error = GetLastError();
    if (!CloseHandle(file) && !error) error = GetLastError();

    if (!error && !MoveFileExW(staging.c_str(), target.c_str(),
                               MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        error = GetLastError();
    if (error) {
        DeleteFileW(staging.c_str());
        setWin32Errno(error);
        return false;
    }
    return true;
}

static bool copyFileAtomic(const std::string& source, const std::string& target)
{
    const std::wstring src = widen(source);
    const std::wstring dst = widen(target);
    const std::wstring staging = stagingPath(dst);
    if (!CopyFileW(src.c_str(), staging.c_str(), TRUE)) {
        const DWORD error = GetLastError();
        DeleteFileW(staging.c_str());
        setWin32Errno(error);
        return false;
    }
    if (!MoveFileExW(staging.c_str(), dst.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD error = GetLastError();
        DeleteFileW(staging.c_str());
        setWin32Errno(error);
        return false;
    }
    return true;
}

/* 生成带公式渲染的 HTML，build_dir 用于定位公式图片输出路径；
   doc_dir 非空时：把 HTML 里的本地相对图片拷贝进 build_dir（保留相对结构）。
   write_index 为真时把完整 HTML 写入 build_dir/index.html（供浏览器直接打开）。 */
std::string md_to_html(const std::string& markdown, const std::string& build_dir,
                       const std::string& doc_dir,
                       std::vector<PreviewHeading>* headings_out,
                       const std::string& base_font,
                       bool overwrite_local_images,
                       bool* asset_error,
                       bool write_index)
{
    if (asset_error) *asset_error = false;
    PpProf pp;   // 阶段性耗时（PECIA_PROFILE=1），打印的是累计值
    // 0. 替换 emoji 简码为 Unicode（跳过 fenced code block 内部，避免误伤代码）
    std::vector<std::pair<size_t, size_t>> fences0 = find_fenced_ranges(markdown);
    std::string md = replace_emoji(markdown, fences0);
    pp.mark("emoji");

    // 0b. 屏蔽 [TOC] / <!-- TOC --> 占位文本。这必须在 md4c 解析之前
    // 完成：原实现把它放在生成 HTML 之后，对 md 的修改已经不会进入
    // body_html，页面上仍出现 [TOC] 文字（无效修复，已修正）。
    // V-13: 只处理非代码区间（围栏代码块/行内代码里的 [TOC] 是示例内容，
    // 必须保留），且用空格屏蔽保持行号/字节偏移稳定。
    // 目录本身由预览工具条的目录按钮（可折叠侧栏）提供，标题列表经
    // md_to_html 的 headings 出参返回给 UI 层。
    blank_toc_markers(md);

    // emoji 替换会改变代码块之外文本的字节长度，使 fences0 在 md 上失准；
    // 对处理后的 md 重新定位 fenced 范围，供下面的 $$ 提取使用。
    std::vector<std::pair<size_t, size_t>> fences = find_fenced_ranges(md);

    // 1a. 提取 $$...$$ 公式。位置判定行内/块级：$$ 所在行若前后还有文字
    // （非独占行）→ 行内小图；独占一行（行首起、行尾止）→ 块级大图。
    // 仅处理非 fenced-code 内的 $$（代码块里的 $$ 是字面量，不能当公式）。
    std::vector<FormulaItem> formulas;

    size_t pos = 0;
    while ((pos = md.find("$$", pos)) != std::string::npos) {
        if (in_any_fence(fences, pos)) { pos += 2; continue; }
        // A closing $$ inside a code fence (e.g. "/end $$") must not close an
        // outer unmatched $$, nor may a formula span across a fence.
        const size_t fenceStart = next_fence_start(fences, pos);
        size_t end = md.find("$$", pos + 2);
        if (end == std::string::npos || end >= fenceStart) break;
        std::string formula = md.substr(pos + 2, end - pos - 2);
        while (!formula.empty() && (formula.front() == '\n' || formula.front() == ' '))
            formula.erase(formula.begin());
        while (!formula.empty() && (formula.back() == '\n' || formula.back() == ' '))
            formula.pop_back();
        if (formula.empty()) {
            md.erase(pos, end - pos + 2);
            // The erase shifted every later byte: rescan the fenced ranges
            // before the next in_any_fence() test, otherwise the stale
            // coordinates let a $$ inside a code block be extracted.
            fences = find_fenced_ranges(md);
            continue;
        }
        // 行内判定：$$ 前本行有文字，或结束标记后本行还有文字
        bool isInline = false;
        {
            size_t p = pos;
            while (p > 0 && (md[p - 1] == ' ' || md[p - 1] == '\t')) --p;
            if (p > 0 && md[p - 1] != '\n') isInline = true;
        }
        if (!isInline) {
            size_t q = end + 2;
            while (q < md.size() && (md[q] == ' ' || md[q] == '\t')) ++q;
            if (q < md.size() && md[q] != '\n' && md[q] != '\r') isInline = true;
        }
        formulas.push_back({formula, !isInline});
        std::string placeholder = "\xFF\xFE_FORMULA_" + std::to_string(formulas.size()) + "_\xFF\xFE";
        // V-13: 块级公式占位符前后强制空行，保持独立段落边界（否则紧跟
        // 下一行的 --- / === 会被 md4c 吞成 setext 标题，把占位符字节塞进
        // TOC 并毁掉分隔线）。行内公式保持内联。
        std::string replacement = isInline ? placeholder
                                           : ("\n\n" + placeholder + "\n\n");
        md.replace(pos, end - pos + 2, replacement);
        // The document bytes after the placeholder moved; the fenced ranges
        // must be re-derived from the CURRENT md before the next fence test
        // (a stale list lets a code-block $$ pass as ordinary text).
        fences = find_fenced_ranges(md);
        pos += replacement.size();
    }

    // 1b. 提取 ```math / ```katex / ```latex 代码块公式
    // 仅匹配行首的围栏（表格单元格内的 ```math 等字样不是代码块）
    const char* formula_langs[] = {"```math", "```katex", "```latex"};
    for (const char* lang : formula_langs) {
        pos = 0;
        while ((pos = md.find(lang, pos)) != std::string::npos) {
            if (!is_at_line_start(md, pos)) { pos += strlen(lang); continue; }
            size_t start = pos;
            size_t cs = pos + strlen(lang);
            if (cs < md.size() && md[cs] == '\r') cs++;
            if (cs < md.size() && md[cs] == '\n') cs++;
            // closing fence must also be at line start
            size_t end = std::string::npos;
            size_t j = cs;
            while ((j = md.find("```", j)) != std::string::npos) {
                if (is_at_line_start(md, j)) { end = j; break; }
                j += 3;
            }
            if (end == std::string::npos) break;
            std::string formula = md.substr(cs, end - cs);
            while (!formula.empty() && (formula.front() == '\n' || formula.front() == ' '))
                formula.erase(formula.begin());
            while (!formula.empty() && (formula.back() == '\n' || formula.back() == ' '))
                formula.pop_back();
            if (formula.empty()) { md.erase(start, end + 3 - start); continue; }
            formulas.push_back({formula, true});   // 代码块公式恒为块级
            std::string ph = "\xFF\xFE_FORMULA_" + std::to_string(formulas.size()) + "_\xFF\xFE";
            // V-13: 块级占位符前后留空行，避免与相邻行合成 setext 标题。
            std::string replacement = "\n\n" + ph + "\n\n";
            md.replace(start, end + 3 - start, replacement);
            pos = start + replacement.size();
        }
    }

    // 1c. 提取 ```mermaid 代码块（仅行首围栏）
    std::vector<std::string> mermaid_blocks;
    pos = 0;
    while ((pos = md.find("```mermaid", pos)) != std::string::npos) {
        if (!is_at_line_start(md, pos)) { pos += 10; continue; }
        size_t start = pos;
        size_t cs = pos + 10;
        if (cs < md.size() && md[cs] == '\r') cs++;
        if (cs < md.size() && md[cs] == '\n') cs++;
        // closing fence must also be at line start
        size_t end = std::string::npos;
        size_t j = cs;
        while ((j = md.find("```", j)) != std::string::npos) {
            if (is_at_line_start(md, j)) { end = j; break; }
            j += 3;
        }
        if (end == std::string::npos) break;
        std::string content = md.substr(cs, end - cs);
        mermaid_blocks.push_back(content);
        std::string ph = "\xFF\xFE_MERMAID_" + std::to_string(mermaid_blocks.size()) + "_\xFF\xFE";
        // V-13: 块级 mermaid 占位符独立成段（前后空行），不再与 --- 吞成标题。
        std::string replacement = "\n\n" + ph + "\n\n";
        md.replace(start, end + 3 - start, replacement);
        pos = start + replacement.size();
    }

    // 2. md4c 解析
    pp.mark("formula+mermaid extract");
    // V-12: 标题列表与编号统一以 md4c 块回调为唯一来源（与
    // extractOutlineHeadings 共用 collect_markdown_headings）；rawHtmlBlocks
    // 用于在 body_html 中识别/跳过原样输出的 HTML 块（其 <hN> 不计入编号）。
    std::vector<CollectedHeading> collectedHeadings;
    std::vector<std::string> rawHtmlBlocks;
    collect_markdown_headings(md, collectedHeadings, &rawHtmlBlocks);
    std::string body_html;
    int ret = md_html(
        md.data(), (MD_SIZE)md.size(),
        &collect_html, &body_html,
        kPeciaMdFlags,
        0
    );
    if (ret == -1)
        body_html = "<p><em>Error parsing markdown.</em></p>";

    // 任务列表：litehtml 不渲染 input 复选框（无表单控件），且其 ::before
    // 在块级 li 上会单独成行。直接把 md4c-html 输出的 input 替换为
    // ☐/☑ 文本（勾选/未勾选），一步完成。
    {
        const char *checked =
            "<li class=\"task-list-item\"><input type=\"checkbox\" "
            "class=\"task-list-item-checkbox\" disabled checked>";
        const char *plain =
            "<li class=\"task-list-item\"><input type=\"checkbox\" "
            "class=\"task-list-item-checkbox\" disabled>";
        const char *repChecked = "<li class=\"task-list-item\">\xE2\x96\xA0 ";   // ■
        const char *repPlain = "<li class=\"task-list-item\">\xE2\x96\xA1 ";       // □
        size_t p = 0;
        while ((p = body_html.find(checked, p)) != std::string::npos) {
            body_html.replace(p, strlen(checked), repChecked);
            p += strlen(repChecked);
        }
        p = 0;
        while ((p = body_html.find(plain, p)) != std::string::npos) {
            body_html.replace(p, strlen(plain), repPlain);
            p += strlen(repPlain);
        }
    }

    // 4. 注入标题 id 属性（用于锚点跳转，编号与大纲同源）
    pp.mark("md4c html");
    // V-12: 不再靠扫描 HTML 文本猜标题（旧实现把原生 HTML <h2> 也算进编号、
    // 用 find('>') 切坏带引号属性的标签、find("id=\"") 误改写 data-id）。
    // 这里按同一份 md 的 md4c 块回调结果（collectedHeadings）顺序注入，
    // 跳过原样 HTML 块里的 <hN>；属性解析按引号/属性边界处理。
    inject_heading_ids(body_html, collectedHeadings, rawHtmlBlocks);
    if (headings_out)
    {
        for (size_t i = 0; i < collectedHeadings.size(); ++i)
        {
            PreviewHeading ph;
            ph.level = collectedHeadings[i].level;
            ph.text = collectedHeadings[i].text;
            ph.id = "toc-" + std::to_string(i);
            headings_out->push_back(std::move(ph));
        }
    }

    // 3. 渲染公式为 PNG
    pp.mark("headings+ids");
    std::string formula_dir = build_dir + "\\formulas";
    std::vector<uint64_t> formula_hashes;
    if (!formulas.empty()) {
        render_formulas(formulas, formula_dir, formula_hashes);
    }

    // 3b. 渲染 mermaid 图表为 PNG（FFI 进程内渲染，resvg 0.47；哈希缓存+失败缓存+并行）
    std::string mermaid_dir = build_dir + "\\mermaid";
    std::vector<uint64_t> mermaid_hashes;
    if (!mermaid_blocks.empty()) {
        create_dirs_recursive(mermaid_dir);
        struct MTask { std::string key; uint64_t hash; };
        std::vector<MTask> mtasks;
        std::set<uint64_t> scheduledMermaid;
        mermaid_hashes.resize(mermaid_blocks.size());
        for (size_t i = 0; i < mermaid_blocks.size(); i++) {
            uint64_t h = fnv64(mermaid_blocks[i]);
            mermaid_hashes[i] = h;
            char out_path[MAX_PATH], fail_path[MAX_PATH];
            snprintf(out_path, sizeof(out_path), "%s\\%016llx.png", mermaid_dir.c_str(), (unsigned long long)h);
            if (GetFileAttributesW(widen(out_path).c_str()) != INVALID_FILE_ATTRIBUTES) continue;
            snprintf(fail_path, sizeof(fail_path), "%s\\%016llx.fail", mermaid_dir.c_str(), (unsigned long long)h);
            if (GetFileAttributesW(widen(fail_path).c_str()) != INVALID_FILE_ATTRIBUTES) continue;
            if (!scheduledMermaid.insert(h).second) continue;
            mtasks.push_back({mermaid_blocks[i], h});
        }
        run_parallel(mtasks.size(), [&](size_t idx) {
            const MTask& tk = mtasks[idx];
            MmdrBitmap bmp = {0};
            bool ok = false;
            // 同上：返回 0 就无条件释放，校验只决定要不要落盘。
            if (mmdr_mermaid_to_png(tk.key.c_str(), 0, 0, &bmp) == 0) {
                if (bmp.pixels && bmp.width > 0 && bmp.height > 0) {
                    char out_path[MAX_PATH];
                    snprintf(out_path, sizeof(out_path), "%s\\%016llx.png", mermaid_dir.c_str(), (unsigned long long)tk.hash);
                    ok = write_png_file(out_path, bmp.pixels, bmp.width, bmp.height, bmp.stride);
                }
                mmdr_bitmap_free(&bmp);
            }
            if (!ok) {
                char fail_path[MAX_PATH];
                snprintf(fail_path, sizeof(fail_path), "%s\\%016llx.fail", mermaid_dir.c_str(), (unsigned long long)tk.hash);
                publish_empty_file_atomic(fail_path);
            }
        });
    }
    if (asset_error) {
        auto mark_missing_png = [&](const std::string& dir,
                                    const std::vector<uint64_t>& hashes) {
            for (uint64_t hash : hashes) {
                char path[MAX_PATH];
                snprintf(path, sizeof(path), "%s\\%016llx.png", dir.c_str(),
                         (unsigned long long)hash);
                DWORD attr = GetFileAttributesW(widen(path).c_str());
                if (attr == INVALID_FILE_ATTRIBUTES ||
                    (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                    *asset_error = true;
                    return;
                }
            }
        };
        mark_missing_png(formula_dir, formula_hashes);
        mark_missing_png(mermaid_dir, mermaid_hashes);
    }
    // 4. 替换公式占位符为 img 标签（块级居中大图 / 行内小图垂直居中）
    for (size_t i = 0; i < formulas.size(); i++) {
        std::string placeholder = "\xFF\xFE_FORMULA_" + std::to_string(i + 1) + "_\xFF\xFE";
        std::string fwd = formula_dir;
        for (auto& c : fwd) if (c == '\\') c = '/';
        const char *cls = formulas[i].display ? "formula-img" : "math-inline";
        char hash_hex[20];
        snprintf(hash_hex, sizeof(hash_hex), "%016llx", (unsigned long long)formula_hashes[i]);
        std::string img_tag = "<img src=\"" + fwd + "/" + hash_hex + ".png\" class=\"" + cls + "\">";
        size_t p = 0;
        while ((p = body_html.find(placeholder, p)) != std::string::npos) {
            body_html.replace(p, placeholder.size(), img_tag);
            p += img_tag.size();
        }
    }

    // 4b. 替换 mermaid 占位符为 img 标签
    std::string mermaid_fwd = mermaid_dir;
    for (auto& c : mermaid_fwd) if (c == '\\') c = '/';
    for (size_t i = 0; i < mermaid_blocks.size(); i++) {
        std::string placeholder = "\xFF\xFE_MERMAID_" + std::to_string(i + 1) + "_\xFF\xFE";
        char hash_hex[20];
        snprintf(hash_hex, sizeof(hash_hex), "%016llx", (unsigned long long)mermaid_hashes[i]);
        std::string img_tag = "<img src=\"" + mermaid_fwd + "/" + hash_hex + ".png\" class=\"mermaid-img\">";
        size_t p = 0;
        while ((p = body_html.find(placeholder, p)) != std::string::npos) {
            body_html.replace(p, placeholder.size(), img_tag);
            p += img_tag.size();
        }
    }

    // 5. 包装为完整 HTML（锚点 id 已注入，目录由外部处理）
    // [TOC] / <!-- TOC --> 占位文本已在解析前移除（见函数开头 0b）。

    // 6. 包装为完整 HTML
    // 预览基准字体（编辑器 editor_font）放在候选列表首位，实现"预览跟随编辑器
    // 字体"；后续候选保留，供导出到浏览器时在没有该字体的机器上兜底。
    std::string body_fonts = "'Microsoft YaHei', 'Segoe UI', Arial, Helvetica, sans-serif";
    std::string code_fonts = "'Consolas', 'Courier New', monospace";
    if (!base_font.empty()) {
        std::string safe_font = css_font_literal(base_font);
        if (!safe_font.empty()) {
            body_fonts = "'" + safe_font + "', " + body_fonts;
            code_fonts = "'" + safe_font + "', " + code_fonts;
        }
    }
    std::ostringstream html;
    html << "<!DOCTYPE html>\n<html>\n<head>\n"
         << "<meta charset=\"utf-8\">\n"
         << "<style>\n"
         << "/* 缩放基准：根元素字号取容器给的 get_default_font_size()\n"
         << "   （16 * 字体缩放）。下面所有长度一律用相对单位（em / rem /\n"
         << "   百分比），字号、行高、段距、内边距才会随同一基准同步放大。\n"
         << "   旧版 body 写死 font-size:16px、间距写死 px，缩放时只有字号\n"
         << "   变大而行高/间距不动，文字就会上下压叠。 */\n"
         << "html { font-size: 100%; }\n"
         << "/* 行高必须落在整数像素上：16 x 1.6 = 25.6px 不是整数，\n"
         << "   逐行累加再取整会让间隔在 26/25 之间交替；\n"
         << "   16 x 1.625 = 26.0px，累加永远是整数，间隔恒定 26。 */\n"
         << "* { line-height: 1.625; }\n"
         << "/* 块级元素默认外边距清零：必须用标签选择器，不能靠 *。\n"
         << "   litehtml 自带样式表(master_css.h)里 p{margin:1em 0}、\n"
         << "   h1{margin:.67em 0}、blockquote{1em}、hr{.5em} 都是标签\n"
         << "   选择器(特异性 0-0-1)，而 * 是 0-0-0，压根盖不住它们 ——\n"
         << "   结果顶层段落被 body>*+* 设成 8px、嵌套段落和标题却仍是\n"
         << "   1em / 0.67em，行间隔因此忽大忽小。这里显式清零，间距\n"
         << "   统一交给下面的 * + * 规则。 */\n"
         << "body, p, ul, ol, li, dl, dt, dd, blockquote, pre, table, hr,\n"
         << "h1, h2, h3, h4, h5, h6, figure, div { margin: 0; }\n"
         << "body {\n"
         << "  font-family: " << body_fonts << ";\n"
         << "  font-size: 100%;\n"
         << "  color: #222;\n"
         << "  padding: 1.25rem;\n"
         << "  margin: 0;\n"
         << "  background: #fff;\n"
         << "  word-wrap: break-word;\n"
         << "  overflow-wrap: break-word;\n"
         << "  word-break: break-word;\n"
         << "}\n"
         << "/* 块级元素之间留 8px 呼吸（仅限结构性块：标题/代码块/表格/\n"
         << "   引用/分隔线/提示框等）。 */\n"
         << "body > * + *,\n"
         << "blockquote > * + *,\n"
         << "li > * + *,\n"
         << "td > * + *,\n"
         << "th > * + *,\n"
         << "div.admonition > * + * { margin-top: 0.5rem; }\n"
         << "li + li { margin-top: 0.5rem; }\n"
         << "/* 正文级文本流不加任何额外间距：行间隔一律只由 line-height\n"
         << "   (16px x 1.625 = 26px) 决定。这样\"段内硬换行<br>\"、\"单元格内\n"
         << "   自动折行\"、\"段与段之间\"、\"列表项之间\"四种间距全部相同，\n"
         << "   不会出现同一片普通文字忽紧忽松。\n"
         << "   注意顺序：p+p (0-0-2) 特异性高于上面的 body>*+* (0-0-1)，\n"
         << "   所以能覆盖它，而 h2+p / p+pre 等仍保留 8px。 */\n"
         << "p + p, li + li { margin-top: 0; }\n"
         // 行内元素不吃块间距：上面的 `li > * + *` / `td > * + *` 之类规则
         // 会把「紧随 <strong> 的行内 <code>」也选中，给它加 8px margin-top。
         // litehtml 把行内元素的 margin 一起算进背景盒（content_offset_height），
         // 于是同一个 <code> 在脚注里比正文高 8px（实测 25 vs 17）、色块还会
         // 上下错位（实测 y 偏移 -4）。行内元素不该有垂直外边距，这里归零。
         // 特异性 0-0-1 与 `li > * + *` 相同，靠「更靠后」获胜。
         << "code, strong, em, b, i, u, s, del, a, span, mark, img,\n"
         << "sup, sub { margin: 0; }\n"
         << "a { color: #0366d6; text-decoration: underline; }\n"
         // 悬停变红：只影响链接自身文字（不重排），litehtml 在鼠标进入/
         // 离开链接时重算一次样式，见 ViewWidget::update_hover()。
         << "a:hover { color: #d73a49; }\n"
         << "ul, ol { padding-left: 2rem; }\n"
         << "/* 行内 code 的上下 padding 必须为 0。\n"
         << "   code 是 inline，litehtml 会把行内元素的纵向 padding/margin\n"
         << "   都算进行盒与背景盒高度：正文行高 26px，带纵向 padding 的\n"
         << "   行会被撑高、色块也跟着变厚。保留左右 padding，只清纵向。 */\n"
         // 行内 code 的字号必须用相对单位。固定 px（曾为 14px）时，
         // 正文里刚好等于 16px x 0.875，看着没问题；但标题会放大到
         // h2=24px / h1=32px，code 仍是 14px，色块只有 15px 高，在
         // 24px 的标题文字中间"特别矮"（实测：h2 内 code 15px vs 标题
         // 行高 39px）。改成 0.875em 后 code 随父元素缩放——
         // h1→28px、h2→21px、h3→17.5px、正文 16px→14px，任何语境下
         // 都比周围文字小 12.5%，与浏览器一致；pre 内仍是 16x0.875=14。
         << "code { background: #f0f0f0; padding: 0 0.375rem; border-radius: 0.1875rem;\n"
         << "  font-family: " << code_fonts << "; font-size: 0.875em; }\n"
         << "pre { background: #f6f8fa; padding: 1rem; border-radius: 0.375rem;\n"
         << "  border: 1px solid #e1e4e8; white-space: pre-wrap; word-break: break-word; }\n"
         << "pre code { display: block; background: none; padding: 0; border-radius: 0; white-space: pre-wrap; word-break: break-word; }\n"
         << "h1 { font-size: 2em; font-weight: bold; }\n"
         << "h2 { font-size: 1.5em; font-weight: bold; }\n"
         << "h3 { font-size: 1.25em; font-weight: bold; }\n"
         << "h4 { font-size: 1em; font-weight: bold; }\n"
         << "h5 { font-size: 0.875em; font-weight: bold; }\n"
         << "h6 { font-size: 0.85em; font-weight: bold; }\n"
         // 标题内的行内 code 不再缩小。行内 code 全局是 0.875em（正文
         // 16px→14px，视觉上刚好），但标题字号被放大到 h1=32/h2=24 后，
         // 0.875em 只剩 28/21px，与同一行的粗体、斜体相比"明显更小"
         // （2026-10-20 用户实测反馈）。标题里的代码属于强调，跟随标题
         // 字号即可，所以这里用 1em 覆盖。
         << "h1 code, h2 code, h3 code, h4 code, h5 code, h6 code { font-size: 1em; }\n"
         << "table { border-collapse: collapse; border-spacing: 0; }\n"
         << "th, td { border: 1px solid #dfe2e5; padding: 0.375rem 0.8125rem; }\n"
         << "th { background: #f6f8fa; }\n"
         << "blockquote { border-left: 4px solid #dfe2e5; padding: 0 1em;\n"
         << "  color: #6a737d; }\n"
         << "img { max-width: 100%; display: block; }\n"
         << "sup { vertical-align: super; font-size: smaller; }\n"
         << "sub { vertical-align: sub; font-size: smaller; }\n"
          << ".formula-img { display: block; margin: 0 auto; max-width: 90%; }\n"
          << ".math-inline { display: inline; vertical-align: middle; }\n"
          << ".mermaid-img { max-width: 100%; height: auto; display: block; }\n"
          << "/* 垂直 padding 不给：inline 元素的上下 padding 会被计进行框，\n"
          << "   使含 ==高亮== 的表格行比其它行高一截，看起来像行距不齐。 */\n"
          << "/* mark 保持 inline（不是 inline-block）：litehtml 的行内背景盒\n"
          << "   高度取字体度量（ascent+descent），与 line-height 无关 —— 这\n"
          << "   正是浏览器里荧光笔的观感（16px 字号实测 17px 高）。若改成\n"
          << "   inline-block，背景会撑成整行高（实测 26px），比同一句里的\n"
          << "   <code> 色块高 9px，两种色块高矮不一。\n"
          << "   旧注释称「跨行 inline 的背景 y 偏移一个行高」，在 0.10 上\n"
          << "   复测不成立：换行后每片段高 17、相邻片段 y 间距恒 26，引用/\n"
          << "   列表/表格内均正确，故不再用 inline-block 绕行。 */\n"
          << "mark, .highlight { background: #ffff8c; padding: 0 0.25rem; }\n"
          << "del, s { text-decoration: line-through; }\n"
          << ".task-list-item { list-style: none; }\n"
          << "ul ul { list-style-type: circle; }\n"
          << "ul ul ul { list-style-type: square; }\n"
          << "ol ol { list-style-type: lower-roman; }\n"
          << "ol ol ol { list-style-type: lower-alpha; }\n"
          << ".footnotes { margin-top: 2em; padding-top: 1em; border-top: 1px solid #ddd; font-size: 0.875rem; color: #666; }\n"
         << ".footnotes li { margin-bottom: 0.25rem; }\n"
         << "/* 脚注回流箭头：FLTK 的 fl_draw() 只按 face 用【单个】字体绘制，\n"
         << "   没有 CSS 那种逐字符字体回退。字体缺 U+2199 字形时不是回退到\n"
         << "   符号字体，而是直接画一个方框（豆腐块）。实测微软雅黑/Segoe UI\n"
         << "   本身都有该字形，但预览字体由用户在 View > Font 里选，换成不含\n"
         << "   箭头字形的字体（等宽/手写体等）就必然出现方块。故显式指定符号\n"
         << "   字体族，让该字符有确定归属。Segoe UI Symbol 是 Windows 自带且\n"
         << "   覆盖 U+2199；找不到时下面的 sans-serif 至少不会更糟。 */\n"
         << ".footnote-backref { font-family: 'Segoe UI Symbol', 'Segoe UI', sans-serif; }\n"
         << "div.admonition { padding: 0.5rem 1rem; border-left: 4px solid #0969da; background: #f0f6ff; }\n"
         << "div.admonition-note { border-left: 4px solid #0969da; background: #f0f6ff; padding: 0.5rem 1rem; }\n"
         << "div.admonition-tip { border-left: 4px solid #1a7f37; background: #dafbe1; padding: 0.5rem 1rem; }\n"
         << "div.admonition-important { border-left: 4px solid #8250df; background: #fbefff; padding: 0.5rem 1rem; }\n"
         << "div.admonition-warning { border-left: 4px solid #bf8700; background: #fff8c5; padding: 0.5rem 1rem; }\n"
         << "div.admonition-caution { border-left: 4px solid #cf222e; background: #ffebe9; padding: 0.5rem 1rem; }\n"
          << "p.admonition-title { font-weight: bold; margin: 0 0 0.25rem 0; }\n"
          << "</style>\n</head>\n<body>\n"
         << body_html
         << "\n</body>\n</html>\n";

    std::string html_str = html.str();
    pp.mark("wrap html");

    // 注意：这里【绝不】做远程图片本地化。
    // md_to_html() 是渲染与导出两条路径共用的，产出的 HTML 有两个消费者，
    // 它们解析相对路径的基准完全不同：
    //   · 预览容器 MyContainer::resolve_image_path() —— 以【源文档目录】
    //     （setBaseUrl 传入的 doc_dir）为基准；
    //   · 浏览器/导出 —— 以【build_dir】为基准。
    // 曾经在这里调 localize_remote_images()，把远程 URL 改写成一串
    // "pecia_img_xxxxxx.png" 之类的相对文件名并拷进 build_dir。预览容器
    // 拿到这种相对路径会去源文档目录找，那里根本没有这些文件 —— 所有在线
    // 图片一起断链。更糟的是改写后 URL 不再是 http 开头，
    // is_remote_url() 为 false，容器连下载分支都不再进，重渲染也救不回来。
    // （首次打开看起来正常，是因为那一刻缓存还没生成、远程 URL 被原样
    //   保留；之后每次重新渲染缓存都在，就全挂。）
    // 本地化只属于"落盘"场景，由调用方自己做：
    //   · MainWindow::openPreviewInBrowser → localizeRemoteImagesInIndexHtml()
    //   · MainWindow::exportHtmlToFile     → localize_remote_images(..., fetch)

    // 7. 把本地相对图片拷贝进 build_dir（保留相对路径结构）：
    //    浏览器打开 index.html 时按相对路径解析，图片完整显示。
    //    仅处理非 URL、非绝对路径的本地相对引用；公式/meimaid 为绝对路径，跳过。
    if (!doc_dir.empty() && !build_dir.empty()) {
        std::string docBase = doc_dir;
        for (auto& c : docBase) if (c == '/') c = '\\';
        // 归一成"带尾分隔符的目录"：契约是 doc_dir 指向文档所在目录，但实际
        // 传进来的形态有两种（下面第 2 种正是曾经把浏览器打开路径弄坏的元凶）：
        //   A) 文件全路径  "...\ex1.markdown\ex1.md"   ← exportHtmlToFile / e2e
        //   B) 目录 + 尾分隔符 "...\ex1.markdown\"     ← MainWindow 预览路径
        // 早先直接拼一级，形态 A 得到 "...\ex1.md\sample-png.png"（多一层文件
        // 名）；后来改成"先无条件弹掉尾分隔符、再无条件砍掉最后一级"，形态 A
        // 对了，形态 B 却把**目录名本身**吃掉一层（"...\ex1.markdown\" →
        // "...\build\"），于是又找不到文件 —— 表现为「导出正常、但在浏览器里
        // 打开时本地图片全断」。故必须先判形态再动手。
        bool wasDir = !docBase.empty() &&
                      (docBase.back() == '\\' || docBase.back() == '/');
        while (!docBase.empty() && (docBase.back() == '\\' || docBase.back() == '/'))
            docBase.pop_back();
        if (!wasDir) {                          // 形态 A：砍掉文件名
            size_t sep = docBase.find_last_of('\\');
            docBase = (sep == std::string::npos) ? std::string()
                                                : docBase.substr(0, sep + 1);
        } else if (!docBase.empty()) {
            docBase += '\\';                    // 形态 B：原样保留目录名
        }

        namespace fs = std::filesystem;
        std::error_code baseEc;
        const fs::path docRoot = fs::weakly_canonical(pathutil::fromUtf8(docBase), baseEc);
        if (baseEc) {
            if (overwrite_local_images && asset_error) *asset_error = true;
            imagePolicyLog("denied: invalid document directory");
        }
        auto withinDirectory = [](const fs::path& candidate, const fs::path& root) {
            auto ci = candidate.begin(), ri = root.begin();
            for (; ri != root.end(); ++ri, ++ci) {
                if (ci == candidate.end()) return false;
                std::string a = ci->u8string(), b = ri->u8string();
                for (char& c : a) c = (char)tolower((unsigned char)c);
                for (char& c : b) c = (char)tolower((unsigned char)c);
                if (a != b) return false;
            }
            return true;
        };

        std::set<std::string> copied;
        for (const HtmlImageSource& image : collect_img_sources(html_str)) {
            std::string src = image.raw;
            const std::string srcLower = lower_ascii(src);
            if (srcLower.find("://") != std::string::npos ||
                srcLower.compare(0, 5, "data:") == 0) continue;
            src = url_decode(src);
            if (src.empty()) continue;
            std::error_code ec;
            fs::path source;
            bool generated = false;
            if (src.size() >= 2 && src[1] == ':' &&
                (src[0] == '\\' || src[0] == '/') == false) {
                // Absolute generated formula/mermaid paths were injected by
                // this same function. Do not copy them again; just ensure
                // they stay inside their dedicated build subdirectory.
                for (const char* leaf : {"formulas", "mermaid"}) {
                    const fs::path generatedRoot = fs::weakly_canonical(
                        pathutil::fromUtf8(build_dir + "\\" + leaf), ec);
                    const fs::path candidate = fs::weakly_canonical(
                        pathutil::fromUtf8(src), ec);
                    if (!ec && withinDirectory(candidate, generatedRoot)) {
                        generated = true;
                        break;
                    }
                }
                if (generated) continue;
            }
            if (src.compare(0, 2, "\\\\") == 0 || src.compare(0, 2, "//") == 0 ||
                src[0] == '/' || src[0] == '\\' ||
                (src.size() >= 2 && src[1] == ':')) {
                imagePolicyLog("denied: absolute/UNC path");
                if (overwrite_local_images && asset_error) *asset_error = true;
                continue;
            }
            if (!local_image_extension(src)) {
                imagePolicyLog("denied: non-image extension");
                continue;
            }

            source = fs::weakly_canonical(pathutil::fromUtf8(docBase + src), ec);
            if (!ec) source = source.lexically_normal();
            if (ec || baseEc || !withinDirectory(source, docRoot)) {
                imagePolicyLog("denied: outside document directory");
                if (overwrite_local_images && asset_error) *asset_error = true;
                continue;
            }
            bool hidden = false;
            auto rootIt = docRoot.begin();
            auto sourceIt = source.begin();
            for (; rootIt != docRoot.end(); ++rootIt, ++sourceIt) {}
            for (; sourceIt != source.end(); ++sourceIt) {
                const std::string part = sourceIt->filename().string();
                if (!part.empty() && part[0] == '.') hidden = true;
            }
            const DWORD sourceAttrs = GetFileAttributesW(source.wstring().c_str());
            if (sourceAttrs != INVALID_FILE_ATTRIBUTES &&
                (sourceAttrs & FILE_ATTRIBUTE_HIDDEN)) hidden = true;
            if (hidden) {
                imagePolicyLog("denied: hidden path component");
                continue;
            }
            if (!fs::is_regular_file(source, ec)) {
                // 导出契约（既有测试钉死）：素材缺失要报 asset_error，宁可
                // 不出残缺页面，也不能静默产出一个断图页面覆盖旧产物。
                if (overwrite_local_images) {
                    if (asset_error) *asset_error = true;
                    errno = ENOENT;
                }
                continue;
            }
            std::string ext = lower_ascii(source.extension().string());
            if (!looks_like_image_file(source.wstring(), ext)) {
                imagePolicyLog("denied: content does not match image type");
                if (overwrite_local_images && asset_error) *asset_error = true;
                continue;
            }

            std::string rel = src;
            for (char& c : rel) if (c == '/') c = '\\';
            // Validate the DESTINATION, not just the source: src may contain
            // img/../../outside.png while still resolving inside docRoot in
            // one direction and escaping build_dir in the other. Lexical
            // normalization retains legal in-root forms such as img/../logo.png.
            fs::path buildRoot = fs::weakly_canonical(
                pathutil::fromUtf8(build_dir), ec);
            if (ec || baseEc) {
                if (overwrite_local_images && asset_error) *asset_error = true;
                continue;
            }
            const fs::path dstPathFs = (buildRoot / pathutil::fromUtf8(rel)).lexically_normal();
            if (!withinDirectory(dstPathFs, buildRoot)) {
                imagePolicyLog("denied: destination outside build directory");
                if (overwrite_local_images && asset_error) *asset_error = true;
                continue;
            }
            const std::string dstPath = dstPathFs.u8string();
            auto slash = dstPath.find_last_of("\\");
            if (slash != std::string::npos)
                create_dirs_recursive(dstPath.substr(0, slash));

            if (copied.insert(rel).second) {
                bool copyOk = true;
                if (overwrite_local_images) {
                    copyOk = copyFileAtomic(source.u8string(), dstPath);
                } else {
                    // Preview refresh: same bytes/size reuse; otherwise use the
                    // same atomic replacement as export to avoid partial files.
                    bool sameSize = false;
                    std::error_code srcSizeEc, dstSizeEc;
                    const auto ss = fs::file_size(source, srcSizeEc);
                    const auto ds = fs::file_size(pathutil::fromUtf8(dstPath), dstSizeEc);
                    if (!srcSizeEc && !dstSizeEc && ss == ds) sameSize = true;
                    if (!sameSize) copyOk = copyFileAtomic(source.u8string(), dstPath);
                }
                if (!copyOk) {
                    if (asset_error) *asset_error = true;
                    continue;
                }
                imagePolicyLog("copied local image");
            }
        }
    }

    // 8. 完整 HTML 写入 build_dir/index.html（浏览器打开入口）。
    //    写盘副本先净化：Markdown 内嵌的 <script>/<iframe>/事件属性/
    //    javascript: 等原样进入 file:// 页面会在浏览器执行；内嵌
    //    litehtml 预览不执行脚本，所以只净化浏览器副本，返回值不变。
    if (write_index && !build_dir.empty() &&
        !(overwrite_local_images && asset_error && *asset_error)) {
        std::string browserHtml = html_str;
        sanitizeBrowserHtml(browserHtml);
        std::string indexPath = build_dir + "\\index.html";
        writeHtmlFileAtomic(browserHtml, indexPath);
    }

    return html_str;
}

// ---------------------------------------------------------------------------
// 轻量标题提取（extractOutlineHeadings）
//
// 为什么不用 md_to_html 顺带拿：那条路要跑公式/mermaid FFI 渲染、写 PNG、
// 拼整页 HTML——面板只是想显示个目录，尤其预览关闭时根本没理由拉起整条
// 渲染链。这里只调 md_parse 收集 MD_BLOCK_H，成本是一次纯 C 解析。
//
// V-12: 与 md_to_html 共用同一个标题收集器 collect_markdown_headings，并且
// 使用同一套 [TOC] 屏蔽规则（blank_toc_markers），所以锚点编号 toc-N 在
// 两条路径上逐条一致：空标题/纯图片标题/原生 HTML <hN>/# [TOC] 都不再分叉。
// 屏蔽用空格保持字节偏移，行号仍是原文行号（1-based）。
// ---------------------------------------------------------------------------
void extractOutlineHeadings(const std::string& markdown,
                            std::vector<PreviewHeading>& headings)
{
    headings.clear();
    std::string md = markdown;
    blank_toc_markers(md);
    std::vector<CollectedHeading> collected;
    collect_markdown_headings(md, collected, nullptr);
    headings.reserve(collected.size());
    for (size_t i = 0; i < collected.size(); ++i)
    {
        PreviewHeading h;
        h.level = collected[i].level;
        h.text = collected[i].text;
        h.id = "toc-" + std::to_string(i);
        h.line = collected[i].line;   // 行号计算基于同长度副本，等于原文行号
        headings.push_back(std::move(h));
    }
}

// 去掉首尾空白/CRLF 后剩下的内容
static std::string trimLine(const std::string &s)
{
    const size_t first = s.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return std::string();
    const size_t last = s.find_last_not_of(" \t\r\n");
    return s.substr(first, last - first + 1);
}

// setext 下划线：整行由 '=' 或 '-' 构成（至少一个）
static bool isSetextUnderline(const std::string &s)
{
    const std::string t = trimLine(s);
    if (t.empty()) return false;
    const char c = t[0];
    if (c != '=' && c != '-') return false;
    for (char ch : t)
        if (ch != c) return false;
    return true;
}

bool isHeadingSourceLine(const std::string &rawLine, const std::string &label,
                         const std::string &nextLine)
{
    if (label.empty()) return false;
    const std::string body = trimLine(rawLine);
    if (body.empty()) return false;

    size_t i = 0;
    while (i < body.size() && body[i] == '#') ++i;   // 数行首井号
    if (i > 0) {                                     // ATX：## 标题
        const size_t b = body.find_first_not_of(" \t", i);
        if (b == std::string::npos) return false;
        return body.compare(b, body.size() - b, label) == 0;
    }
    // 非 '#' 行：只有紧跟 setext 下划线时才是 setext 标题的正文行
    if (!isSetextUnderline(nextLine)) return false;
    return body == label;
}
