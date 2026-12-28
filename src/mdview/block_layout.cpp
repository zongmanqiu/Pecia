#include "block_layout.h"

// gumbo.h 无条件 #define _CRT_SECURE_NO_WARNINGS，而 Pecia 目标在命令行也定义了
// 同一个宏 —— 两者相遇就是 C4005（宏重定义）。先撤掉命令行那份，让 gumbo 自己
// 定义即可；本文件不调用任何需要该宏的 CRT 函数。
#ifdef _CRT_SECURE_NO_WARNINGS
#undef _CRT_SECURE_NO_WARNINGS
#endif
#include <gumbo.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

namespace pecia {
namespace {

// 单块最低高度：极小的块（比如只有一行空白的 <hr>）按字节估会得到 0 px，
// 0 高度会让 offset 重叠、block_at() 的二分失去意义。
constexpr int kMinBlockHeight = 16;

// 块首占位元素。
//
// 预览 CSS 用 `body > * + * { margin-top: 8px }` 统一顶层块间距，而分块后每块
// 的第一个元素在它自己的 document 里没有前兄弟 —— 于是每个块边界都会少 8px。
// 42 块就是 42 处「段落贴得太近」。塞一个零高、零边距的空 div 当首子元素，
// 真实的首元素就重新获得 8px margin-top，与全量路径逐像素一致。
// 它自己必须 height/margin/padding/line-height 全 0：只要占了 1px，边界就会多出来。
constexpr const char* kGapPlaceholder =
    "<div style=\"height:0;margin:0;padding:0;border:0;line-height:0;font-size:0\"></div>\n";

// 顶层元素在源码里的字节区间。
struct Span {
    size_t begin = 0;
    size_t end = 0;
    // 可选外壳：块 HTML 里把原文 [begin,end) 包在 open … close 之间。
    // 只有「被切开的 <pre>」用它 —— 每一片都要自带 <pre><code> 包裹，
    // 否则切出来的只是裸文本行，没有代码块背景与等宽字体。
    std::string open;
    std::string close;
    // 切开的 <pre> 首片：open 对应的源码起点 [openBegin, begin)，
    // 供覆盖度自检识别这段已被外壳覆盖、并非被跳过的可见源码。
    size_t openBegin = std::string::npos;
    // 预算判定用的字节数：包装也算成本（每片都重复一份开始标签）。
    size_t cost() const { return (end - begin) + open.size() + close.size(); }
};

// void 元素（<br> <hr> <img>）没有结束标签，gumbo 的 end_pos 为空；此时从
// 起始位置向后找闭合本标签的 '>'（要跳过引号内的 '>'，例如 alt="a>b"）。
// 不处理这一条会静默丢掉整篇文档里的所有 <br>/<img> —— 原型阶段实测丢了 1081 个。
size_t element_end_offset(const std::string& html, const GumboNode* n)
{
    unsigned start = n->v.element.start_pos.offset;
    unsigned end = n->v.element.end_pos.offset;
    size_t tail = n->v.element.original_end_tag.length;
    if (start == 0 && end == 0) return 0;   // parser-inserted node: 源码里不存在
    if (end > start) return (size_t)end + tail;

    size_t i = start;
    char quote = 0;
    while (i < html.size())
    {
        char c = html[i];
        if (quote) { if (c == quote) quote = 0; }
        else if (c == '"' || c == '\'') quote = c;
        else if (c == '>') return i + 1;
        ++i;
    }
    return 0;
}

bool ascii_space(unsigned char c)
{
    return c <= ' ' || c == 0x7f;
}

bool starts_with_ci(const std::string& s, size_t at, const char* lit)
{
    for (size_t k = 0; lit[k]; ++k)
    {
        if (at + k >= s.size()) return false;
        const unsigned char a = (unsigned char)s[at + k];
        const unsigned char b = (unsigned char)lit[k];
        if (std::tolower(a) != std::tolower(b)) return false;
    }
    return true;
}

bool equals_ci(const std::string& s, size_t begin, size_t end, const char* lit)
{
    const size_t len = strlen(lit);
    if (end - begin != len) return false;
    for (size_t k = 0; k < len; ++k)
        if (std::tolower((unsigned char)s[begin + k]) != std::tolower((unsigned char)lit[k]))
            return false;
    return true;
}

// 开始标签的 '>'：跳过属性引号内的 '>'（title="a>b"）。limit 是搜索上界
// （不含）；返回 '>' 的下标，找不到/引号未闭合返回 npos。
size_t tag_end_quoted(const std::string& html, size_t lt, size_t limit)
{
    if (limit > html.size()) limit = html.size();
    char quote = 0;
    for (size_t i = lt + 1; i < limit; ++i)
    {
        const char c = html[i];
        if (quote) { if (c == quote) quote = 0; }
        else if (c == '"' || c == '\'') quote = c;
        else if (c == '>') return i;
    }
    return std::string::npos;
}

// 在 [from, limit) 内找 <name ...> 的开始标签（大小写不敏感，标签名后必须
// 是空白/'/'/'>'，不能把 <codex>/<data-code> 当成 <code>）。
size_t find_open_tag_ci(const std::string& html, const char* name,
                        size_t from, size_t limit)
{
    if (limit > html.size()) limit = html.size();
    const size_t nameLen = strlen(name);
    size_t i = from;
    while (i < limit)
    {
        const size_t lt = html.find('<', i);
        if (lt == std::string::npos || lt >= limit) return std::string::npos;
        const size_t after = lt + 1 + nameLen;
        if (lt + 1 < limit && html[lt + 1] != '/' && html[lt + 1] != '!' &&
            lt + 1 + nameLen <= limit && starts_with_ci(html, lt + 1, name))
        {
            const unsigned char boundary =
                after < html.size() ? (unsigned char)html[after] : (unsigned char)'>';
            if (boundary == '>' || boundary == '/' || ascii_space(boundary))
                return lt;
        }
        i = lt + 1;
    }
    return std::string::npos;
}

// 在 [from, limit) 内找 </name ...> 的闭合标签（大小写不敏感、标签名定界）。
size_t find_close_tag_ci(const std::string& html, const char* name,
                         size_t from, size_t limit)
{
    if (limit > html.size()) limit = html.size();
    const size_t nameLen = strlen(name);
    size_t i = from;
    while (i < limit)
    {
        const size_t lt = html.find("</", i);
        if (lt == std::string::npos || lt >= limit) return std::string::npos;
        const size_t after = lt + 2 + nameLen;
        if (lt + 2 + nameLen <= limit && starts_with_ci(html, lt + 2, name))
        {
            const unsigned char boundary =
                after < html.size() ? (unsigned char)html[after] : (unsigned char)'>';
            if (boundary == '>' || boundary == '/' || ascii_space(boundary))
                return lt;
        }
        i = lt + 2;
    }
    return std::string::npos;
}

// 给开始标签追加内联 style。已带 style 属性就并到原值末尾（内联样式优先级
// 高于样式表里的 `pre { ... }`，这正是覆盖 padding/border 所需要的）。
// V-10: 按属性名边界且大小写不敏感定位真正的 style 属性，不再用子串
// find("style=\"")（会误配 data-style="..." 并把压缩样式写进 data-style）。
std::string with_style(const std::string& tag, const std::string& extra)
{
    if (tag.empty() || extra.empty()) return tag;
    std::string out = tag;
    const size_t gt = out.rfind('>');
    if (gt == std::string::npos) return out;

    size_t p = 1;
    while (p < gt && (isalnum((unsigned char)out[p]) || out[p] == '-' ||
                      out[p] == '_' || out[p] == ':')) ++p;
    while (p < gt)
    {
        while (p < gt && (ascii_space((unsigned char)out[p]) || out[p] == '/')) ++p;
        if (p >= gt) break;
        const size_t nameStart = p;
        while (p < gt && (isalnum((unsigned char)out[p]) || out[p] == '-' ||
                          out[p] == '_' || out[p] == ':')) ++p;
        if (p == nameStart) { ++p; continue; }
        const bool isStyle = equals_ci(out, nameStart, p, "style");

        size_t q = p;
        while (q < gt && ascii_space((unsigned char)out[q])) ++q;
        if (q >= gt || out[q] != '=') { continue; }   // boolean attr
        ++q;
        while (q < gt && ascii_space((unsigned char)out[q])) ++q;
        if (q >= gt) break;

        if (out[q] == '"' || out[q] == '\'')
        {
            const char quote = out[q];
            const size_t close = out.find(quote, q + 1);
            if (isStyle)
            {
                if (close == std::string::npos || close >= gt) break;
                out.insert(close, ";" + extra);
                return out;
            }
            if (close == std::string::npos || close >= gt) break;
            p = close + 1;
        }
        else
        {
            size_t ve = q;
            while (ve < gt && !ascii_space((unsigned char)out[ve]) && out[ve] != '/') ++ve;
            if (isStyle)
            {
                out.insert(ve, ";" + extra);
                return out;
            }
            p = ve;
        }
    }
    out.insert(gt, " style=\"" + extra + "\"");
    return out;
}

// V-11: 顶层 span 之间的源码空隙只允许是空白或 HTML 注释。任何可见字符
// （尤其是 <body> 直属裸文本）不在 span 内就说明切分会丢内容，必须退回全量。
bool only_whitespace_or_comments(const std::string& html, size_t begin, size_t end)
{
    if (begin > end || end > html.size()) return false;
    size_t i = begin;
    while (i < end)
    {
        const unsigned char c = (unsigned char)html[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f')
        {
            ++i;
            continue;
        }
        if (i + 4 <= end && html.compare(i, 4, "<!--") == 0)
        {
            const size_t close = html.find("-->", i + 4);
            if (close == std::string::npos || close + 3 > end) return false;
            i = close + 3;
            continue;
        }
        return false;
    }
    return true;
}

// 把一个超预算的 <pre> 按行切成若干片，每片自带 <pre><code> 外壳。
//
// 为什么必须切：3000 行的代码块是一个顶层元素，只在顶层断刀的话它永远独占
// 一块 —— 实测 405 KB 的 md 打开后 RSS 仍 235 MB，分块等于没生效。
//
// 为什么按行切是安全的：<pre> 内行高固定、不参与流式布局反馈，切点落在 '\n'
// 上不会改变任何一行的排版结果；唯一的副作用是每片会重复一份 pre 的
// padding(16px)/border(1px)/圆角，所以按首/中/末三种形态用内联样式把它们压掉，
// 让 N 片拼起来与原来的一整块逐像素一致。
bool split_pre_element(const std::string& html, size_t preBegin, size_t preEnd,
                       size_t budget, std::vector<Span>& out)
{
    // 开始标签 [preBegin, preTagEnd)
    const size_t preTagGt = tag_end_quoted(html, preBegin, preEnd);
    if (preTagGt == std::string::npos) return false;
    const size_t preTagEnd = preTagGt + 1;
    const std::string preOpen = html.substr(preBegin, preTagEnd - preBegin);

    // 内容必须在 <code> 里：切完补回 <code> 才能保持字体与背景规则不变。
    // V-10: 找标签按标签名边界（不误配 <codex>/<data-code>），找结束 '>' 跳过
    // 属性引号内的 '>'（<code title="a -> b"> 不能被截在 "a >" 处）。
    size_t codeAt = find_open_tag_ci(html, "code", preTagEnd, preEnd);
    if (codeAt == std::string::npos) return false;
    const size_t codeGt = tag_end_quoted(html, codeAt, preEnd);
    if (codeGt == std::string::npos) return false;
    const size_t codeTagEnd = codeGt + 1;
    size_t codeClose = find_close_tag_ci(html, "code", codeTagEnd, preEnd);
    if (codeClose == std::string::npos || codeClose <= codeTagEnd) return false;
    // 首片的外壳只重建 <pre> 与 <code> 开始标签；两者之间的可见源码不能丢。
    if (!only_whitespace_or_comments(html, preTagEnd, codeAt)) return false;
    const std::string codeOpen = html.substr(codeAt, codeTagEnd - codeAt);

    // 按行切分（每行含行尾 '\n'，最后一行可能没有）
    std::vector<std::pair<size_t, size_t>> lines;
    for (size_t p = codeTagEnd; p < codeClose;)
    {
        size_t nl = html.find('\n', p);
        if (nl == std::string::npos || nl + 1 > codeClose)
        {
            lines.push_back({p, codeClose});
            break;
        }
        lines.push_back({p, nl + 1});
        p = nl + 1;
    }
    // 少于两行、或切开后并不比原来小，都不值得切。
    if (lines.size() < 8) return false;

    // 贪心按预算分行成段。单行就超预算时让它独占一段（无法再切）。
    std::vector<std::pair<size_t, size_t>> parts;   // 每段的行索引区间 [lo, hi)
    for (size_t i = 0; i < lines.size();)
    {
        size_t j = i, acc = 0;
        while (j < lines.size())
        {
            const size_t len = lines[j].second - lines[j].first;
            if (j > i && acc + len > budget) break;
            acc += len;
            ++j;
        }
        parts.push_back({i, j});
        i = j;
    }
    if (parts.size() < 2) return false;

    const size_t n = parts.size();
    for (size_t k = 0; k < n; ++k)
    {
        // 首片保上边、末片保下边，中间片两边都压成 0；圆角同理。
        std::string extra;
        if (k == 0)
            extra = "margin-bottom:0;padding-bottom:0;border-bottom-width:0;"
                    "border-bottom-left-radius:0;border-bottom-right-radius:0";
        else if (k + 1 == n)
            extra = "margin-top:0;padding-top:0;border-top-width:0;"
                    "border-top-left-radius:0;border-top-right-radius:0";
        else
            extra = "margin-top:0;margin-bottom:0;padding-top:0;padding-bottom:0;"
                    "border-top-width:0;border-bottom-width:0;border-radius:0";

        Span s;
        s.begin = lines[parts[k].first].first;
        s.end = lines[parts[k].second - 1].second;
        s.open = with_style(preOpen, extra) + codeOpen;
        s.close = "</code></pre>";
        // 末片直接保留原文 [codeClose, preEnd) 的 </code></pre>：既不漏覆盖这段
        // 源码，也让切开的 <pre> 末尾闭标签与原文逐字节一致。
        if (k + 1 == n) { s.end = preEnd; s.close.clear(); }
        if (k == 0) s.openBegin = preBegin;
        out.push_back(std::move(s));
    }
    return true;
}

// litehtml 自带的精简版 gumbo 没有 gumbo_get_elements_by_tag()，自己走一遍树。
const GumboNode* find_tag(const GumboNode* n, GumboTag tag)
{
    if (!n) return nullptr;
    if (n->type != GUMBO_NODE_ELEMENT && n->type != GUMBO_NODE_DOCUMENT) return nullptr;
    const GumboVector* kids = (n->type == GUMBO_NODE_DOCUMENT) ? &n->v.document.children
                                                               : &n->v.element.children;
    if (n->type == GUMBO_NODE_ELEMENT && n->v.element.tag == tag) return n;
    for (unsigned i = 0; i < kids->length; ++i)
        if (const GumboNode* hit = find_tag(static_cast<const GumboNode*>(kids->data[i]), tag))
            return hit;
    return nullptr;
}

const GumboNode* find_body(const GumboOutput* out)
{
    if (!out || !out->root) return nullptr;
    const GumboNode* root = out->root;
    if (root->type == GUMBO_NODE_ELEMENT) return find_tag(root, GUMBO_TAG_BODY);
    if (root->type == GUMBO_NODE_DOCUMENT)
    {
        for (unsigned i = 0; i < root->v.document.children.length; ++i)
            if (const GumboNode* hit = find_tag(
                    static_cast<const GumboNode*>(root->v.document.children.data[i]), GUMBO_TAG_BODY))
                return hit;
    }
    return nullptr;
}

}  // namespace

bool BlockLayout::split(const std::string& html)
{
    // 保留上一次的密度系数（px/KB）。
    //
    // 为什么：split() 第一行是 clear()，而 clear() 会把系数退回默认值
    // （260 px/KB）。默认值与真实密度可以差 2~3 倍（实测 5 MB 文档真实约
    // 674 px/KB），于是所有块的高度都估偏了，offset 累加出上千像素的
    // "名义空洞"——视口正好落进空洞里，那里没有任何内容可画，面板就是一片
    // 白（实测：5 MB 文档改一个字后预览空白 14 秒，打点显示目标块起点比
    // 视口低 3713 px，而视口只有 504 px 高）。
    //
    // 同一个文档改一个字，密度不会变；上次实测出来的系数正是最好的初值。
    // 换了别的文档也只是初值不够准，等实测样本一多就会被重新校准。
    const double prevPxPerKb = m_pxPerKb;
    clear();
    if (html.size() < kContentBudget * 2) return false;

    // <head>（含样式表）原样复制给每一块：块内样式必须与全量路径逐字节一致，
    // 否则分块后字号/行高/边距会莫名漂移。
    size_t bodyAt = html.find("<body");
    if (bodyAt == std::string::npos) return false;
    size_t bodyEnd = tag_end_quoted(html, bodyAt, html.size());
    if (bodyEnd == std::string::npos) return false;
    m_prefix = html.substr(0, bodyEnd + 1);
    m_suffix = "\n</body></html>\n";

    GumboOutput* out = gumbo_parse_with_options(&kGumboDefaultOptions, html.data(),
                                               (int)html.size());
    if (!out) return false;
    const GumboNode* body = find_body(out);
    if (!body)
    {
        gumbo_destroy_output(&kGumboDefaultOptions, out);
        return false;
    }

    std::vector<Span> spans;
    bool unsupported = false;
    const GumboVector& kids = body->v.element.children;
    for (unsigned i = 0; i < kids.length; ++i)
    {
        const GumboNode* n = static_cast<const GumboNode*>(kids.data[i]);
        if (!n) continue;
        // 注释/纯空白节点本来就不渲染，跳过不会丢可见内容。
        if (n->type == GUMBO_NODE_WHITESPACE || n->type == GUMBO_NODE_COMMENT)
            continue;

        // V-11: <body> 直属文本节点（原始 HTML 块里的裸文字、表格 foster
        // parenting 提上来的正文）以前被 `type != ELEMENT` 整类跳过，大文档
        // 分块后正文凭空消失。这里把非空白文本按源码区间作为独立 span 纳入
        // 分块（写入块 HTML 时原样拼接，渲染结果与全量路径一致）；拿不到
        // 可靠源码区间时返回 false 退回全量路径，绝不静默丢字。
        if (n->type == GUMBO_NODE_TEXT)
        {
            const GumboStringPiece& orig = n->v.text.original_text;
            const unsigned start = n->v.text.start_pos.offset;
            const size_t len = (size_t)orig.length;
            if (len == 0 || orig.data == nullptr)
            {
                const char* txt = n->v.text.text;
                bool blank = true;
                if (txt)
                    for (const char* q = txt; *q; ++q)
                        if (!ascii_space((unsigned char)*q)) { blank = false; break; }
                if (!blank) { unsupported = true; break; }
                continue;
            }
            if ((size_t)start > html.size() || len > html.size() - (size_t)start)
            {
                unsupported = true;
                break;
            }
            bool blank = true;
            for (size_t k = 0; k < len; ++k)
            {
                if (!ascii_space((unsigned char)html[(size_t)start + k]))
                {
                    blank = false;
                    break;
                }
            }
            if (blank) continue;
            // 源码切片必须与 gumbo 记录的原文字节一致，否则位置不可信。
            if (html.compare((size_t)start, len, orig.data, len) != 0)
            {
                unsupported = true;
                break;
            }
            Span ts;
            ts.begin = (size_t)start;
            ts.end = (size_t)start + len;
            spans.push_back(std::move(ts));
            continue;
        }

        if (n->type != GUMBO_NODE_ELEMENT && n->type != GUMBO_NODE_TEMPLATE)
        {
            // CDATA 等其它节点类型：非空就退回全量，避免任何内容静默消失。
            if (n->type == GUMBO_NODE_CDATA)
            {
                const size_t len = (size_t)n->v.text.original_text.length;
                if (len > 0) { unsupported = true; break; }
            }
            continue;
        }

        unsigned start = n->v.element.start_pos.offset;
        size_t end = element_end_offset(html, n);
        const bool hasSourceTag = n->v.element.original_tag.length > 0;
        // 不能用 start==0 过滤 parser-inserted 节点：源码里真实位于偏移 0
        // 的顶层元素也会被一起丢掉。element_end_offset 已对
        // (start==0 && end==0) 的插入节点返回 0；但带源码开始标签的元素
        // 若算不出有效结束位置，继续跳过就会丢内容，必须退回全量路径。
        if (end <= (size_t)start || end > html.size())
        {
            if (hasSourceTag) { unsupported = true; break; }
            continue;
        }
        // 超预算的 <pre>（几千行的代码块）在顶层断刀切不开，必须按行内部切。
        // 否则整篇「一个代码块」的文档永远只有 2 个 span，连分块门槛都过不去。
        if (n->v.element.tag == GUMBO_TAG_PRE &&
            end - start > kContentBudget &&
            split_pre_element(html, (size_t)start, end, kContentBudget, spans))
            continue;
        Span s;
        s.begin = (size_t)start;
        s.end = end;
        spans.push_back(std::move(s));
    }
    gumbo_destroy_output(&kGumboDefaultOptions, out);
    if (unsupported) return false;

    if (spans.size() < 4) return false;

    // 覆盖度自检（V-11 收紧）：span 必须按文档序、互不重叠，且相邻 span
    // 之间只允许出现空白与 HTML 注释（切开的 <pre> 首片自带外壳覆盖的
    // [openBegin, begin) 视为已覆盖）。旧版只比较「覆盖字节总和 ≥ 80%」，
    // 于是被跳过的裸文本占 9% 时仍判通过并把正文丢掉；现在任意一段未纳入
    // span 的可见源码都会退回全量路径，不再静默少渲染。
    {
        // 从 <body> 起始而非 spans.front().begin 起算：首片若是切开的 <pre>，
        // 它的 openBegin 指向 <pre> 开始标签，必然小于自身正文起点 begin。
        size_t cursor = m_prefix.size();
        for (const Span& s : spans)
        {
            if (s.end <= s.begin || s.begin < cursor || s.end > html.size())
            {
                clear();
                return false;
            }
            size_t gapEnd = s.begin;
            if (s.openBegin != std::string::npos)
            {
                // 切开的 <pre> 首片自带 <pre><code> 外壳，它已覆盖
                // [openBegin, begin)，只需检查 openBegin 之前的空隙。
                if (s.openBegin < cursor || s.openBegin >= s.begin)
                {
                    clear();
                    return false;
                }
                gapEnd = s.openBegin;
            }
            if (!only_whitespace_or_comments(html, cursor, gapEnd))
            {
                clear();
                return false;
            }
            cursor = s.end;
        }
    }

    // 贪心打包：只在顶层元素之间断块。
    std::string cur;
    int curN = 0;
    size_t curBytes = 0;
    for (const Span& s : spans)
    {
        const size_t fragBytes = s.cost();
        // 单个超大元素（巨型表格、未切开的 <pre>）不能切开，只能让它独占一块；
        // 因此判定条件是「已有内容且再加就超预算」，而不是「frag 本身超预算」。
        if (curN > 0 && curBytes + fragBytes > kContentBudget)
        {
            m_blocks.push_back(Block{});
            Block& b = m_blocks.back();
            b.html = m_prefix + "\n" + cur + m_suffix;
            b.bytes = curBytes;
            b.nchild = curN;
            cur.clear();
            curN = 0;
            curBytes = 0;
        }
        // 非首块的第一个元素在它自己的 document 里没有前兄弟，会丢掉
        // `body > * + *` 的 8 px 上边距 —— 用零高占位把「前兄弟」补回来。
        if (curN == 0 && !m_blocks.empty()) cur += kGapPlaceholder;
        if (!s.open.empty()) cur += s.open;
        cur.append(html, s.begin, s.end - s.begin);
        if (!s.close.empty()) cur += s.close;
        cur.push_back('\n');
        ++curN;
        curBytes += fragBytes + 1;
    }
    if (curN > 0)
    {
        m_blocks.push_back(Block{});
        Block& b = m_blocks.back();
        b.html = m_prefix + "\n" + cur + m_suffix;
        b.bytes = curBytes;
        b.nchild = curN;
    }
    if (m_blocks.size() < 2) { clear(); return false; }

    m_active = true;
    m_width = 800;
    m_pxPerKb = prevPxPerKb;      // 不再退回默认值（见函数开头的说明）
    refresh_height_model();
    rebuild_geometry();
    return true;
}

void BlockLayout::clear()
{
    m_blocks.clear();
    m_prefix.clear();
    m_suffix.clear();
    m_active = false;
    m_totalHeight = 0;
    m_pxPerKb = kDefaultPxPerKb;
}

int BlockLayout::height_of(size_t i) const
{
    if (i >= m_blocks.size()) return 0;
    const Block& b = m_blocks[i];
    // 实测高度只对「排版时用的那个宽度」有效；换宽后必须退回估算值，否则
    // 滚动条会按旧宽度的总高画，拖到底却看不到文档末尾。
    if (b.realHeight >= 0 && b.renderWidth == m_width) return b.realHeight;
    return b.estHeight > 0 ? b.estHeight : kMinBlockHeight;
}

namespace {

// 在块文档里找 id 对应元素的 y（块文档坐标系）。litehtml 0.10 没有
// get_element_by_anchor()，只能递归比对 get_attr("id")；块内元素少，够快。
int find_anchor_y(const litehtml::element::ptr& el, const std::string& id)
{
    if (!el) return -1;
    const char* aid = el->get_attr("id");
    if (aid && id == aid) return (int)el->get_placement().y;
    for (const auto& ch : el->children())
    {
        int y = find_anchor_y(ch, id);
        if (y >= 0) return y;
    }
    return -1;
}

}  // namespace

int BlockLayout::anchor_y(size_t i, const std::string& id) const
{
    if (i >= m_blocks.size() || id.empty()) return -1;
    const Block& b = m_blocks[i];
    if (!b.doc) return -1;   // 未实例化：没有 DOM 可查，调用方退回块首
    int inner = find_anchor_y(b.doc->root(), id);
    if (inner < 0) return -1;
    return offset_of(i) + inner;
}

void BlockLayout::rebuild_geometry()
{
    int off = 0;
    for (size_t i = 0; i < m_blocks.size(); ++i)
    {
        m_blocks[i].offset = off;
        off += height_of(i);
    }
    m_totalHeight = off;
}

void BlockLayout::refresh_height_model()
{
    double sumPx = 0.0, sumKb = 0.0;
    for (const Block& b : m_blocks)
    {
        if (b.realHeight > 0 && b.renderWidth == m_width && b.bytes > 0)
        {
            sumPx += (double)b.realHeight;
            sumKb += (double)b.bytes / 1024.0;
        }
    }
    // 只有实测样本才改系数。加权（按字节）而不是取平均 px/KB：大块更接近
    // 「正文密度」，它决定绝大多数页面的高度。
    //
    // 门槛是一块半（16 KB）而不是 100 KB：编辑一个大文档会重新 split，
    // 此时全部实测样本都作废，只有视口附近的一两块是新的实测值。如果
    // 门槛定得高，系数永远校准不了，估算与真实高度可以差 2~3 倍，
    // 于是所有块之间出现上千像素的"名义空洞"，视口落进去就是一片空白
    // （见 split() 里的说明）。一块半的样本已经足以把系数拉回正轨，
    // 后面实测样本变多时还会继续精调。
    if (sumKb > 16.0 && sumPx > 0.0) m_pxPerKb = sumPx / sumKb;

    for (Block& b : m_blocks)
    {
        int h = (int)((double)b.bytes / 1024.0 * m_pxPerKb + 0.5);
        b.estHeight = h < kMinBlockHeight ? kMinBlockHeight : h;
    }
}

void BlockLayout::set_width(int w)
{
    if (w <= 0 || w == m_width) return;
    m_width = w;
    // 换宽后所有实测高度都作废（行数变了）。释放 document 省内存；实测样本
    // 保留在 realHeight 里但被 renderWidth 判定为失效，等视口块重排后再采信。
    // 同时清掉 failed：失败是"那一次排版"的结果，换宽后必须重试，否则整块
    // 永远空白（原代码只 reset doc，ensure_window 见到 failed 直接跳过）。
    for (Block& b : m_blocks) { b.doc.reset(); b.failed = false; }
    rebuild_geometry();
}

int BlockLayout::block_at(int y) const
{
    if (m_blocks.empty()) return -1;
    if (y <= 0) return 0;
    if (y >= m_totalHeight) return (int)m_blocks.size() - 1;
    // offset 单调递增，二分。
    size_t lo = 0, hi = m_blocks.size() - 1;
    while (lo < hi)
    {
        size_t mid = lo + (hi - lo + 1) / 2;
        if (m_blocks[mid].offset <= y) lo = mid;
        else hi = mid - 1;
    }
    return (int)lo;
}

bool BlockLayout::ensure_window(int first, int last, litehtml::document_container* container)
{
    if (m_blocks.empty()) return false;
    if (first < 0) first = 0;
    if (last >= (int)m_blocks.size()) last = (int)m_blocks.size() - 1;
    if (last < first) return false;

    bool changed = false;

    // 先释放窗口外：先放再建，峰值只按窗口算。
    for (size_t i = 0; i < m_blocks.size(); ++i)
    {
        Block& b = m_blocks[i];
        if (b.doc && ((int)i < first || (int)i > last))
        {
            b.doc.reset();
            changed = true;
        }
    }

    for (int i = first; i <= last; ++i)
    {
        Block& b = m_blocks[(size_t)i];
        if (b.doc || b.failed) continue;
        if (!container) continue;
        try
        {
            auto doc = litehtml::document::createFromString(b.html.c_str(), container);
            if (!doc)
            {
                // 解析失败：标死，避免每次 draw 都重试同一块（那会变成每帧
                // 一次的阻塞）。高度退化为估算值，视觉上留一段空白。
                b.failed = true;
                continue;
            }
            doc->render(litehtml::pixel_t((float)m_width));
            b.doc = doc;
            b.realHeight = (int)doc->height();
            b.renderWidth = m_width;
            changed = true;
        }
        catch (...)
        {
            // 单块 OOM 不应带走整个预览：与全量路径不同，这里还有其余的块可看。
            b.failed = true;
            changed = true;
        }
    }

    if (changed)
    {
        // 实测高度变了 → 系数与偏移全部重算（O(n)，n = 块数，通常几十到几百）。
        refresh_height_model();
        rebuild_geometry();
    }
    return changed;
}

void BlockLayout::release_all()
{
    for (Block& b : m_blocks) b.doc.reset();
}

int BlockLayout::live_count() const
{
    int n = 0;
    for (const Block& b : m_blocks) if (b.doc) ++n;
    return n;
}

size_t BlockLayout::measured_count() const
{
    size_t n = 0;
    for (const Block& b : m_blocks)
        if (b.realHeight > 0 && b.renderWidth == m_width) ++n;
    return n;
}

size_t BlockLayout::failed_count() const
{
    size_t n = 0;
    for (const Block& b : m_blocks)
        if (b.failed) ++n;
    return n;
}

}  // namespace pecia
