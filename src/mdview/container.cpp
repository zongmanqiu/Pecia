#include "container.h"
#include "preprocess.h"
#include "core/I18n.h"        // localized render-failure messages
#include "editor/Editor.h"   // FontUtils::findFontByName（CSS 字体名 → 已安装字体）
#include "core/PathUtils.h"  // pathutil::exeDir()（便携：缓存写 exe 同级 temp/）
#include "core/OpLog.h"      // rejected local-image boundary diagnostics
#include "core/Theme.h"      // g_borderColour（box() 边框与其它输入框同色）
#include "image_export.h"    // remote_image_file_name（远程图命名，与导出一致）
#include "url_entities.h"    // pecia_url::splitUrl（远程图 URL 剥 ?query/#fragment）
#include "scroll_geom.h"     // 自绘滚动条几何（64 位，超长文档不溢出）

#include <FL/Fl.H>
#include <FL/Fl_Image_Surface.H>
#include <FL/fl_draw.H>
#include <litehtml/render_item.h>   // root_render()->get_element_by_point（悬停命中）

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>      // floorf()：边框像素量化
#include <cstdio>
#include <cstdlib>    // getenv：PECIA_PROFILE
#include <atomic>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
namespace fs = std::filesystem;
#include <fstream>
#include <limits>
#include <mutex>
#include <new>
#include <sstream>
#include <thread>
#include "mmdr_ffi.h"

// Forward declaration: process-level singleton placeholder used for images
// that fail to load. Defined later in this file.
static Fl_Image* unsupportedImage();

// ---------- 阶段耗时诊断 ----------
// 只在 PECIA_PROFILE=1 时写文件；关闭时不碰磁盘、不取系统时间以外的成本。
// 输出位置选 exe 同级（与 drafts/ 一致），避免污染 main/。
static bool mdv_prof_on()
{
    static const bool on = [] {
        const char* v = getenv("PECIA_PROFILE");
        return v && *v && *v != '0';
    }();
    return on;
}

void mdv_prof_ms(const char* tag, double ms)
{
    if (!mdv_prof_on()) return;
    static FILE* fp = [] {
        std::string p = pathutil::exeDir() + "/preview_profile.log";
        return fopen(p.c_str(), "a");
    }();
    if (!fp) return;
    fprintf(fp, "[prof] %-28s %9.1f ms\n", tag, ms);
    fflush(fp);
}

void mdv_prof_int(const char* tag, long long value)
{
    if (!mdv_prof_on()) return;
    static FILE* fp = [] {
        std::string p = pathutil::exeDir() + "/preview_profile.log";
        return fopen(p.c_str(), "a");
    }();
    if (!fp) return;
    fprintf(fp, "[prof] %-28s %9lld\n", tag, value);
    fflush(fp);
}

void mdv_prof_str(const char* tag, const std::string& text)
{
    if (!mdv_prof_on()) return;
    static FILE* fp = [] {
        std::string p = pathutil::exeDir() + "/preview_profile.log";
        return fopen(p.c_str(), "a");
    }();
    if (!fp) return;
    fprintf(fp, "[prof] %-20s %s\n", tag, text.c_str());
    fflush(fp);
}

// 文本测量统计（PECIA_PROFILE 下才累加）：parse 阶段的耗时几乎全在这里，
// 只报一个总数无法区分「缓存没命中」和「命中但 lookup 本身慢」。
static size_t g_tw_calls = 0;
static size_t g_tw_hits  = 0;
static double g_tw_miss_ms = 0.0;

void mdv_prof_tw_reset()
{
    g_tw_calls = g_tw_hits = 0;
    g_tw_miss_ms = 0.0;
}

void mdv_prof_tw_report(const char* phase)
{
    if (!mdv_prof_on()) return;
    char buf[160];
    snprintf(buf, sizeof(buf), "text_width[%s] calls=%zu hits=%zu miss=%.1fms",
             phase, g_tw_calls, g_tw_hits, g_tw_miss_ms);
    mdv_prof_ms(buf, 0.0);
}


// 两个矩形是否相交。用于视口裁剪的「完全不相交就跳过」判断。
// 边界相接（a.right()==b.x）按不相交处理——面积为零，画了也看不见。
static inline bool rects_intersect(const litehtml::position& a, const litehtml::position& b)
{
    return a.x < b.right() && b.x < a.right() &&
           a.y < b.bottom() && b.y < a.bottom();
}

// stb_image：跨平台图片解码（单头文件，零依赖）
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#ifdef _WIN32
#include <shellapi.h>

// UTF-8 → UTF-16 转换
static std::wstring widen(const std::string& s)
{
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], len);
    return w;
}
// 用 GDI 获取精确的字体度量
static void get_gdi_metrics(const std::string& family, int pixel_size, int weight,
                            bool italic, int& ascent, int& descent, int& height, int& x_height)
{
    HDC hdc = CreateCompatibleDC(nullptr);
    if (!hdc) { ascent = (int)(pixel_size * 0.8f); descent = pixel_size - ascent; height = pixel_size; x_height = pixel_size / 2; return; }

    // 尝试创建指定字体
    std::wstring wfamily = widen(family);
    HFONT hf = CreateFontW(-pixel_size, 0, 0, 0,
        (DWORD)weight, (DWORD)italic, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
        wfamily.c_str());
    if (!hf) {
        // 回退到 Arial
        hf = CreateFontW(-pixel_size, 0, 0, 0,
            (DWORD)weight, (DWORD)italic, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Arial");
    }
    if (!hf) {
        DeleteDC(hdc);
        ascent = (int)(pixel_size * 0.8f); descent = pixel_size - ascent; height = pixel_size; x_height = pixel_size / 2;
        return;
    }

    SelectObject(hdc, hf);
    TEXTMETRICW tm;
    GetTextMetricsW(hdc, &tm);

    ascent   = tm.tmAscent;
    descent  = tm.tmDescent;
    height   = tm.tmHeight;   // 不含 external leading
    x_height = tm.tmAveCharWidth; // 近似

    SelectObject(hdc, GetStockObject(SYSTEM_FONT));
    DeleteObject(hf);
    DeleteDC(hdc);
}
#endif

// ==================== 工具函数 ====================

static std::string read_file(const char* path)
{
    HANDLE hFile = CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) return {};

    // GetFileSize 用 DWORD 返回值，>4GB 会失败并返回 INVALID_FILE_SIZE。
    // 改用 GetFileSizeEx；分块读也去掉 ReadFile 单次 DWORD 上限。
    LARGE_INTEGER fileSize;
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart <= 0 ||
        (unsigned long long)fileSize.QuadPart >
            (unsigned long long)std::numeric_limits<size_t>::max()) {
        CloseHandle(hFile);
        return {};
    }
    const size_t size = (size_t)fileSize.QuadPart;

    std::string buf(size, '\0');
    size_t total = 0;
    while (total < size) {
        const DWORD chunk = (size - total) > 0xFFFFFFFFull
                            ? 0xFFFFFFFFu : (DWORD)(size - total);
        DWORD got = 0;
        if (!ReadFile(hFile, &buf[total], chunk, &got, NULL) || got == 0) break;
        total += got;
    }
    buf.resize(total);
    CloseHandle(hFile);
    return buf;
}

// stb 的磁盘接口走 ANSI fopen，中文路径会失败：用宽字符读入内存，
// 再交给 stbi_load_from_memory 解码。返回 stbi_image_free 可释放的指针。
static unsigned char* stbi_load_utf8(const char* path, int* x, int* y, int* comp, int req)
{
    FILE* f = _wfopen(widen(path).c_str(), L"rb");
    if (!f) return nullptr;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size <= 0 || (size_t)size > MyContainer::kMaxImageFileBytes) {
        fclose(f);
        return nullptr;
    }
    auto* buf = static_cast<unsigned char*>(malloc((size_t)size));
    if (!buf) { fclose(f); return nullptr; }
    size_t rd = fread(buf, 1, (size_t)size, f);
    fclose(f);
    unsigned char* data = stbi_load_from_memory(buf, (int)rd, x, y, comp, req);
    free(buf);
    return data;
}

// 解码前只读图像头拿宽高（stbi_info 不分配解码缓冲）。先读 64 KiB 覆盖
// 绝大多数 PNG/JPEG/GIF/WebP；SOF 落在更后的 JPEG 再按文件上限整读重试。
static bool stbi_info_utf8(const char* path, int* x, int* y, int* comp)
{
    FILE* f = _wfopen(widen(path).c_str(), L"rb");
    if (!f) return false;
    unsigned char head[65536];
    const size_t rd = fread(head, 1, sizeof(head), f);
    fclose(f);
    if (rd > 0 && stbi_info_from_memory(head, (int)rd, x, y, comp)) return true;
    if (rd < sizeof(head)) return false;

    FILE* full = _wfopen(widen(path).c_str(), L"rb");
    if (!full) return false;
    fseek(full, 0, SEEK_END);
    long size = ftell(full);
    fseek(full, 0, SEEK_SET);
    if (size <= 0 || (size_t)size > MyContainer::kMaxImageFileBytes) {
        fclose(full);
        return false;
    }
    auto* buf = static_cast<unsigned char*>(malloc((size_t)size));
    if (!buf) { fclose(full); return false; }
    const size_t n = fread(buf, 1, (size_t)size, full);
    fclose(full);
    const bool ok = n > 0 && stbi_info_from_memory(buf, (int)n, x, y, comp);
    free(buf);
    return ok;
}

static bool within_bitmap_decode_budget(int w, int h)
{
    if (w <= 0 || h <= 0) return false;
    const uint64_t px = (uint64_t)(unsigned)w * (uint64_t)(unsigned)h;
    return px <= MyContainer::kMaxBitmapDecodePixels;
}

// ==================== MyContainer ====================

struct MyContainer::RemoteGenerationState {
    std::atomic<bool> valid{true};
    int pending = 0; // UI thread only
};

static std::mutex &remotePublishMutex()
{
    static std::mutex mutex;
    return mutex;
}

MyContainer::MyContainer() = default;

void MyContainer::set_document(const std::shared_ptr<litehtml::document>& doc)
{
    m_doc = doc;
}

void MyContainer::clear_images()
{
    {
        std::lock_guard<std::mutex> lock(remotePublishMutex());
        if (m_remoteState) m_remoteState->valid.store(false);
        m_remoteState.reset();
    }
    m_remoteNames->clear();
    m_remoteDirReserved = false;
    // 清除图片缓存：GIF 帧指针与 m_gifs 的 gif->image 是同一指针，
    // 必须跳过（否则双删崩溃），由下方 m_gifs 循环统一删除。
    // 注意：此循环必须在 m_gifs 删除/clear 之前执行——若先清 m_gifs，
    // m_gifs.count(path) 恒为 0，GIF 帧指针会被 delete 两次（double-free）。
    // 占位图（unsupportedImage()）是进程级静态单例，属 m_images 外部的
    // 自有生命周期，不能 delete（否则函数静态指针悬垂 → 后续 UAF/double-free）。
    for (auto& [path, img] : m_images) {
        if (m_gifs.count(path)) continue;
        if (img == unsupportedImage()) continue;   // 单例占位图不释放
        delete img;
    }
    m_images.clear();

    // 清除 GIF 动画和定时器（在 m_images 循环之后执行）。逐项释放，不能
    // 只取消 map 中最终 key 对应的定时器：重复 URL 曾覆盖旧实例。
    while (!m_gifs.empty()) dispose_gif(m_gifs.begin());
    m_remoteInFlight.clear();

    // 清除缩放缓存（走 clear_scaled 保持 LRU 链与字节计数一致）
    clear_scaled();

    // 清除自定义像素数据（按分配器区分释放方式）
    for (auto& px : m_owned_pixels) {
        if (px.fromStbi) stbi_image_free(px.ptr);
        else delete[] px.ptr;
    }
    m_owned_pixels.clear();
    m_visibleImageKeys.clear();
    m_imageMem.clear();
    m_imageLru.clear();
    m_imageLruIndex.clear();
    m_imageBytes = 0;
    m_imagePixels = 0;
    m_loggedImageDenials.clear();
    m_loggedImageDenialBytes = 0;
}

void MyContainer::touch_image_key(const std::string& key)
{
    if (key.empty() || !m_imageMem.count(key)) return;
    auto iit = m_imageLruIndex.find(key);
    if (iit != m_imageLruIndex.end() && iit->second != std::prev(m_imageLru.end()))
        m_imageLru.splice(m_imageLru.end(), m_imageLru, iit->second);
}

void MyContainer::forget_image_key(const std::string& key)
{
    auto mit = m_imageMem.find(key);
    if (mit != m_imageMem.end()) {
        m_imageBytes -= mit->second.bytes;
        m_imagePixels -= mit->second.pixels;
        m_imageMem.erase(mit);
    }
    auto iit = m_imageLruIndex.find(key);
    if (iit != m_imageLruIndex.end()) {
        m_imageLru.erase(iit->second);
        m_imageLruIndex.erase(iit);
    }
}

bool MyContainer::reserve_image_budget(uint64_t pixels, size_t bytes)
{
    while (m_imagePixels + pixels > kMaxAggregateImagePixels ||
           m_imageBytes + bytes > kMaxAggregateImageBytes) {
        if (m_imageLru.empty()) return false;
        std::string victim = m_imageLru.front();
        release_image_key(victim);
    }
    return true;
}

void MyContainer::register_image_mem(const std::string& key, uint64_t pixels, size_t bytes)
{
    forget_image_key(key);
    if (key.empty()) return;
    m_imageMem[key] = ImageMem{bytes, pixels};
    m_imageBytes += bytes;
    m_imagePixels += pixels;
    m_imageLru.push_back(key);
    m_imageLruIndex[key] = std::prev(m_imageLru.end());
}

void MyContainer::begin_draw_frame()
{
    m_visibleImageKeys.clear();
}

void MyContainer::remember_owned_pixels(const std::string& key, unsigned char* ptr,
                                        bool fromStbi)
{
    OwnedPixels px;
    px.ptr = ptr;
    px.fromStbi = fromStbi;
    px.key = key;
    m_owned_pixels.push_back(std::move(px));
}

// 释放单张图对应的全部资源：GIF（含定时器/像素/首帧图）或普通 Fl_Image；
// 同时回收归属于该 key 的像素缓冲，以及按 key@WxH 缓存的缩放副本。
// V-44: 分块模式滚出视口的图片/动画由此回收，内存与视口成正比。
void MyContainer::release_image_key(std::string key)
{
    if (key.empty()) return;
    forget_image_key(key);
    auto git = m_gifs.find(key);
    if (git != m_gifs.end()) {
        dispose_gif(git);   // 内部 erase m_images[key] 并取消定时器
    } else {
        auto iit = m_images.find(key);
        if (iit != m_images.end()) {
            Fl_Image* img = iit->second;
            if (img && img != unsupportedImage()) delete img;
            m_images.erase(iit);
        }
    }

    for (size_t i = 0; i < m_owned_pixels.size();) {
        if (m_owned_pixels[i].key == key) {
            const OwnedPixels px = m_owned_pixels[i];
            if (px.fromStbi) stbi_image_free(px.ptr);
            else delete[] px.ptr;
            m_owned_pixels.erase(m_owned_pixels.begin() + (std::ptrdiff_t)i);
        } else {
            ++i;
        }
    }

    const std::string prefix = key + "@";
    std::vector<std::string> stale;
    for (const auto& entry : m_scaledImages) {
        if (entry.first.compare(0, prefix.size(), prefix) == 0)
            stale.push_back(entry.first);
    }
    for (const auto& k : stale) drop_scaled(k);
}

void MyContainer::prune_images_to_visible()
{
    std::set<std::string> drop;
    for (const auto& entry : m_images)
        if (!m_visibleImageKeys.count(entry.first)) drop.insert(entry.first);
    for (const auto& entry : m_gifs)
        if (!m_visibleImageKeys.count(entry.first)) drop.insert(entry.first);
    for (const auto& px : m_owned_pixels)
        if (!px.key.empty() && !m_visibleImageKeys.count(px.key)) drop.insert(px.key);
    for (const auto& key : drop) release_image_key(key);
}

void MyContainer::set_viewport_size(int w, int h)
{
    m_viewport_w = w;
    m_viewport_h = h;
}

// 去掉 CSS 字体名两侧的空白与引号（litehtml 的 parse_font_family 已剥掉引号，
// 但手写 HTML / 未走该解析路径时可能残留，这里统一处理）。
static std::string trim_family_token(const std::string& s)
{
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    size_t e = s.find_last_not_of(" \t\r\n");
    std::string t = s.substr(b, e - b + 1);
    if (t.size() >= 2 && ((t.front() == '\'' && t.back() == '\'') ||
                          (t.front() == '"'  && t.back() == '"')))
        t = t.substr(1, t.size() - 2);
    return t;
}

static std::string to_lower_ascii(std::string s)
{
    for (char& c : s)
        c = (char)std::tolower((unsigned char)c);
    return s;
}

// CSS 通用字体族关键字（sans-serif / serif / monospace ...）：它们不是真实
// 字体名，不能拿去查系统字体表。
static bool is_generic_family(const std::string& lower)
{
    static const char* kGeneric[] = {
        "serif", "sans-serif", "monospace", "cursive", "fantasy",
        "system-ui", "ui-serif", "ui-sans-serif", "ui-monospace", "ui-rounded",
        "-apple-system", "emoji", "math", "fangsong",
    };
    for (const char* g : kGeneric)
        if (lower == g) return true;
    return false;
}

void MyContainer::set_base_font_name(const std::string& name)
{
    if (name == m_base_font_name) return;
    m_base_font_name = name;
    m_base_face = name.empty() ? -1 : FontUtils::findFontByName(name.c_str());
    m_font_map.clear();   // 兜底 face 变了，已缓存的解析结果作废
}

ResolvedFont MyContainer::resolve_family(const std::string& family)
{
    auto it = m_font_map.find(family);
    if (it != m_font_map.end()) return it->second;

    // CSS font-family 是逗号分隔的候选列表，按顺序取第一个系统真正安装的
    // 字体（与 litehtml 官方 win32 container 的做法一致）。旧实现把整串当
    // 关键字匹配 mono/serif/sans，真实字体名（Consolas / 微软雅黑 …）被全部
    // 丢弃，预览因此永远画不出编辑器里选定的字体。
    ResolvedFont r{ -1, std::string() };
    litehtml::string_vector fonts;
    litehtml::split_string(family, fonts, ",");
    for (const auto& raw : fonts) {
        std::string name = trim_family_token(raw);
        if (name.empty() || is_generic_family(to_lower_ascii(name))) continue;
        Fl_Font id = FontUtils::findFontByName(name.c_str());
        if (id >= 0) { r.face = id; r.name = name; break; }
    }

    if (r.face < 0) {
        // 候选全部不可用：退回 FLTK 逻辑字体。Windows 上这三个分别是
        // Courier New / Times New Roman / Microsoft Sans Serif。
        std::string lower = to_lower_ascii(family);
        if (lower.find("mono") != std::string::npos ||
            lower.find("courier") != std::string::npos ||
            lower.find("console") != std::string::npos ||
            lower.find("code") != std::string::npos) {
            r.face = FL_COURIER;
            r.name = "Courier New";
        } else if (lower.find("serif") != std::string::npos ||
                   lower.find("times") != std::string::npos) {
            r.face = FL_TIMES;
            r.name = "Times New Roman";
        } else if (m_base_face >= 0) {
            r.face = m_base_face;
            r.name = m_base_font_name;
        } else {
            r.face = FL_HELVETICA;
            r.name = "Microsoft Sans Serif";
        }
    }

    m_font_map[family] = r;
    return r;
}

// ---------- 字体 ----------

litehtml::uint_ptr MyContainer::create_font(const litehtml::font_description& descr,
                                            const litehtml::document*, litehtml::font_metrics* fm)
{
    ResolvedFont rf = resolve_family(descr.family);
    Fl_Font base = rf.face;
    int off = 0;
    if (descr.weight >= 700) off += 1;
    if (descr.style == litehtml::font_style_italic) off += 2;
    Fl_Font face = (Fl_Font)(base + off);
    // 字号已经是缩放后的（根字体 = get_default_font_size()，CSS 全用相对
    // 单位），这里不能再乘 m_font_scale，否则会二次缩放。
    int     size = (int)descr.size;
    if (size < 1) size = 1;

    auto* fi = new FontInfo();
    fi->face  = face;
    fi->size  = size;
    fi->decoration = descr.decoration_line;

    // 用 GDI 精确测量字体。必须用解析出的真实字体名（rf.name）而不是整串
    // CSS 候选列表：CreateFontW 只接受单个字体名，传逗号列表会落到某个默认
    // 字体上，量出来的行高/基线和实际绘制的 face 不一致。
    {
        int w = (descr.weight >= 700) ? FW_BOLD : FW_NORMAL;
        bool it = (descr.style == litehtml::font_style_italic);
        int a = 0, d = 0, h = 0, xh = 0;
        get_gdi_metrics(rf.name, size, w, it, a, d, h, xh);
        fi->ascent   = a;
        fi->descent  = d;
        fi->height   = h;
        fi->x_height = xh;
    }

    if (fm) {
        fm->ascent     = (float)fi->ascent;
        fm->descent    = (float)fi->descent;
        fm->height     = (float)fi->height;
        fm->x_height   = (float)fi->x_height;
        fm->draw_spaces = true;
        // 上下标偏移（行高的固定比例）
        fm->super_shift  = (float)(fi->height / 3);
        fm->sub_shift    = (float)(fi->height / 6);
    }
    return (litehtml::uint_ptr)fi;
}

void MyContainer::delete_font(litehtml::uint_ptr hFont)
{
    delete (FontInfo*)hFont;
}

litehtml::pixel_t MyContainer::text_width(const char* text, litehtml::uint_ptr hFont)
{
    auto* fi = (FontInfo*)hFont;
    if (!fi || !text || !*text) return litehtml::pixel_t(0);

    // 键用 (文本, face, size) 而不是 FontInfo* —— FontInfo 会在 delete_font
    // 后释放，地址可能被下一个字体复用（见 text_width_cache.h 的说明）。
    //
    // 收益口径注意：这条缓存优化的是**打开文档**，不是重排。实测 166 KB 的 md
    // 在 parse 阶段调用 text_width 33,839 次（873 ms 里的 732 ms），而去重后
    // 只有 4,478 个；render / re-render 阶段调用次数为 0。
    // 加缓存后 parse 873 → 216 ms（4.0x），命中率 86.8%。
    float w = 0.0f;
    if (m_textWidthCache.lookup(text, (int)fi->face, fi->size, w))
    {
        if (mdv_prof_on()) { ++g_tw_calls; ++g_tw_hits; }
        return litehtml::pixel_t(w);
    }

    auto tw0 = std::chrono::steady_clock::now();
    fl_font(fi->face, fi->size);
    w = (float)fl_width(text);
    if (mdv_prof_on()) {
        ++g_tw_calls;
        g_tw_miss_ms += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - tw0).count();
    }
    m_textWidthCache.store(text, (int)fi->face, fi->size, w);
    return litehtml::pixel_t(w);
}

void MyContainer::draw_text(litehtml::uint_ptr, const char* text,
                            litehtml::uint_ptr hFont, litehtml::web_color color,
                            const litehtml::position& pos)
{
    auto* fi = (FontInfo*)hFont;
    fl_font(fi->face, fi->size);   // 尺寸已在 create_font 应用缩放
    fl_color(fl_rgb_color(color.red, color.green, color.blue));
    fl_draw(text, (int)pos.x, (int)(pos.y + fi->ascent));

    // 文本装饰线（下划线/删除线/上划线）：litehtml 把 decoration 传给
    // create_font（font_description::decoration_line），绘制由容器负责。
    if (fi->decoration != 0) {
        int tw = (int)fl_width(text);
        int x1 = (int)pos.x;
        int x2 = x1 + tw;
        fl_line_style(FL_SOLID, 1);
        if (fi->decoration & litehtml::text_decoration_line_underline) {
            int y = (int)(pos.y + fi->ascent + 1);
            fl_line(x1, y, x2, y);
        }
        if (fi->decoration & litehtml::text_decoration_line_line_through) {
            int y = (int)(pos.y + fi->ascent - fi->x_height / 2);
            fl_line(x1, y, x2, y);
        }
        if (fi->decoration & litehtml::text_decoration_line_overline) {
            int y = (int)(pos.y + fi->ascent - fi->x_height);
            fl_line(x1, y, x2, y);
        }
        fl_line_style(FL_SOLID, 0);
    }
}

// ---------- 单位转换 ----------

litehtml::pixel_t MyContainer::pt_to_px(float pt) const
{
    return litehtml::pixel_t((float)(pt * m_screen_dpi / 72.0f + 0.5f));
}

litehtml::pixel_t MyContainer::get_default_font_size() const
{
    // 缩放基准点：litehtml 在解析 HTML 时用这个值作为根字体大小，所有
    // em / rem / 百分比 / line-height 都由它推导。缩放只在这里乘一次，
    // create_font 不再重复乘 —— 否则字号放大而间距（line-height、margin、
    // padding 都是按未缩放字号算的）不跟着放大，文字就会重叠。
    return litehtml::pixel_t(16.0f * m_font_scale);
}

const char* MyContainer::get_default_font_name() const
{
    return "Microsoft YaHei, sans-serif";
}

// ---------- 列表 ----------

void MyContainer::draw_list_marker(litehtml::uint_ptr, const litehtml::list_marker& marker)
{
    if (!marker.image.empty()) return;
    fl_color(fl_rgb_color(marker.color.red, marker.color.green, marker.color.blue));

    if (marker.marker_type >= litehtml::list_style_type_armenian &&
        marker.marker_type <= litehtml::list_style_type_lower_alpha) {
        int sz = (int)(marker.pos.height);
        if (marker.font) {
            auto* fi = (FontInfo*)marker.font;
            fl_font(fi->face, std::min(fi->size, sz));
        } else fl_font(FL_HELVETICA, sz);
        std::string num = std::to_string(marker.index) + ".";
        fl_draw(num.c_str(), (int)marker.pos.x,
                (int)(marker.pos.y + marker.pos.height - 3));
    } else {
        int cx = (int)(marker.pos.x + marker.pos.width / 2);
        int cy = (int)(marker.pos.y + marker.pos.height / 2);
        int r  = std::max(2, (int)(std::min(marker.pos.width, marker.pos.height) / 3));
        // 区分几何 marker：disc 实心圆 / circle 空心圆 / square 实心方块
        switch (marker.marker_type) {
        case litehtml::list_style_type_square:
            fl_rectf(cx - r, cy - r, r * 2, r * 2);
            break;
        case litehtml::list_style_type_circle:
            fl_arc(cx - r, cy - r, r * 2, r * 2, 0, 360);
            break;
        default:   // disc
            fl_pie(cx - r, cy - r, r * 2, r * 2, 0, 360);
            break;
        }
    }
}

// ---------- 图片 ----------

MyContainer::~MyContainer()
{
    clear_images();
    m_doc.reset();
}

static bool is_remote_url(const std::string& url)
{
    // URL scheme is ASCII case-insensitive. Only HTTP(S) has a working
    // preview fetcher; recognizing FTP here would route it into WinHTTP's
    // HTTP request path and then treat the failure as a transient image.
    auto schemeIs = [&](const char* scheme) {
        size_t i = 0;
        for (; scheme[i]; ++i) {
            if (i >= url.size() ||
                std::tolower(static_cast<unsigned char>(url[i])) !=
                    std::tolower(static_cast<unsigned char>(scheme[i])))
                return false;
        }
        return true;
    };
    return schemeIs("http://") || schemeIs("https://");
}

// 旧 #22: 判断 path/URL 的扩展名。远程 URL 的 ?query / #fragment 不属于文件
// 扩展名（"pic.svg?Expires=123&Signature=abc" 仍然是 .svg；"a.gif?x=1#f"
// 仍然是 .gif），直接对原串 rfind('.') 会把 ".svg?..." 整段当后缀而判错类型，
// 导致带 query 的 SVG/GIF 走错解码器。只在 scheme URL 上剥 '#'（本地文件名
// 里 '#' 可能是合法字符）；'?' 在 Windows 文件名中不可能出现，两种都先截断。
static bool has_path_extension(const std::string& path_or_url, const char* ext)
{
    std::string path = path_or_url.find("://") != std::string::npos
                           ? pecia_url::splitUrl(path_or_url).path
                           : path_or_url;
    const size_t query = path.find('?');
    if (query != std::string::npos) path.resize(query);
    const size_t slash = path.find_last_of("/\\");
    const size_t dot = path.rfind('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
        return false;   // 无扩展名，或点号只在目录段里
    std::string got;
    got.reserve(path.size() - dot);
    for (size_t i = dot; i < path.size(); i++)
        got.push_back((char)std::tolower((unsigned char)path[i]));
    return got == ext;
}

static bool is_svg_path(const std::string& path)
{
    return has_path_extension(path, ".svg");
}

static bool is_gif_path(const std::string& path)
{
    return has_path_extension(path, ".gif");
}

// 图片加载失败的占位图：灰底 + 细边框 + 居中 ×（纯符号，无语言问题）。
// 共享单例（不按 path 缓存、不可被 clear_images delete——失败分支提前返回，
// 不进入 m_images）。
static Fl_Image* unsupportedImage()
{
    static Fl_Image* img = nullptr;
    if (img) return img;
    const int W = 40, H = 40;
    Fl_Image_Surface surf(W, H);
    Fl_Surface_Device::push_current(&surf);
    fl_color(0xE8, 0xE8, 0xE8);        // 浅灰底
    fl_rectf(0, 0, W, H);
    fl_color(0x9A, 0x9A, 0x9A);        // 边框
    fl_rect(0, 0, W, H);
    fl_color(0x88, 0x88, 0x88);        // × 符号
    fl_font(FL_HELVETICA, 20);
    fl_draw("\xC3\x97", 0, 0, W, H, FL_ALIGN_CENTER);   // × (U+00D7)
    Fl_Surface_Device::pop_current();
    img = surf.image();
    return img;
}

// 远程图片异步下载：线程完成后经 Fl::awake 回主线程
struct MyContainer::RemoteDone {
    std::weak_ptr<MyContainer> wc;
    std::shared_ptr<RemoteGenerationState> state;
    std::string url;        // 原始 URL（缓存 key）
    std::string cache_file; // 下载到的本地文件
};

// 远程下载失败（网络/状态码/超限）→ 主线程显示占位
struct MyContainer::RemoteFail {
    std::weak_ptr<MyContainer> wc;
    std::shared_ptr<RemoteGenerationState> state;
    std::string url;
};

void MyContainer::remote_download_fail_cb(void* data)
{
    auto* task = static_cast<RemoteFail*>(data);
    if (!task) return;
    std::unique_ptr<RemoteFail> guard(task);   // 异常时也保证不泄漏 task
    try {
        std::shared_ptr<MyContainer> self = task->wc.lock();
        if (self) {
            const bool current = task->state->valid.load() &&
                                 task->state == self->m_remoteState;
            if (task->state->pending > 0) --task->state->pending;
            auto flight = self->m_remoteInFlight.find(task->url);
            if (flight != self->m_remoteInFlight.end() && flight->second == task->state)
                self->m_remoteInFlight.erase(flight);
            if (!current) return;
            self->release_image_key(task->url);
            self->m_images[task->url] = unsupportedImage();
            if (self->m_remote_done_cb) self->m_remote_done_cb();
            if (task->state->valid.load() && task->state == self->m_remoteState &&
                task->state->pending == 0 && self->m_remote_settled_cb)
                self->m_remote_settled_cb();
        }
    } catch (const std::exception& e) {
        opLog("preview remote fail callback exception: %s", e.what());
    } catch (...) {
        opLog("preview remote fail callback unknown exception");
    }
}

void MyContainer::remote_download_done_cb(void* data)
{
    auto* task = static_cast<RemoteDone*>(data);
    if (!task) return;
    std::unique_ptr<RemoteDone> guard(task);   // 异常时也保证不泄漏 task
    try {
        std::shared_ptr<MyContainer> self = task->wc.lock();
        if (self) {
            const bool current = task->state->valid.load() &&
                                 task->state == self->m_remoteState;
            if (task->state->pending > 0) --task->state->pending;
            auto flight = self->m_remoteInFlight.find(task->url);
            if (flight != self->m_remoteInFlight.end() && flight->second == task->state)
                self->m_remoteInFlight.erase(flight);
            if (!current) return;
            // 按类型加载缓存文件（与"缓存已存在"路径共用同一分派函数）
            self->release_image_key(task->url);
            Fl_Image* img = self->load_cached_image(task->cache_file, task->url);
            if (img) self->m_images[task->url] = img;
            else self->m_images[task->url] = unsupportedImage();   // 下载成功但解析失败 → 占位
            if (self->m_remote_done_cb) self->m_remote_done_cb();
            // 放在重绘/重排之后：只有最后一张下载结束才通知，scheduleTrimSoon
            // 再做 2s 去抖。慢网下不会在图片还在陆续到达时提前把页面踢出工作集。
            if (task->state->valid.load() && task->state == self->m_remoteState &&
                task->state->pending == 0 && self->m_remote_settled_cb)
                self->m_remote_settled_cb();
        }
    } catch (const std::exception& e) {
        opLog("preview remote done callback exception: %s", e.what());
    } catch (...) {
        opLog("preview remote done callback unknown exception");
    }
}

// mmdr FFI（resvg）渲染 SVG 文本为位图（自动使用系统字体）；超过 200px 等比缩到 200px 内
// V-02: fit directly into the 200px box in one pass, so a huge SVG canvas
// never allocates a full-size pixmap before being downscaled.
Fl_Image* MyContainer::load_svg_text(const std::string& svg_text, const std::string& key)
{
    MmdrBitmap bmp = {0};
    if (mmdr_svg_to_png_fit(svg_text.c_str(), 200, 200, &bmp) != 0 ||
        !bmp.pixels || bmp.width <= 0 || bmp.height <= 0) {
        mmdr_bitmap_free(&bmp);
        return nullptr;
    }
    int stride = bmp.stride;
    int bw = bmp.width, bh = bmp.height;
    size_t alloc = (size_t)bh * (size_t)stride;
    forget_image_key(key);
    if (!reserve_image_budget((uint64_t)(unsigned)bw * (uint64_t)(unsigned)bh, alloc)) {
        mmdr_bitmap_free(&bmp);
        return nullptr;
    }
    auto* pixels = new unsigned char[alloc];
    memcpy(pixels, bmp.pixels, alloc);
    remember_owned_pixels(key, pixels, false);    // new[] -> delete[]
    register_image_mem(key, (uint64_t)(unsigned)bw * (uint64_t)(unsigned)bh, alloc);
    Fl_Image* img = new Fl_RGB_Image(pixels, bw, bh, 4, stride);
    mmdr_bitmap_free(&bmp);
    return img;
}

// 用 stb_image 加载位图（本地文件/远程缓存），超过 200px 等比缩到 200px 内
Fl_Image* MyContainer::load_bitmap_file(const std::string& file, const std::string& key)
{
    int iw = 0, ih = 0, ich = 0;
    if (!stbi_info_utf8(file.c_str(), &iw, &ih, &ich) ||
        !within_bitmap_decode_budget(iw, ih)) return nullptr;
    int rw = 0, rh = 0, rch = 0;
    unsigned char* rdata = stbi_load_utf8(file.c_str(), &rw, &rh, &rch, 4);
    if (!rdata || !within_bitmap_decode_budget(rw, rh)) {
        if (rdata) stbi_image_free(rdata);
        return nullptr;
    }
    rch = 4;
    int longer = std::max(rw, rh);
    bool fromStbi = true;
    if (longer > 200) {
        float sc = 200.0f / longer;
        int nw = std::max(1, (int)(rw * sc));
        int nh = std::max(1, (int)(rh * sc));
        auto* dst = new unsigned char[(size_t)nw * nh * rch]();
        for (int y = 0; y < nh; y++) {
            int sy = y * rh / nh;
            for (int x = 0; x < nw; x++) {
                int sx = x * rw / nw;
                memcpy(dst + (y * nw + x) * rch, rdata + (sy * rw + sx) * rch, rch);
            }
        }
        stbi_image_free(rdata);
        rdata = dst;
        rw = nw; rh = nh;
        fromStbi = false;               // now a new[] buffer
    }
    const uint64_t pixels = (uint64_t)(unsigned)rw * (uint64_t)(unsigned)rh;
    const size_t bytes = pixels * (size_t)rch;
    forget_image_key(key);
    if (!reserve_image_budget(pixels, bytes)) {
        if (fromStbi) stbi_image_free(rdata);
        else delete[] rdata;
        return nullptr;
    }
    remember_owned_pixels(key, rdata, fromStbi);
    register_image_mem(key, pixels, bytes);
    return new Fl_RGB_Image(rdata, rw, rh, rch);
}

// V-44: GIF 解码预算。stbi_load_gif_from_memory 会把全部帧按原尺寸一次性解成
// RGBA（1920x1080x150 帧约 1.24 GB），这里先轻量扫描 GIF 头/块得到画布尺寸
// 与帧数，文件字节数或 宽*高*帧 超过预算直接拒载（显示占位图），不做巨额分配。
namespace {

constexpr uint64_t kMaxGifDecodedPixels = MyContainer::kMaxImagePixels;

struct GifHeaderBudget {
    uint32_t w = 0;
    uint32_t h = 0;
    uint64_t frames = 0;
};

bool skip_gif_subblocks(const unsigned char* data, size_t size, size_t& pos)
{
    while (pos < size) {
        const unsigned int n = data[pos++];
        if (n == 0) return true;
        if ((size_t)n > size - pos) return false;
        pos += (size_t)n;
    }
    return false;
}

bool scan_gif_budget(const unsigned char* data, size_t size, GifHeaderBudget& out)
{
    if (size < 13) return false;
    if (memcmp(data, "GIF87a", 6) != 0 && memcmp(data, "GIF89a", 6) != 0)
        return false;
    out.w = (uint32_t)data[6] | ((uint32_t)data[7] << 8);
    out.h = (uint32_t)data[8] | ((uint32_t)data[9] << 8);
    size_t pos = 13;
    const unsigned char packed = data[10];
    if (packed & 0x80) {
        const size_t gct = 3u * ((size_t)1 << ((packed & 7) + 1));
        if (gct > size - pos) return false;
        pos += gct;
    }
    out.frames = 0;
    while (pos < size) {
        const unsigned char block = data[pos++];
        if (block == 0x3b) break;           // trailer
        if (block == 0x21) {                // extension
            if (pos >= size) return false;
            ++pos;                          // extension label
            if (!skip_gif_subblocks(data, size, pos)) return false;
        } else if (block == 0x2c) {         // image descriptor
            if (size - pos < 9) return false;
            const unsigned char ipacked = data[pos + 8];
            pos += 9;
            if (ipacked & 0x80) {
                const size_t lct = 3u * ((size_t)1 << ((ipacked & 7) + 1));
                if (lct > size - pos) return false;
                pos += lct;
            }
            if (pos >= size) return false;
            ++pos;                          // LZW minimum code size
            if (!skip_gif_subblocks(data, size, pos)) return false;
            ++out.frames;
        } else {
            return false;                   // malformed
        }
    }
    return out.frames > 0 && out.w > 0 && out.h > 0;
}

} // namespace

// 用 stb_image 加载 GIF 的所有帧（宽字符打开，中文路径安全），返回首帧；
// 同时注册到 m_gifs 以支持动画。本地文件路径与远程下载缓存文件都走这里。
// file：磁盘上的 GIF 文件；key：缓存键（本地为路径，远程为 URL），须与
// draw_image / get_image_size 中 resolve_image_path 的结果一致，动画才能被找到。
void MyContainer::dispose_gif(const std::map<std::string, GifAnim*>::iterator& it)
{
    if (it == m_gifs.end()) return;
    GifAnim* gif = it->second;
    forget_image_key(it->first);
    m_images.erase(it->first);
    if (gif) {
        // Cancel both the currently scheduled callback and any stale matching
        // registration. The callback only re-registers after this returns on
        // the UI thread, so remove_timeout is sufficient to make `gif` dead.
        Fl::remove_timeout(gif_timer_cb, gif);
        delete gif->image;
        if (gif->pixels) stbi_image_free(gif->pixels);
        if (gif->delays) stbi_image_free(gif->delays);
        delete gif;
    }
    m_gifs.erase(it);
}

Fl_Image* MyContainer::load_gif_file(const std::string& file, const std::string& key)
{
    FILE* f = _wfopen(widen(file).c_str(), L"rb");
    if (!f) return nullptr;
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize <= 0 || (size_t)fsize > MyContainer::kMaxImageFileBytes) {
        fclose(f);
        return nullptr;
    }
    auto* buf = new (std::nothrow) unsigned char[(size_t)fsize];
    if (!buf) { fclose(f); return nullptr; }
    size_t rd = fread(buf, 1, (size_t)fsize, f);
    fclose(f);
    if (rd != (size_t)fsize) { delete[] buf; return nullptr; }

    // V-44: 解码前做预算扫描；预算不够直接拒载（不触发 stb 的巨额分配）。
    GifHeaderBudget budget;
    if (!scan_gif_budget(buf, rd, budget)) { delete[] buf; return nullptr; }
    const uint64_t canvasPixels = (uint64_t)budget.w * (uint64_t)budget.h;
    if (canvasPixels == 0 ||
        budget.frames > kMaxGifDecodedPixels / canvasPixels) {
        delete[] buf;
        return nullptr;
    }
    const uint64_t totalPixels = canvasPixels * budget.frames;
    const size_t totalBytes = (size_t)totalPixels * 4;
    // 同一 key 重载时先释放旧实例，再按聚合预算淘汰最久未用的图。
    release_image_key(key);
    if (!reserve_image_budget(totalPixels, totalBytes)) {
        delete[] buf;
        return nullptr;
    }

    int w = 0, h = 0, frames = 0, ch = 0;
    int* delays = nullptr;
    unsigned char* pixels = stbi_load_gif_from_memory(buf, (int)fsize, &delays, &w, &h, &frames, &ch, 4);
    delete[] buf;

    if (pixels && frames > 0) {
        if (w <= 0 || h <= 0 || !delays) {
            if (delays) stbi_image_free(delays);
            stbi_image_free(pixels);
            return nullptr;
        }
        // 解码后再核一次实际尺寸/帧数预算（防御 header 与实际不一致）。
        const uint64_t actualCanvas = (uint64_t)(unsigned)w * (uint64_t)(unsigned)h;
        if (actualCanvas == 0 ||
            (uint64_t)(unsigned)frames > kMaxGifDecodedPixels / actualCanvas) {
            stbi_image_free(delays);
            stbi_image_free(pixels);
            return nullptr;
        }
        const uint64_t actualPixels = actualCanvas * (uint64_t)(unsigned)frames;
        ch = 4;
        auto* gif = new GifAnim();
        gif->pixels = pixels;  // stbi_malloc，不用 delete[]
        gif->w = w; gif->h = h; gif->ch = ch;
        gif->frame_count = frames;
        gif->delays = delays;  // stbi_malloc，clear_images 里 stbi_image_free
        gif->current_frame = 0;
        gif->cache_key = key;
        gif->container = this;
        // 第一帧作为初始 Fl_RGB_Image（像素数据已包含在 pixels 中）
        gif->image = new Fl_RGB_Image(pixels, w, h, ch);
        register_image_mem(key, actualPixels, (size_t)actualPixels * 4);
        m_gifs[key] = gif;
        return gif->image;     // 第一帧
    }
    if (delays) stbi_image_free(delays);
    if (pixels) stbi_image_free(pixels);
    return nullptr;
}

// URL 百分号解码：md4c-html 对 src/href 里所有非 ASCII 字节（中文、空格、
// 反斜杠等）做 %XX 编码（md4c-html.c: NEED_URL_ESC），而磁盘文件名是解码后的
// 原文 —— 不解码，_wfopen 永远找不到带中文/空格的本地图片。
// 只在出现合法 %XX（两位十六进制）时解码；孤立 '%'（如 "100%.png"）原样保留。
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

std::string MyContainer::resolve_image_path(const std::string& url, const std::string& base_url) const
{
    // 远程 URL 直接返回（浏览器语义：URL 保持编码形态，下载后按原名落盘）
    if (is_remote_url(url)) return url;

    auto deny = [&](const char* reason) -> std::string {
        // Never log the full document or URL; one line per source/reason is
        // enough to diagnose a rejected image without copying file contents.
        // Keys are truncated and bounded so a document full of unique 1 MB
        // data: URLs cannot grow the denial set without limit.
        std::string key = std::string(reason) + ":" + std::to_string(url.size()) + ":";
        key.append(url, 0, std::min<size_t>(url.size(), 96));
        if (!m_loggedImageDenials.count(key) &&
            m_loggedImageDenials.size() < kMaxLoggedImageDenials &&
            m_loggedImageDenialBytes + key.size() <= kMaxLoggedImageDenialBytes) {
            m_loggedImageDenials[key] = true;
            m_loggedImageDenialBytes += key.size();
            opLog("preview image denied: %s (source length %zu)", reason, url.size());
        }
        return {};
    };

    // This container has no data-URL decoder; never fall through and treat
    // the entire payload as a local filename either.
    std::string u = url_decode(url);
    for (unsigned char c : u)
        if (c < 0x20 || c == 0x7f) return deny("control character in path");
    if (u.compare(0, 5, "data:") == 0) return deny("data URL not supported");

    // Trusted resources generated by Pecia itself (formulas/mermaid) live in
    // the preview build directory and use absolute paths in generated HTML.
    // Authorizing the whole build dir would also authorize downloaded remote
    // assets under an attacker-chosen name, so only these two subdirectories
    // are exempted from the document-folder rule.
    auto inGeneratedDir = [&](const std::string& path, const std::string& leaf) {
        if (m_asset_dir.empty() || path.empty()) return false;
        std::error_code ec;
        fs::path root = fs::weakly_canonical(pathutil::fromUtf8(m_asset_dir), ec);
        if (ec) return false;
        fs::path generated = fs::weakly_canonical(root / leaf, ec);
        if (ec) return false;
        fs::path candidate = fs::weakly_canonical(pathutil::fromUtf8(path), ec);
        if (ec) return false;
        auto within = [](const fs::path& child, const fs::path& parent) {
            auto ci = child.begin(), pi = parent.begin();
            for (; pi != parent.end(); ++pi, ++ci) {
                if (ci == child.end()) return false;
                std::string a = ci->u8string(), b = pi->u8string();
                for (char& c : a) c = (char)tolower((unsigned char)c);
                for (char& c : b) c = (char)tolower((unsigned char)c);
                if (a != b) return false;
            }
            return ci != child.end();   // regular file below the directory
        };
        return within(candidate, generated);
    };
    if (inGeneratedDir(u, "formulas") || inGeneratedDir(u, "mermaid"))
        return pathutil::fromUtf8(u).lexically_normal().u8string();

    // No document directory (unsaved scratch document): do not fall back to
    // the process CWD or an absolute path from untrusted Markdown.
    if (base_url.empty()) return deny("no document directory");

    std::string base = base_url;
    {
        std::error_code baseEc;
        const fs::path basePath = pathutil::fromUtf8(base);
        if (std::filesystem::is_regular_file(basePath, baseEc)) {
            // Tolerate the same file-or-directory dual form accepted by
            // md_to_html: callers may pass tab->doc->filePath() directly.
            base = basePath.parent_path().u8string();
            if (base.empty()) return deny("invalid document base");
            base += '\\';
        } else if (!std::filesystem::is_directory(basePath, baseEc)) {
            return deny("document directory unavailable");
        }
    }
    if (base.back() != '/' && base.back() != '\\') {
        const size_t slash = base.find_last_of("/\\");
        if (slash == std::string::npos) return deny("invalid document base");
        base.resize(slash + 1);
    }
    if (base.compare(0, 2, "\\\\") == 0 || base.compare(0, 2, "//") == 0)
        return deny("UNC document base");

    // Reject UNC/device/rooted and drive-qualified input before joining. The
    // product decision is intentionally deny-only: opting into every absolute
    // local image would need explicit per-document authorization UI/policy.
    if (u.empty()) return deny("empty path");
    if (u.compare(0, 2, "\\\\") == 0 || u.compare(0, 2, "//") == 0)
        return deny("UNC path");
    if (u[0] == '/' || u[0] == '\\') return deny("absolute path");
    if (u.size() >= 2 && u[1] == ':') return deny("drive-qualified path");
    if (u.compare(0, 4, "\\\\?\\") == 0 || u.compare(0, 4, "\\\\.\\") == 0)
        return deny("device path");

    std::error_code ec;
    fs::path docRoot = fs::weakly_canonical(pathutil::fromUtf8(base), ec);
    if (ec) return deny("cannot canonicalize document directory");
    fs::path candidate = fs::weakly_canonical(pathutil::fromUtf8(base + u), ec);
    if (ec) return deny("cannot canonicalize image path");

    // Path-component comparison also prevents prefix tricks such as
    // "notes2\secret.png" escaping a document folder named "notes".
    auto rootIt = docRoot.begin();
    auto candIt = candidate.begin();
    for (; rootIt != docRoot.end(); ++rootIt, ++candIt) {
        if (candIt == candidate.end()) return deny("outside document directory");
        std::string a = rootIt->u8string();
        std::string b = candIt->u8string();
        for (char& c : a) c = (char)tolower((unsigned char)c);
        for (char& c : b) c = (char)tolower((unsigned char)c);
        if (a != b) return deny("outside document directory");
    }
    if (candIt == candidate.end()) {
        // The path names the directory itself, not an image file.
        return deny("not a file");
    }

    // Reject hidden components BELOW the document root, including .ssh and
    // .env-style names. Do not reject an already dot-prefixed ancestor such
    // as C:\Users\.notes\docs merely because the root itself is hidden.
    auto rootEnd = docRoot.end();
    auto itRoot = docRoot.begin();
    auto itCand = candidate.begin();
    for (; itRoot != rootEnd; ++itRoot, ++itCand) {}
    for (; itCand != candidate.end(); ++itCand) {
        const std::string part = itCand->u8string();
        if (!part.empty() && part[0] == '.') return deny("hidden path component");
    }
    const DWORD attrs = GetFileAttributesW(candidate.wstring().c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_HIDDEN))
        return deny("hidden file");
    return candidate.u8string();
}

std::string MyContainer::image_open_target(const std::string& src)
{
    // 白名单先行：文档里的 ![](x.exe) 连路径解析都不做，直接当"没有可打开的图片"。
    if (src.empty() || !is_external_openable_image_name(src)) return std::string();

    std::string full = resolve_image_path(src, m_base_url);
    if (!is_remote_url(full))
        return GetFileAttributesW(widen(full).c_str()) == INVALID_FILE_ATTRIBUTES
                   ? std::string()
                   : full;

    // 远程图：预览时已经按 URL 原名落盘到产物目录（见 load_image_file），
    // 与浏览器/导出共用同一份文件。还没下载完（或下载失败）→ 磁盘上没有，
    // 返回原 URL 让上层用浏览器打开，双击不会是"没反应"。
    std::string dir = m_asset_dir;
    if (dir.empty()) dir = pathutil::exeDir() + "\\temp";
    while (!dir.empty() && (dir.back() == '\\' || dir.back() == '/')) dir.pop_back();
    const std::string name = m_remoteNames->assign(full);
    if (dir.empty() || name.empty()) return full;
    const std::string file = dir + "\\" + name;
    if (GetFileAttributesW(widen(file).c_str()) == INVALID_FILE_ATTRIBUTES) return full;
    return file;
}

// 按 URL 类型分派加载缓存文件：SVG 用 resvg 渲染，GIF 走多帧动画，
// 其余按位图（stb）。远程"下载完成"与"缓存已存在"两条路径共用本函数——
// 若两条路径各自分派，一旦漏掉 SVG 就会出现"首次显示、再次打开变占位"
// （stb 无法解析 SVG 文本）。
Fl_Image* MyContainer::load_cached_image(const std::string& cache_file,
                                         const std::string& url)
{
    if (is_svg_path(url)) {
        std::string svg_text = read_file(cache_file.c_str());
        return svg_text.empty() ? nullptr : load_svg_text(svg_text, url);
    }
    if (is_gif_path(url)) return load_gif_file(cache_file, url);
    return load_bitmap_file(cache_file, url);
}

Fl_Image* MyContainer::load_image_file(const std::string& path)
{
    // 检查缓存
    auto it = m_images.find(path);
    if (it != m_images.end()) {
        touch_image_key(path);
        return it->second;
    }
    // 同一 key 重新加载（强制刷新/晚到下载）前先释放旧实例与记账。
    release_image_key(path);

    Fl_Image* img = nullptr;

    if (is_remote_url(path))
    {
        // 远程图片：异步下载（后台线程），下载完成回主线程加载并重绘。
        // 同步 WinHTTP 只在后台线程执行（慢网不会阻塞 UI），并有超时与大小上限。
        //
        // 下载目标仍然是【预览产物目录本身】（temp/<文档名>-<PID>/），文件名
        // 用 URL 原始名字与真实扩展名。这个目录同时是浏览器/导出的资源目录，
        // 所以下游契约（可读名、每张图一份、自包含导出）完全不变。
        //
        // 唯一新增的是【取字节】的来源：先查跨启动的 temp/remote-cache。
        // 命中时把缓存文件 hardlink/copy 成资产目录里的同名文件，后续仍走
        // load_cached_image()；未命中才真正下载。缓存只存字节，不改变预览、
        // 导出、浏览器打开的任何判断。手动刷新（Ctrl+R）会跳过缓存并重新下载。
        //
        // 便携：目录一律在 exe 之下，绝不写 exe 之外（%TEMP% 会污染系统临时
        // 目录，与"便携程序"目标冲突）。拿不到目录则放弃下载。
        std::string cache_dir = m_asset_dir;
        if (cache_dir.empty()) cache_dir = pathutil::exeDir() + "\\temp";
        while (!cache_dir.empty() &&
               (cache_dir.back() == '\\' || cache_dir.back() == '/'))
            cache_dir.pop_back();

        if (!m_remoteDirReserved) {
            m_remoteNames->reserveDirectory(cache_dir);
            m_remoteDirReserved = true;
        }
        const std::string local_name = m_remoteNames->assign(path);
        if (!cache_dir.empty() && !local_name.empty()) {
            CreateDirectoryW(widen(cache_dir).c_str(), NULL);
            std::string cache_file = cache_dir + "\\" + local_name;
            const bool force = m_force_remote_refresh;

            if (!force &&
                GetFileAttributesW(widen(cache_file).c_str()) != INVALID_FILE_ATTRIBUTES) {
                // 本次运行已下载/物化过 → 直接加载。必须走统一分派：
                // 这里若只判 GIF，SVG 会被误送进 stb_image 而变成占位图
                //（首次能显示、之后不能）。
                img = load_cached_image(cache_file, path);
            } else if (!force &&
                       copy_remote_image_from_cache(path, cache_file,
                                                   kRemoteImageCacheTtlSeconds)) {
                // 跨启动缓存命中：文件已经物化成资产目录里的正常名字。
                img = load_cached_image(cache_file, path);
            } else {
                if (force) DeleteFileW(widen(cache_file).c_str());

                // 后台下载：任务持 weak_ptr（容器析构后回调为空操作）。
                // 每一代都有独立状态；下载永远先写唯一 staging，只有状态仍有效
                // 时才发布到共享缓存/资产目录，过期结果只清理临时文件。
                if (!m_remoteState) m_remoteState = std::make_shared<RemoteGenerationState>();
                auto state = m_remoteState;
                // Multiple IMG elements referencing one URL can call this
                // before the first response arrives. Share that one request;
                // a repeated download could overwrite the same asset and load
                // competing GIF instances under the same key.
                if (m_remoteInFlight.find(path) != m_remoteInFlight.end()) {
                    release_image_key(path);
                    img = unsupportedImage();
                    m_images[path] = img;
                    return img;
                }
                m_remoteInFlight[path] = state;
                ++state->pending;
                auto wp = shared_from_this();
                try {
                std::thread([wp, state, path, cache_file]() {
                    // 红线 6: 后台线程入口首层兜底，异常不能逃出线程触发 terminate。
                    auto postFailure = [&]() {
                        try {
                            auto task = new RemoteFail{wp, state, path};
                            Fl::awake(remote_download_fail_cb, task);
                        } catch (...) {
                            // 连失败通知都分配不出来时只能记日志
                        }
                    };
                    try {
                        std::string staging = remote_image_cache_file(path);
                        if (!staging.empty()) ensure_remote_image_cache_dir();
                        else staging = cache_file;
                        staging += ".download-" + std::to_string(GetCurrentProcessId()) +
                                   "-" + std::to_string(GetCurrentThreadId()) + ".tmp";
                        DeleteFileW(widen(staging).c_str());

                        // Use the same bounded WinHTTP fetch as export: it caps
                        // bytes while streaming and removes truncated staging.
                        const bool fetched = default_remote_fetch()(path, staging);
                        if (fetched) {
                            bool publish = false;
                            {
                                std::lock_guard<std::mutex> lock(remotePublishMutex());
                                if (state->valid.load()) {
                                    publish = true;
                                    commit_remote_image_cache(path, staging, cache_file);
                                    DeleteFileW(widen(staging).c_str());   // best-effort cleanup
                                }
                            }
                            if (publish) {
                                auto task = new RemoteDone{wp, state, path, cache_file};
                                Fl::awake(remote_download_done_cb, task);
                            } else {
                                DeleteFileW(widen(staging).c_str());
                            }
                        } else {
                            DeleteFileW(widen(staging).c_str());
                            // 下载失败 → 主线程显示占位（不重试，刷新预览可重新触发）
                            postFailure();
                        }
                    } catch (const std::exception& e) {
                        opLog("preview remote fetch thread exception: %s", e.what());
                        postFailure();
                    } catch (...) {
                        opLog("preview remote fetch thread unknown exception");
                        postFailure();
                    }
                }).detach();
                } catch (...) {
                    if (state->pending > 0) --state->pending;
                    auto flight = m_remoteInFlight.find(path);
                    if (flight != m_remoteInFlight.end() && flight->second == state)
                        m_remoteInFlight.erase(flight);
                    release_image_key(path);
                    img = unsupportedImage();
                    m_images[path] = img;
                    return img;
                }
            }
        }
    }
    else
    {
        // 本地文件
        if (is_svg_path(path))
        {
            // 用 mmdr FFI（resvg 0.47）直接渲染 SVG 为位图（自动使用系统字体）
            std::string svg_text = read_file(path.c_str());
            if (!svg_text.empty()) {
                img = load_svg_text(svg_text, path);
            }
            if (!img) return unsupportedImage();   // 加载失败 → 占位
        }
        else if (is_gif_path(path))
        {
            // GIF：加载所有帧并注册动画（远程缓存文件也复用同一逻辑）
            img = load_gif_file(path, path);
            if (!img) return unsupportedImage();   // GIF 加载失败 → 占位
        }
        else
        {
            // 位图用 stb_image 加载 + 手动缩放
            // 注意：必须 else，否则 SVG/GIF 分支成功加载的图片也会被此块
            // 用 stbi_load 重新解码并覆盖（SVG 永远显示占位、GIF 动画失效）。
            // 解码前用图像头预检宽高与总像素，超限直接拒载，不分配解码缓冲。
            int iw = 0, ih = 0, ich = 0;
            if (!stbi_info_utf8(path.c_str(), &iw, &ih, &ich) ||
                !within_bitmap_decode_budget(iw, ih))
                return unsupportedImage();
            unsigned char* data = stbi_load_utf8(path.c_str(), &iw, &ih, &ich, 4);
            if (data) {
                ich = 4;
                int longer = std::max(iw, ih);
                int nw = iw, nh = ih;
                // 公式和 mermaid 不缩放
                bool no_scale = (path.find("formulas") != std::string::npos)
                             || (path.find("mermaid") != std::string::npos);
                bool fromStbi = true;
                if (!no_scale && longer > 200) {
                    float sc = 200.0f / longer;
                    int tw = std::max(1, (int)(iw * sc));
                    int th = std::max(1, (int)(ih * sc));
                    // 乘法一律走 size_t，并先校验溢出；拿不到副本就保留原图，
                    // 不把错误尺寸交给 Fl_RGB_Image（那会按小缓冲读大图）。
                    const size_t limit = std::numeric_limits<size_t>::max();
                    const bool overflow = (size_t)tw > limit / (size_t)th / (size_t)ich;
                    if (!overflow) {
                        const size_t bytes = (size_t)tw * (size_t)th * (size_t)ich;
                        auto* dst = new (std::nothrow) unsigned char[bytes]();
                        if (dst) {
                            for (int y = 0; y < th; y++) {
                                int sy = y * ih / th;
                                for (int x = 0; x < tw; x++) {
                                    int sx = x * iw / tw;
                                    memcpy(dst + ((size_t)y * tw + x) * ich,
                                           data + ((size_t)sy * iw + sx) * ich, ich);
                                }
                            }
                            stbi_image_free(data);
                            data = dst;
                            nw = tw; nh = th;
                            iw = nw; ih = nh;
                            fromStbi = false;           // now a new[] buffer
                        }
                    }
                }
                const uint64_t pixels = (uint64_t)(unsigned)iw * (uint64_t)(unsigned)ih;
                const size_t bytes = pixels * (size_t)ich;
                forget_image_key(path);
                if (!reserve_image_budget(pixels, bytes)) {
                    if (fromStbi) stbi_image_free(data);
                    else delete[] data;
                    return unsupportedImage();
                }
                remember_owned_pixels(path, data, fromStbi);
                register_image_mem(path, pixels, bytes);
                img = new Fl_RGB_Image(data, iw, ih, ich);
            } else {
                return unsupportedImage();   // 解码失败（格式不支持/损坏）→ 占位
            }
        }
    }

    // 存入缓存
    m_images[path] = img;
    touch_image_key(path);
    return img;
}

void MyContainer::load_image(const char* src, const char* baseurl, bool /*redraw_on_ready*/)
{
    if (!src || !*src) return;
    std::string full = resolve_image_path(src, baseurl ? baseurl : m_base_url);
    load_image_file(full);
}

void MyContainer::get_image_size(const char* src, const char* baseurl, litehtml::size& sz)
{
    sz.width = litehtml::pixel_t(0);
    sz.height = litehtml::pixel_t(0);
    if (!src || !*src) return;

    std::string full = resolve_image_path(src, baseurl ? baseurl : m_base_url);
    auto it = m_images.find(full);
    Fl_Image* img = nullptr;
    if (it != m_images.end()) {
        img = it->second;
        touch_image_key(full);
    } else {
        // 尝试加载
        img = load_image_file(full);
    }

    if (img && img->w() > 0 && img->h() > 0) {
        // 图片跟随同一缩放基准：布局框按 m_font_scale 放大，draw_image 再
        // 把源图缩放到该布局框。公式/mermaid 是位图，放大后不会重新渲染
        // （略糊但无需向 RaTeX/mmdr 传不同参数），与文字比例保持一致。
        const float s = m_font_scale;
        sz.width  = litehtml::pixel_t((float)img->w() * s);
        sz.height = litehtml::pixel_t((float)img->h() * s);
    }
}

namespace {

// Fl_Image 的像素占用（字节）。d() 是每像素字节数，RGB/RGBA 图通常为 3 或 4；
// 返回 0 时按 4 估（宁可多算，让 LRU 保守一点）。
inline size_t image_bytes(const Fl_Image* img)
{
    if (!img || img->w() <= 0 || img->h() <= 0) return 0;
    int d = img->d() > 0 ? img->d() : 4;
    return static_cast<size_t>(img->w()) * static_cast<size_t>(img->h()) *
           static_cast<size_t>(d);
}

}  // namespace

Fl_Image* MyContainer::find_scaled(const std::string& key)
{
    auto it = m_scaledImages.find(key);
    if (it == m_scaledImages.end()) return nullptr;

    // 命中 → 提到 MRU。std::list::splice 不使迭代器失效，所以索引不必更新。
    auto iit = m_scaledLruIndex.find(key);
    if (iit != m_scaledLruIndex.end() && iit->second != std::prev(m_scaledLru.end()))
        m_scaledLru.splice(m_scaledLru.end(), m_scaledLru, iit->second);
    return it->second;
}

void MyContainer::drop_scaled(const std::string& key)
{
    auto it = m_scaledImages.find(key);
    if (it != m_scaledImages.end()) {
        m_scaledBytes -= image_bytes(it->second);
        delete it->second;
        m_scaledImages.erase(it);
    }
    auto iit = m_scaledLruIndex.find(key);
    if (iit != m_scaledLruIndex.end()) {
        m_scaledLru.erase(iit->second);
        m_scaledLruIndex.erase(iit);
    }
}

bool MyContainer::insert_scaled(const std::string& key, Fl_Image* img)
{
    const size_t need = image_bytes(img);
    // 单条就超过缓存上限时不能直接入缓存（否则 m_scaledBytes 永久破限，
    // 后续淘汰甚至会把缓存清空也放不下它）。返回 false，由调用方显示并释放。
    if (need > kScaledCacheMaxBytes) return false;

    // 已存在同 key（GIF 换帧等）→ 先删旧的，避免计数错乱
    if (m_scaledImages.count(key)) drop_scaled(key);

    // 淘汰最久未用的单条，直到能放下。注意是「淘汰一条」而不是「全清」：
    // 全清会让图片数刚超过上限的文档进入「每帧重建全部」的抖动。
    while (!m_scaledLru.empty() &&
           (m_scaledBytes + need > kScaledCacheMaxBytes ||
            m_scaledLru.size() + 1 > kScaledCacheMaxCount))
    {
        drop_scaled(m_scaledLru.front());
    }

    m_scaledImages[key] = img;
    m_scaledLru.push_back(key);
    m_scaledLruIndex[key] = std::prev(m_scaledLru.end());
    m_scaledBytes += need;
    return true;
}

void MyContainer::clear_scaled()
{
    for (auto& [k, img] : m_scaledImages) delete img;
    m_scaledImages.clear();
    m_scaledLru.clear();
    m_scaledLruIndex.clear();
    m_scaledBytes = 0;
}

void MyContainer::draw_image(litehtml::uint_ptr /*hdc*/, const litehtml::background_layer& layer,
                             const std::string& url, const std::string& base_url)
{
    // 视口裁剪：完全落在可见矩形外的图直接跳过 —— 不解码、不缩放、不绘制。
    //
    // litehtml 的 draw_children() 只按 is_visible()（display/visibility）过滤，
    // 不做视口裁剪，整篇文档的每个元素每帧都会走到这里。没有这道门，一篇 100 张
    // 图的文档滚动时，屏幕外的图也会每帧被复制成 1.65 MB 的缩放副本。
    //
    // 只排除「完全不相交」的情况：跨视口边界的图照常绘制，不会缺一块。
    const litehtml::position& box = layer.border_box;
    ++m_draw_image_calls;
    if (m_has_view_clip && box.width > 0 && box.height > 0 &&
        !rects_intersect(box, m_view_clip))
    {
        ++m_draw_image_skipped;
        return;
    }

    std::string full = resolve_image_path(url, base_url.empty() ? m_base_url : base_url);
    // V-44: 记入本帧可见集合 —— GIF 只在可见时续期，分块模式帧尾据此回收
    // 滚出视口的图片/GIF（像素缓冲与定时器）。
    if (!full.empty()) m_visibleImageKeys.insert(full);
    auto it = m_images.find(full);
    Fl_Image* img = nullptr;
    if (it != m_images.end()) {
        img = it->second;
        touch_image_key(full);
    } else {
        img = load_image_file(full);
    }

    if (!img || img->w() <= 0 || img->h() <= 0) return;

    // 如果是 GIF 且尚未开始播放，启动动画
    auto git = m_gifs.find(full);
    if (git != m_gifs.end() && git->second && git->second->frame_count > 1) {
        GifAnim* gif = git->second;
        if (!Fl::has_timeout(gif_timer_cb, gif)) {
            int delay = gif->delays
                ? std::max(kMinGifDelayMs, gif->delays[gif->current_frame])
                : kMinGifDelayMs;
            Fl::add_timeout(delay / 1000.0, gif_timer_cb, gif);
        }
    }

    // 布局框与图片源尺寸不同时，按布局框缩放绘制。
    // Fl_Image::draw 的 W/H 参数是裁剪语义（源图大于目标时只画左上角），
    // 因此先 copy 出目标尺寸（BILINEAR 缩放）再 1:1 绘制，结果按目标尺寸缓存。
    Fl_Image* draw_img = img;
    bool temp_scaled = false;
    int bw = (int)box.width, bh = (int)box.height;
    if (bw > 0 && bh > 0 && (bw != img->w() || bh != img->h())) {
        std::string key = full + "@" + std::to_string(bw) + "x" + std::to_string(bh);
        if (Fl_Image* cached = find_scaled(key)) {
            draw_img = cached;
        } else {
            draw_img = img->copy(bw, bh);
            // copy() 在内存不足/尺寸非法时可能返回 nullptr；insert_scaled 会
            // 解引用它，draw_img->draw 更是直接崩。缩放副本拿不到就退回原图。
            if (draw_img) {
                if (insert_scaled(key, draw_img))
                    temp_scaled = false;    // 缓存接管所有权
                else
                    temp_scaled = true;     // 太大：本次显示后立即释放
            } else {
                draw_img = img;
            }
        }
    }
    draw_img->draw((int)box.x, (int)box.y);
    if (temp_scaled) delete draw_img;

    // 1px 黑色边框
    fl_color(fl_rgb_color(0, 0, 0));
    fl_rect((int)box.x, (int)box.y,
            (int)box.width, (int)box.height);
}

// ---------- GIF 动画 ----------

void MyContainer::gif_timer_cb(void* data)
{
    // 红线 6: FLTK 定时器回调首层兜底，异常不能逃出事件循环。
    try {
        auto* gif = (GifAnim*)data;
        if (!gif || !gif->pixels || gif->frame_count <= 1) return;
        MyContainer* c = gif->container;
        if (!c) return;
        // 所属 GIF 已被 dispose（定时器本应已 remove，双重保险防 UAF）。
        auto reg = c->m_gifs.find(gif->cache_key);
        if (reg == c->m_gifs.end() || reg->second != gif) return;
        // V-44: 不在最近一帧可见集合（滚出视口 / 块已释放）→ 不再续期、不重绘。
        // 滚回可见时 draw_image 会用 !Fl::has_timeout 自动重新拉起定时器。
        if (!c->m_visibleImageKeys.count(gif->cache_key)) return;

        // 更新到下一帧
        gif->current_frame = (gif->current_frame + 1) % gif->frame_count;

        // 更新 Fl_RGB_Image 指向当前帧数据（所有乘加走 size_t，防 32 位溢出越界）
        if (gif->w <= 0 || gif->h <= 0 || gif->ch <= 0) return;
        const size_t frame_size =
            (size_t)(unsigned)gif->w * (size_t)(unsigned)gif->h * (size_t)(unsigned)gif->ch;
        const size_t frame_count = (size_t)gif->frame_count;
        if (frame_size == 0 || frame_count > std::numeric_limits<size_t>::max() / frame_size)
            return;
        const size_t total = frame_size * frame_count;
        const size_t offset = (size_t)gif->current_frame * frame_size;
        if (offset > total || total - offset < frame_size) return;
        const uchar* frame_data = gif->pixels + offset;
        Fl_RGB_Image* new_img = new Fl_RGB_Image(frame_data, gif->w, gif->h, gif->ch);
        delete gif->image;
        gif->image = new_img;

        // 更新 m_images 缓存
        if (!gif->cache_key.empty()) {
            auto& imgs = c->m_images;
            auto kit2 = imgs.find(gif->cache_key);
            if (kit2 != imgs.end()) {
                kit2->second = gif->image;
            }
            // 帧更新后旧缩放缓存失效（key 前缀 = 路径@）。
            // 必须走 drop_scaled() 而不是直接 erase —— LRU 链与字节计数要同步，
            // 否则 m_scaledBytes 会虚高，淘汰逻辑提前触发。
            std::string prefix = gif->cache_key + "@";
            std::vector<std::string> stale;
            for (const auto& [k, si] : c->m_scaledImages) {
                if (k.compare(0, prefix.size(), prefix) == 0) stale.push_back(k);
            }
            for (const auto& k : stale) c->drop_scaled(k);
        }

        // 安排下一帧（delay=0 的 GIF 钳到最小 100ms，避免 72 次/秒重绘风暴）
        c->touch_image_key(gif->cache_key);
        int delay = gif->delays
            ? std::max(kMinGifDelayMs, gif->delays[gif->current_frame])
            : kMinGifDelayMs;
        Fl::add_timeout(delay / 1000.0, gif_timer_cb, gif);

        // 只重绘所属预览视图（旧实现 Fl::first_window()->redraw() 会把整窗
        // 甚至弹出的模态对话框每 20-100ms 标脏重绘一次）。
        if (c->m_repaint_cb) c->m_repaint_cb();
    } catch (const std::exception& e) {
        opLog("preview gif timer exception: %s", e.what());
    } catch (...) {
        opLog("preview gif timer unknown exception");
    }
}

// ---------- 背景填充 ----------

void MyContainer::draw_solid_fill(litehtml::uint_ptr, const litehtml::background_layer& layer,
                                  const litehtml::web_color& color)
{
    auto& p = layer.border_box;
    if (p.width <= 0 || p.height <= 0) return;
    fl_color(fl_rgb_color(color.red, color.green, color.blue));
    // 内缩 1px 避免与边框绘制区域重叠产生视觉伪影
    float bw = 1.0f;
    fl_rectf((int)(p.x + bw), (int)(p.y + bw),
             (int)(p.width - bw * 2), (int)(p.height - bw * 2));
}

void MyContainer::draw_linear_gradient(litehtml::uint_ptr hdc, const litehtml::background_layer& layer,
                                       const litehtml::background_layer::linear_gradient& g)
{
    if (!g.color_points.empty()) draw_solid_fill(hdc, layer, g.color_points.front().color);
}
void MyContainer::draw_radial_gradient(litehtml::uint_ptr hdc, const litehtml::background_layer& layer,
                                       const litehtml::background_layer::radial_gradient& g)
{
    if (!g.color_points.empty()) draw_solid_fill(hdc, layer, g.color_points.front().color);
}
void MyContainer::draw_conic_gradient(litehtml::uint_ptr hdc, const litehtml::background_layer& layer,
                                       const litehtml::background_layer::conic_gradient& g)
{
    if (!g.color_points.empty()) draw_solid_fill(hdc, layer, g.color_points.front().color);
}

// ---------- 边框 ----------

void MyContainer::draw_borders(litehtml::uint_ptr, const litehtml::borders& borders,
                               const litehtml::position& draw_pos, bool)
{
    auto visible = [](const litehtml::border& b) {
        return b.width > 0.0f
            && b.style != litehtml::border_style_none
            && b.style != litehtml::border_style_hidden;
    };

    // 像素量化：坐标四舍五入，边框宽度最小 1px。
    // 原来一律 (int) 直接截断：CSS 的 1px 边框在字体缩放(0.6~2.5)后
    // 常落在 x.5 这类位置上，截断使相邻单元格的同一条网格线错开一个
    // 像素（或各画一条、叠加成 2px），于是表格线看起来粗细不一。
    // 统一用同一个量化函数，保证同一条网格线落在同一像素行/列上。
    auto px   = [](float v) { return (int)floorf(v + 0.5f); };
    auto bwid = [](float v) { int w = (int)floorf(v + 0.5f); return w < 1 ? 1 : w; };
    auto setcol = [](const litehtml::border& b) {
        fl_color(fl_rgb_color(b.color.red, b.color.green, b.color.blue));
    };

    int x = px(draw_pos.x);
    int y = px(draw_pos.y);
    int w = px(draw_pos.width);
    int h = px(draw_pos.height);
    if (w <= 0 || h <= 0) return;

    int bt = visible(borders.top)    ? bwid(borders.top.width)    : 0;
    int bb = visible(borders.bottom) ? bwid(borders.bottom.width) : 0;
    int bl = visible(borders.left)   ? bwid(borders.left.width)   : 0;
    int br = visible(borders.right)  ? bwid(borders.right.width)  : 0;

    if (bt) {
        if (bt > h) bt = h;
        setcol(borders.top);
        fl_rectf(x, y, w, bt);
    }
    if (bb && h > bt) {
        int yy = y + h - bb;
        int hh = bb;
        // 高度不足时退让，避免 bottom 反盖住 top 造成角点加深
        if (yy < y + bt) { yy = y + bt; hh = h - bt; }
        if (hh > 0) { setcol(borders.bottom); fl_rectf(x, yy, w, hh); }
    }

    // 左右边框夹在上下边框之间，避免四角被画两次（叠加处颜色加深）
    int innerY = y + bt;
    int innerH = h - bt - bb;
    if (innerH <= 0) return;
    if (bl) {
        if (bl > w) bl = w;
        setcol(borders.left);
        fl_rectf(x, innerY, bl, innerH);
    }
    if (br && w > bl) {
        int xx = x + w - br;
        int ww = br;
        if (xx < x + bl) { xx = x + bl; ww = w - bl; }
        if (ww > 0) { setcol(borders.right); fl_rectf(xx, innerY, ww, innerH); }
    }
}

// ---------- 杂项 ----------

void MyContainer::set_caption(const char*) {}
void MyContainer::set_base_url(const char* base_url)
{
    if (base_url) m_base_url = base_url;
    else m_base_url.clear();
}
void MyContainer::link(const std::shared_ptr<litehtml::document>&, const litehtml::element::ptr&) {}
void MyContainer::on_anchor_click(const char* url, const litehtml::element::ptr&)
{
    if (!url || !*url) return;
    if (url[0] == '#' && m_anchor_cb) {
        // 分块模式：没有单一 document，交给视图在块表里找（见 BlockLayout）。
        // 全量模式下 m_doc 非空，走下面的元素级精确定位更好，所以这条在前、
        // 但不 return —— 由下面的分支决定是否还需要做像素级定位。
        if (!m_doc) {
            m_anchor_cb(std::string(url + 1));
            return;
        }
    }
    if (url[0] == '#' && m_doc && m_scroll_cb) {
        std::string target = url + 1;
        // 从文档树中查找 id 匹配的元素
        std::function<litehtml::element::ptr(const litehtml::element::ptr&, const std::string&)> find;
        find = [&find](const litehtml::element::ptr& el, const std::string& id) -> litehtml::element::ptr {
            const char* attr = el->get_attr("id");
            if (attr && id == attr) return el;
            for (auto& child : el->children()) {
                auto found = find(child, id);
                if (found) return found;
            }
            return nullptr;
        };
        auto el = find(m_doc->root(), target);
        if (el) {
            litehtml::position pos = el->get_placement();
            m_scroll_cb((int)pos.y);
        }
        return;
    }
    // 非锚点链接（http(s) / 本地相对路径）：原样交回上层。预览层不直接调
    // ShellExecute —— 协议白名单与相对路径解析都在 MainWindow，和编辑区
    // Ctrl+Click 用同一套规则。
    if (url[0] != '#' && m_link_cb) m_link_cb(url);
}
void MyContainer::on_mouse_event(const litehtml::element::ptr&, litehtml::mouse_event) {}
void MyContainer::set_cursor(const char*) {}
void MyContainer::transform_text(std::string&, litehtml::text_transform) {}
void MyContainer::import_css(std::string&, const std::string&, std::string&) {}

void MyContainer::set_clip(const litehtml::position& pos, const litehtml::border_radiuses&)
{
    ++m_clip_depth;
    fl_push_clip((int)pos.x, (int)pos.y,
                 (int)pos.width, (int)pos.height);
}
void MyContainer::del_clip()
{
    // 没有配对的 set_clip 时**绝不能** fl_pop_clip()：FLTK 的裁剪栈是全局的，
    // 多弹一次就会把调用方（ViewWidget::draw 里那层「只画面板可视区」的
    // push_clip）弹掉，之后的绘制要么画到面板外，要么落进一个错误的裁剪区。
    // 表现就是分块预览里「整块内容全是空白」。计数与弹栈必须同进同退。
    if (m_clip_depth <= 0) return;
    --m_clip_depth;
    fl_pop_clip();
}

void MyContainer::get_viewport(litehtml::position& viewport) const
{
    viewport.x      = litehtml::pixel_t(0);
    viewport.y      = litehtml::pixel_t(0);
    viewport.width  = litehtml::pixel_t((float)m_viewport_w);
    viewport.height = litehtml::pixel_t((float)m_viewport_h);
}

litehtml::element::ptr MyContainer::create_element(const char*, const litehtml::string_map&,
                                                   const std::shared_ptr<litehtml::document>&)
{
    return nullptr;
}

void MyContainer::get_media_features(litehtml::media_features& media) const
{
    memset(&media, 0, sizeof(media));
    media.type          = litehtml::media_type_screen;
    media.width         = (float)m_viewport_w;
    media.height        = (float)m_viewport_h;
    media.device_width  = (float)m_viewport_w;
    media.device_height = (float)m_viewport_h;
    media.color         = 8;
    media.monochrome    = 0;
    media.color_index   = 256;
    media.resolution    = (float)(int)m_screen_dpi;
}

void MyContainer::get_language(std::string& language, std::string& culture) const
{
    language = "zh";
    culture  = "zh-CN";
}

// ==================== ViewWidget ====================

ViewWidget::ViewWidget(int x, int y, int w, int h, MyContainer* container)
    : Fl_Widget(x, y, w, h), m_container(container)
{
    // 使用 FLAT_BOX + 白色背景，让 FLTK 在 draw() 前自动清空背景，
    // 避免分割线拖动后旧内容残留在新分配的区域内。
    box(FL_FLAT_BOX);
    color(FL_WHITE);
    // 分块模式（大文档）下正文里的 #anchor 链接由视图自己在块表里定位。
    if (m_container) {
        m_container->set_anchor_callback([this](const std::string& id) {
            if (scroll_to_anchor(id)) redraw();
        });
        // V-44: GIF 帧更新只重绘本预览视图（容器可能比视图活得久，析构时清）。
        m_container->set_repaint_callback([this]() { redraw(); });
    }
}

ViewWidget::~ViewWidget()
{
    if (m_container) m_container->set_repaint_callback({});
    // resize() schedules a re-render 120 ms later. Closing the preview or
    // switching tabs inside that window deletes this widget, and the pending
    // callback would then dereference freed memory - cancel it on the way out.
    cancel_deferred_render();
}

void ViewWidget::load_and_render(const std::string& html)
{
    // 红线 6: 回调/重排入口首层 try/catch 兜底。Litehtml parsing and layout
    // allocate per-node DOM structures: a huge document can throw bad_alloc
    // here. The preview no longer has a size limit (see MainWindow.h), so this
    // path is reachable — and an escaping exception would unwind straight out
    // of the FLTK event loop and take the whole process (with every other
    // tab's unsaved work) down with it. Report it in the panel instead.
    try {
        if (!m_container) return;
        // 取消可能挂起的防抖重排——新文档已加载，旧宽度的重排无意义。
        cancel_deferred_render();
        // 换文档/重排 = 旧文档的文本几何全部作废，选区不能跨这一代存活。
        reset_selection();
        // 内容变了 = 换文档：上一个文档的图片解码结果与文本测量结果全部作废。
        // 内容没变只是重排（拖分隔条 / 字体缩放）时**不能清** —— 清了就得把
        // 所有图片重新解码、所有文本重新测量一遍，滚动和拖拽会卡一下。
        if (m_current_html != html) {
            m_container->clear_images();
            m_container->clear_text_width_cache();
        }
        m_current_html = html;
        mdv_prof_tw_reset();

        // 大文档先试分块。一个 document 的内存是「节点数 × 约 1.3 KB」，1 MB 的
        // markdown 会到 436 MB；分块后只保视口附近几块（原型实测 38 MB）。
        // 分块失败（结构异常 / 覆盖度不足）时静默退回全量路径，行为与从前一致。
        if (html.size() >= kChunkThreshold && render_chunked(html))
        {
            m_renderError.clear();
            redraw();
            return;
        }

        // 全量路径：清掉上一次可能存在的分块状态。否则 has_content()/draw()
        // 会继续按分块分支走，而 content_height() 用的是旧的块表。
        if (m_blocks && m_blocks->active()) m_blocks->clear();

        auto tp0 = std::chrono::steady_clock::now();
        auto doc = litehtml::document::createFromString(html.c_str(), m_container);
        auto tp1 = std::chrono::steady_clock::now();
        mdv_prof_tw_report("parse");
        mdv_prof_ms("parse(createFromString)", std::chrono::duration<double, std::milli>(tp1 - tp0).count());
        if (!doc) return;
        m_container->set_document(doc);
        m_scroll_y = 0;
        m_scroll_x = 0;
        doc->render(litehtml::pixel_t((float)w()));
        auto tp2 = std::chrono::steady_clock::now();
        mdv_prof_ms("layout(render)", std::chrono::duration<double, std::milli>(tp2 - tp1).count());
        m_renderError.clear();
        redraw();
    } catch (const std::bad_alloc &) {
        opLog("preview load_and_render: out of memory");
        m_current_html.clear();
        if (m_container) m_container->set_document(nullptr);
        m_scroll_y = 0;
        m_scroll_x = 0;
        set_render_error(I18n::get("preview.fail.oom"));
    } catch (...) {
        opLog("preview load_and_render: unknown exception");
        m_current_html.clear();
        if (m_container) m_container->set_document(nullptr);
        m_scroll_y = 0;
        m_scroll_x = 0;
        set_render_error(I18n::get("preview.fail.render"));
    }
}

// V-07: 远程图片下载完成后需要把新图尺寸纳入布局，但用户可能正在阅读/拖选，
// 不能像换文档那样把滚动清零、选区清空。保存当前滚动像素位置与选区端点，
// 复用 load_and_render 重排后再恢复。分块模式会重建块表：恢复滚动后再实例化
// 视口块；选区只在原块仍存活（或全量文档重建后端点仍有效）时恢复。
void ViewWidget::reload_preserving_view()
{
    if (!m_container || m_current_html.empty() || !has_content()) return;
    const std::string html = m_current_html;
    const int savedY = m_scroll_y;
    const int savedX = m_scroll_x;
    pecia::TextSelection::Pos selA, selB;
    const bool hadSel = m_sel.range(selA, selB);
    const int savedSelBlock = m_sel_block;

    load_and_render(html);
    if (!m_container || !has_content()) return;

    m_scroll_y = std::max(0, std::min(savedY, std::max(0, content_height() - h())));
    m_scroll_x = std::max(0, std::min(savedX, std::max(0, content_width() - w())));
    if (m_blocks && m_blocks->active()) {
        ensure_visible_blocks(h());
        const int maxY = std::max(0, content_height() - h());
        if (m_scroll_y > maxY) m_scroll_y = maxY;
    }

    if (hadSel) {
        if (m_blocks && m_blocks->active()) {
            if (savedSelBlock >= 0 && (size_t)savedSelBlock < m_blocks->count()) {
                const pecia::BlockLayout::Block& b =
                    m_blocks->block((size_t)savedSelBlock);
                if (b.doc) {
                    m_sel.build(b.doc.get(), m_container);
                    if (m_sel.restore_range(selA, selB)) m_sel_block = savedSelBlock;
                }
            }
        } else {
            litehtml::document::ptr doc = m_container->document();
            if (doc) {
                m_sel.build(doc.get(), m_container);
                if (m_sel.restore_range(selA, selB)) m_sel_block = -1;
            }
        }
    }
    redraw();
}

bool ViewWidget::render_chunked(const std::string& html)
{
    if (!m_container) return false;
    if (!m_blocks) m_blocks = std::make_unique<pecia::BlockLayout>();

    auto t0 = std::chrono::steady_clock::now();
    if (!m_blocks->split(html))
    {
        mdv_prof_int("chunk(split failed -> full path)", 1);
        m_blocks->clear();
        return false;
    }
    m_blocks->set_width(w());
    mdv_prof_ms("chunk(split)", std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - t0).count());
    mdv_prof_int("chunk(blocks)", (long long)m_blocks->count());
    mdv_prof_int("chunk(total px, estimated)", (long long)m_blocks->total_height());
    mdv_prof_int("chunk(px per Kb x1000)", (long long)(m_blocks->px_per_kb() * 1000.0));

    // 分块模式下没有「当前 document」这个概念：锚点、搜索、选中的定位全部
    // 由 BlockLayout 负责。把容器的 m_doc 清空，避免任何残留的悬垂引用。
    m_container->set_document(nullptr);
    m_scroll_y = 0;
    m_scroll_x = 0;

    auto t1 = std::chrono::steady_clock::now();
    ensure_visible_blocks(h());
    mdv_prof_ms("chunk(first window)", std::chrono::duration<double, std::milli>(
                                          std::chrono::steady_clock::now() - t1).count());
    mdv_prof_int("chunk(measured blocks)", (long long)m_blocks->measured_count());
    mdv_prof_int("chunk(total px, 1st window)", (long long)m_blocks->total_height());
    return true;
}

void ViewWidget::ensure_visible_blocks(int content_h)
{
    if (!m_blocks || !m_blocks->active() || !m_container) return;
    int first = m_blocks->block_at(m_scroll_y);
    int last = m_blocks->block_at(m_scroll_y + content_h);
    if (first < 0 || last < 0) return;
    m_blocks->ensure_window(first - pecia::BlockLayout::kPrefetchBlocks,
                            last + pecia::BlockLayout::kPrefetchBlocks, m_container);
    // 实例化/释放会刷新实测高度 → 总高变化 → 滚动位置可能已经越界。
    int max_y = std::max(0, content_height() - h());
    if (m_scroll_y > max_y) m_scroll_y = max_y;
}

void ViewWidget::draw_chunked(int content_w, int content_h, const litehtml::position& clip)
{
    if (!m_blocks || !m_container) return;

    // 定位 → 实例化 → 重新定位，直到范围稳定。
    //
    // 为什么需要这一轮：块高在实测前是估算值（px/KB 系数），估算与真实
    // 高度可能差 2~3 倍。编辑一个大文档后所有块都退回估算，block_at()
    // 定位到的块，其真实起点可能在视口下方几千像素处 —— 那里什么都没有，
    // 面板就是一片白（实测 5 MB 文档改一个字后空白 14 秒，打点显示目标块
    // 起点比视口低 3713 px，而视口只有 504 px 高）。
    //
    // 实例化一轮会把这些块测出来，系数随之校准、offset 修正，再定位就准了。
    // 三轮足够：每轮都会用实测值修正系数，偏差单调收敛。
    int first = -1, last = -1;
    for (int pass = 0; pass < 3; ++pass)
    {
        const int f = m_blocks->block_at(m_scroll_y);
        const int l = m_blocks->block_at(m_scroll_y + content_h);
        if (f < 0 || l < 0) return;
        if (pass > 0 && f == first && l == last) break;   // 范围稳定了
        first = f;
        last = l;
        const int lo = std::max(0, f - pecia::BlockLayout::kPrefetchBlocks);
        const int hi = std::min((int)m_blocks->count() - 1, l + pecia::BlockLayout::kPrefetchBlocks);
        m_blocks->ensure_window(lo, hi, m_container);
    }
    if (first < 0 || last < 0) return;

    // 先确保窗口（会实例化本屏 + 前后各一块），再逐块绘制。
    const int lo = std::max(0, first - pecia::BlockLayout::kPrefetchBlocks);
    const int hi = std::min((int)m_blocks->count() - 1, last + pecia::BlockLayout::kPrefetchBlocks);
    m_blocks->ensure_window(lo, hi, m_container);

    // 图片的视口裁剪同样按屏幕矩形生效；逐块设置一次即可。
    m_container->set_view_clip(clip);
    for (int i = first; i <= last; ++i)
    {
        const pecia::BlockLayout::Block& b = m_blocks->block((size_t)i);
        if (!b.doc) continue;
        // litehtml 的 draw(hdc, x, y, clip) 把「该块文档的原点」放到屏幕 (x, y)：
        // 每块有自己的坐标原点，所以 y 要减去滚动量再加上块自身的累计偏移。
        float top = (float)(y() - m_scroll_y + m_blocks->offset_of((size_t)i));
        // 每块自己 push 一层裁剪，而不是只靠 draw() 外层那一层。
        // 为什么必须这样（实测，不是保险起见）：litehtml 的绘制路径会把调用方
        // 的裁剪区弹掉一层 —— 只依赖外层 push 时，块内容全部画不出来（面板上
        // 只有空白），而每块自建裁剪就完全正常。按块裁剪同时也切掉了相邻块
        // 之间的越界绘制。
        int btop = (int)top;
        int bh = m_blocks->height_of((size_t)i);
        int cy0 = std::max(y(), btop);
        int cy1 = std::min(y() + content_h, btop + bh);
        fl_push_clip(x(), cy0, content_w, std::max(0, cy1 - cy0));
        b.doc->draw((litehtml::uint_ptr)0, (float)(x() - m_scroll_x), top, &clip);
        fl_pop_clip();
        if (m_container->clip_depth() != 0)
        {
            // set_clip 没配对 del_clip：FLTK 的裁剪栈已经歪了，继续画下去会把
            // 后面所有块都裁进错误区域。这里把多出来的层弹掉再继续。
            for (int guard = 0; guard < 8 && m_container->clip_depth() > 0; ++guard)
                m_container->del_clip();
        }
    }
    m_container->clear_view_clip();
}

bool ViewWidget::scroll_to_anchor(const std::string& id)
{
    if (!m_blocks || !m_blocks->active() || id.empty()) return false;
    // 块级定位：先扫块 HTML 找出 id 落在哪一块（避免为全文实例化 document），
    // 再只实例化那一块并做**块内精确偏移**。
    // 只跳到块首是不够的：一块 12 KB 内容实测约 2600–3100 px（≈3 屏），标题若
    // 在块尾部，块首的视口里根本看不到目标 —— 那等于跳错地方。
    const std::string dq = "id=\"" + id + "\"";
    const std::string sq = "id='" + id + "'";
    const auto tp0 = std::chrono::steady_clock::now();
    for (size_t i = 0; i < m_blocks->count(); ++i)
    {
        const std::string& h = m_blocks->block(i).html;
        if (h.find(dq) == std::string::npos && h.find(sq) == std::string::npos) continue;
        const auto tp1 = std::chrono::steady_clock::now();
        mdv_prof_ms("anchor(scan blocks)", std::chrono::duration<double, std::milli>(tp1 - tp0).count());

        // 实例化这一块：几何会随实测高度刷新，所以偏移必须在 ensure_window
        // 之后取，否则用的是估算值。
        m_blocks->ensure_window((int)i, (int)i, m_container);
        int y = m_blocks->anchor_y(i, id);
        if (y < 0) y = m_blocks->offset_of(i);   // 查不到元素就退回块首
        scroll_to(y);
        const auto tp2 = std::chrono::steady_clock::now();
        mdv_prof_ms("anchor(layout+find)", std::chrono::duration<double, std::milli>(tp2 - tp1).count());
        mdv_prof_ms("anchor(total)", std::chrono::duration<double, std::milli>(tp2 - tp0).count());
        return true;
    }
    return false;
}

void ViewWidget::clear()
{
    cancel_deferred_render();
    reset_selection();
    if (m_blocks) m_blocks->clear();
    m_current_html.clear();
    if (m_container) m_container->set_document(nullptr);
    m_scroll_y = 0;
    m_scroll_x = 0;
    redraw();
}

bool ViewWidget::has_content() const
{
    if (m_blocks && m_blocks->active()) return true;
    return m_container && m_container->document() != nullptr;
}

int ViewWidget::content_height() const
{
    if (m_blocks && m_blocks->active()) return m_blocks->total_height();
    if (!m_container || !m_container->document()) return 0;
    return (int)m_container->document()->height();
}

int ViewWidget::content_width() const
{
    // 分块时每块都按视口宽度排版，没有水平滚动（与 wrap 模式一致）。
    if (m_blocks && m_blocks->active()) return w();
    if (!m_container || !m_container->document()) return 0;
    return (int)m_container->document()->width();
}

void ViewWidget::scroll_to(int y)
{
    int max_y = std::max(0, content_height() - h());
    m_scroll_y = std::max(0, std::min(y, max_y));
    redraw();
}

void ViewWidget::scroll_to_x(int x)
{
    int max_x = std::max(0, content_width() - w());
    m_scroll_x = std::max(0, std::min(x, max_x));
    redraw();
}

void ViewWidget::draw()
{
    // 背景
    fl_color(FL_WHITE);
    fl_rectf(x(), y(), w(), h());

    // V-44: 开始新一帧的可见图集合（draw_image 会把真正落在视口内的图记入）。
    if (m_container) m_container->begin_draw_frame();

    if (has_content())
    {
        const bool chunked = m_blocks && m_blocks->active();

        // 是否需要垂直 / 水平滚动条
        const int sb_w = 10;   // 垂直滚动条宽度
        const int sb_h = 10;   // 水平滚动条高度
        int total_h = content_height();
        int total_w = content_width();
        bool need_v = total_h > h();
        bool need_h = total_w > w();

        // 视图内容区（扣除另一方向滚动条后的可见矩形）
        int content_w = need_v ? w() - sb_w : w();
        int content_h = need_h ? h() - sb_h : h();

        // litehtml 的 draw(hdc, x, y, clip) 把文档原点偏移到屏幕坐标 (x, y)，
        // clip 也是屏幕坐标系下的可见矩形。
        litehtml::position clip;
        clip.x      = litehtml::pixel_t((float)x());
        clip.y      = litehtml::pixel_t((float)y());
        clip.width  = litehtml::pixel_t((float)content_w);
        clip.height = litehtml::pixel_t((float)content_h);

        fl_push_clip(x(), y(), content_w, content_h);
        auto dp0 = std::chrono::steady_clock::now();
        if (chunked)
        {
            // 分块：只画可见块（前后各预取一块已由 draw_chunked 实例化）。
            draw_chunked(content_w, content_h, clip);
            // V-44: 分块模式帧尾回收滚出视口（或所属块已释放）的图片/GIF：
            // 停掉隐藏 GIF 定时器、释放其像素缓冲与解码缓存，内存与视口成正比。
            m_container->prune_images_to_visible();
        }
        else
        {
            auto doc = m_container->document();
            // 把这个可见矩形交给容器：draw_image() 用它做视口裁剪，跳过屏幕外的图。
            // litehtml 自己不做这一步（draw_children 只按 display/visibility 过滤），
            // 没有它整篇文档的图每帧都会被绘制/缩放一遍。
            m_container->set_view_clip(clip);
            doc->draw((litehtml::uint_ptr)0,
                      (float)(x() - m_scroll_x),
                      (float)(y() - m_scroll_y),
                      &clip);
            m_container->clear_view_clip();
        }
        auto dp1 = std::chrono::steady_clock::now();
        mdv_prof_ms("draw(doc->draw)", std::chrono::duration<double, std::milli>(dp1 - dp0).count());

        // 文本选区高亮：必须画在 doc->draw 之后 —— litehtml 的块背景/图片会
        // 覆盖先画的内容；外层 fl_push_clip 仍然生效，超出的部分被裁掉。
        // 分块模式只画「选区所属块」；那块被释放或换掉时直接丢弃选区。
        if (chunked)
        {
            if (m_sel_block >= 0 && (size_t)m_sel_block < m_blocks->count())
            {
                const pecia::BlockLayout::Block& sb = m_blocks->block((size_t)m_sel_block);
                if (sb.doc && sb.doc.get() == m_sel.document())
                    draw_selection(x() - m_scroll_x,
                                   y() - m_scroll_y + m_blocks->offset_of((size_t)m_sel_block),
                                   clip);
                else
                    reset_selection();
            }
        }
        else
        {
            if (m_container->document() && m_container->document().get() == m_sel.document())
                draw_selection(x() - m_scroll_x, y() - m_scroll_y, clip);
        }

        fl_pop_clip();

        // 垂直滚动条
        if (need_v)
        {
            int sb_x = x() + w() - sb_w;
            int vis_h = content_h;   // 扣除水平滚动条后的可视高度
            int thumb_h = pecia::scroll_geom::thumb_length(total_h, vis_h);
            int thumb_y = y() + pecia::scroll_geom::thumb_offset(total_h, vis_h, m_scroll_y, thumb_h);

            fl_color(m_trackColor);
            fl_rectf(sb_x, y(), sb_w, vis_h);
            fl_color(m_thumbColor);
            fl_rectf(sb_x, thumb_y, sb_w, thumb_h);
        }

        // 水平滚动条
        if (need_h)
        {
            int sb_y = y() + h() - sb_h;
            int vis_w = content_w;   // 扣除垂直滚动条后的可视宽度
            int thumb_w = pecia::scroll_geom::thumb_length(total_w, vis_w);
            int thumb_x = x() + pecia::scroll_geom::thumb_offset(total_w, vis_w, m_scroll_x, thumb_w);

            fl_color(m_trackColor);
            fl_rectf(x(), sb_y, vis_w, sb_h);
            fl_color(m_thumbColor);
            fl_rectf(thumb_x, sb_y, thumb_w, sb_h);
        }

        // 右下角两滚动条交汇处的小方块
        if (need_v && need_h)
        {
            fl_color(m_trackColor);
            fl_rectf(x() + w() - sb_w, y() + h() - sb_h, sb_w, sb_h);
        }
    }
    else
    {
        // 空内容：渲染中显示提示，失败时显示原因；否则纯白（无导航界面）
        if (!m_renderError.empty()) {
            // 预览无大小上限，超大文档可能在这一步（litehtml 布局）耗尽内存。
            // 必须给出可读提示 —— 静默空白用户无从判断是"太大"还是"写错了"。
            fl_font(FL_HELVETICA, 15);
            fl_color(fl_rgb_color(190, 60, 60));
            int cx = x() + w() / 2;
            int cy = y() + h() / 2;
            fl_draw(m_renderError.c_str(), cx - (int)fl_width(m_renderError.c_str()) / 2, cy);
        }
        else if (m_rendering) {
            const char* msg = "Rendering...";
            fl_font(FL_HELVETICA, 18);
            fl_color(fl_rgb_color(160, 160, 160));
            int cx = x() + w() / 2;
            int cy = y() + h() / 2;
            fl_draw(msg, cx - (int)fl_width(msg) / 2, cy);
        }
        else {
            // 空文档：给一句提示，别留纯底色。纯底色的面板无法区分"文档是空的"
            // 和"渲染坏了"—— 尤其"仅预览"下编辑区被隐藏时，用户会以为窗口卡死
            // （用户 2026-10-31 报的场景）。空文档正常情况下都会退回分屏，这句
            // 提示配合左侧空编辑区一起看，语义才完整。
            const char* msg = I18n::get("preview.empty");
            if (msg && msg[0]) {
                fl_font(FL_HELVETICA, 15);
                fl_color(fl_rgb_color(160, 160, 160));
                int cx = x() + w() / 2;
                int cy = y() + h() / 2;
                fl_draw(msg, cx - (int)fl_width(msg) / 2, cy);
            }
        }
    }

    // box() 边框：ViewWidget 自绘内容（白底 + litehtml + 滚动条），不走
    // Fl_Widget 的默认 box 绘制，调用方设置的 box(FL_BORDER_BOX) 边框必须
    // 在这里补画，否则「更新说明」等容器会失去 1px 边框（2026-12-15 用户报）。
    // 画在内容之后才能盖住铺满的白底；颜色用主题边框色 g_borderColour，与
    // 其它输入框的 FL_BORDER_BOX 一致。预览区保持默认 FL_FLAT_BOX，不画边框。
    if (box() == FL_BORDER_BOX) {
        fl_color(g_borderColour);
        fl_rect(x(), y(), w(), h());
    }
}

void ViewWidget::resize(int X, int Y, int W, int H)
{
    int old_w = w();
    Fl_Widget::resize(X, Y, W, H);
    if (!m_container) return;

    // 同步容器视口尺寸
    m_container->set_viewport_size(W, H);

    // 自动换行模式：视图宽度变化时让文档按新宽度重新排版，
    // 文字到边界就换行，不会出现水平滚动条。
    // 大文档 re-render 约 50ms，拖动分隔条时连续触发会阻塞 UI 线程。
    // 防抖：延迟 120ms 后重排，拖动期间只做裁剪 + redraw（用旧布局绘制）。
    // 分块模式：宽度变化要重排每一块（每块都按视口宽布局），但只在防抖后做
    // 一次 —— 拖分隔条时每帧重排 3 块就已经是几十毫秒。
    if (m_blocks && m_blocks->active()) {
        if (W != old_w) {
            m_pending_render_width = W;
            if (!m_debounce_active) {
                Fl::add_timeout(0.12, debounce_timer_cb, this);
                m_debounce_active = true;
            }
        }
        m_scroll_x = 0;
    } else if (m_wrap && m_container->document() && W != old_w) {
        m_pending_render_width = W;
        if (!m_debounce_active) {
            Fl::add_timeout(0.12, debounce_timer_cb, this);
            m_debounce_active = true;
        }
        m_scroll_x = 0;   // 重排后水平滚动重置（立即生效，避免越界）
    } else {
        // 固定宽度模式：文档不重排，仅裁剪滚动位置避免越界
        int max_x = std::max(0, content_width() - W);
        if (m_scroll_x > max_x) m_scroll_x = max_x;
    }
    // 同理裁剪垂直滚动位置
    int max_y = std::max(0, content_height() - H);
    if (m_scroll_y > max_y) m_scroll_y = max_y;

    // 只重绘自身（不再整窗 damage：手动布局下每次分隔条拖动会
    // 触发全窗口重绘导致菜单栏闪烁；自身新旧区域由 FLTK 处理）
    redraw();
}

void ViewWidget::debounce_timer_cb(void* data)
{
    auto* self = static_cast<ViewWidget*>(data);
    if (!self) return;
    // 红线 6: FLTK 定时器回调首层兜底。
    try {
        self->m_debounce_active = false;
        self->do_deferred_render();
    } catch (const std::exception& e) {
        opLog("preview debounce timer exception: %s", e.what());
    } catch (...) {
        opLog("preview debounce timer unknown exception");
    }
}

void ViewWidget::do_deferred_render()
{
    // 重排会改变每个字的框，选区索引必须重建 —— 直接丢掉更省事，也和
    // 浏览器"改变窗口宽度后旧选区通常消失"的行为一致。
    reset_selection();
    if (m_pending_render_width < 0 || !m_container)
    {
        m_pending_render_width = -1;
        return;
    }
    if (m_blocks && m_blocks->active())
    {
        // 重排前后总高会变（行数变了），按比例保住阅读位置，否则拖一下分隔条
        // 就会把用户弹回文档顶部。
        int W = m_pending_render_width;
        m_pending_render_width = -1;
        int oldTotal = m_blocks->total_height();
        float ratio = oldTotal > 0 ? (float)m_scroll_y / (float)oldTotal : 0.0f;
        m_blocks->set_width(W);
        ensure_visible_blocks(h());
        if (ratio > 0.0f) m_scroll_y = (int)(ratio * (float)content_height());
        redraw();
        return;
    }
    if (!m_container->document())
    {
        m_pending_render_width = -1;
        return;
    }
    int W = m_pending_render_width;
    m_pending_render_width = -1;
    try {
        m_container->document()->render(litehtml::pixel_t((float)W));
    } catch (const std::bad_alloc &) {
        opLog("preview deferred render: out of memory");
        set_render_error(I18n::get("preview.fail.oom"));
    } catch (...) {
        opLog("preview deferred render: unknown exception");
        set_render_error(I18n::get("preview.fail.render"));
    }
    redraw();
}

void ViewWidget::cancel_deferred_render()
{
    if (m_debounce_active) {
        Fl::remove_timeout(debounce_timer_cb, this);
        m_debounce_active = false;
    }
    m_pending_render_width = -1;
}

bool ViewWidget::dispatch_link_click(int mx, int my)
{
    // draw() 把文档原点画在 (x() - m_scroll_x, y() - m_scroll_y)，所以窗口内
    // 坐标 + 滚动量就是文档坐标。分块模式再减掉块自身偏移。
    int cx = mx - x() + m_scroll_x;
    int cy = my - y() + m_scroll_y;

    litehtml::document::ptr doc;
    if (m_blocks && m_blocks->active())
    {
        int i = m_blocks->block_at(cy);
        if (i < 0) return false;
        const pecia::BlockLayout::Block& blk = m_blocks->block((size_t)i);
        if (!blk.doc) return false;   // 该块不在存活窗口里，没有 DOM 可命中
        doc = blk.doc;
        cy -= blk.offset;
    }
    else
    {
        doc = m_container->document();
    }
    if (!doc) return false;

    // 必须 down + up 成对：litehtml 在 down 里记录命中元素，在 up 时确认
    // "按下与抬起同一元素" 才触发 <a> 的 on_anchor_click。
    litehtml::position::vector redrawBoxes;
    const litehtml::pixel_t px = static_cast<litehtml::pixel_t>(cx);
    const litehtml::pixel_t py = static_cast<litehtml::pixel_t>(cy);
    doc->on_lbutton_down(px, py, px, py, redrawBoxes);
    doc->on_lbutton_up(px, py, px, py, redrawBoxes);
    redraw();
    return true;
}

bool ViewWidget::element_at(int mx, int my, litehtml::element::ptr& out, int* block_out) const
{
    if (!m_container) return false;
    // 与 dispatch_link_click 完全同一套坐标换算：draw() 把文档原点画在
    // (x() - m_scroll_x, y() - m_scroll_y)，分块模式再扣块自身偏移。
    int cx = mx - x() + m_scroll_x;
    int cy = my - y() + m_scroll_y;

    litehtml::document::ptr doc;
    if (m_blocks && m_blocks->active())
    {
        int i = m_blocks->block_at(cy);
        if (i < 0) return false;
        const pecia::BlockLayout::Block& blk = m_blocks->block((size_t)i);
        if (!blk.doc) return false;   // 冷块没有 DOM，命中不了
        doc = blk.doc;
        cy -= blk.offset;
        if (block_out) *block_out = i;
    }
    else
    {
        doc = m_container->document();
    }
    if (!doc || !doc->root_render()) return false;

    out = doc->root_render()->get_element_by_point(
        static_cast<litehtml::pixel_t>(cx), static_cast<litehtml::pixel_t>(cy),
        static_cast<litehtml::pixel_t>(cx), static_cast<litehtml::pixel_t>(cy), nullptr);
    return true;
}

bool ViewWidget::open_image_at(int mx, int my)
{
    if (!m_container || !has_content() || !m_file_open_cb) return false;

    litehtml::element::ptr el;
    if (!element_at(mx, my, el)) return false;

    // 图片套在链接里（[![alt](a.png)](b.md)）时单击已经是链接语义，
    // 双击不再打开图片，否则一次双击会同时开两个东西。
    litehtml::element::ptr img;
    for (; el; el = el->parent())
    {
        const char* href = el->get_attr("href");
        if (href && *href) return false;
        if (!img) {
            const char* src = el->get_attr("src");
            if (src && *src) img = el;
        }
    }
    if (!img) return false;

    const std::string target = m_container->image_open_target(img->get_attr("src"));
    if (target.empty()) return false;
    m_file_open_cb(target);
    return true;
}

void ViewWidget::update_hover(int mx, int my)
{
    // 光标是「窗口级」的，滚动条上、内容之外都必须明确给回箭头，
    // 否则移出链接后手型会一直留到下次经过别处。
    litehtml::element::ptr anchor;
    litehtml::element::ptr image;
    int block = -1;
    if (has_content() && mx >= x() && my >= y() && mx < x() + w() && my < y() + h())
    {
        // 滚动条只有溢出时才存在，未出现滚动条时贴边区域也是正文。
        const int sb = 10;
        const bool on_vbar = (content_height() > h()) && (mx >= x() + w() - sb);
        const bool on_hbar = (content_width() > w()) && (my >= y() + h() - sb);
        if (!on_vbar && !on_hbar)
        {
            litehtml::element::ptr el;
            if (element_at(mx, my, el, &block))
            {
                // 命中元素可能是 <img>/<span>，链接要沿 parent 链往上找。
                // 同时记下最近的 <img src>：双击可直接打开本体图片（手型
                // 光标只是"可点"提示，真正能不能打开在双击时才验存在性）。
                for (; el; el = el->parent())
                {
                    const char* href = el->get_attr("href");
                    if (href && *href) { anchor = el; break; }
                    if (!image) {
                        const char* src = el->get_attr("src");
                        if (src && *src && is_preview_image_name(src)) image = el;
                    }
                }
            }
        }
    }

    const bool hand = anchor != nullptr || image != nullptr;
    if (hand != m_hover_hand)
    {
        m_hover_hand = hand;
        fl_cursor(hand ? FL_CURSOR_HAND : FL_CURSOR_ARROW);
    }

    // :hover 样式（红色）只在「进入/离开链接」时重算一次。litehtml 的
    // document::on_mouse_over() 会把 :hover 加到命中元素及其所有祖先，并做
    // 一次样式重算；若在同一链接内逐词移动时也调用，就等于每挪过一个词做
    // 一次全树样式检查 —— 大文档上这是肉眼可见的卡顿。
    litehtml::element::ptr old = m_hover_anchor.lock();
    if (old.get() == anchor.get()) return;

    if (old)
    {
        if (litehtml::document::ptr doc = old->get_document())
        {
            litehtml::position::vector boxes;
            doc->on_mouse_leave(boxes);
        }
    }
    m_hover_anchor = anchor;
    if (!anchor) { redraw(); return; }

    if (litehtml::document::ptr doc = anchor->get_document())
    {
        int cx = mx - x() + m_scroll_x;
        int cy = my - y() + m_scroll_y;
        if (block >= 0 && m_blocks) cy -= m_blocks->offset_of((size_t)block);
        litehtml::position::vector boxes;
        const litehtml::pixel_t px = static_cast<litehtml::pixel_t>(cx);
        const litehtml::pixel_t py = static_cast<litehtml::pixel_t>(cy);
        doc->on_mouse_over(px, py, px, py, boxes);
    }
    // 变红/还原只动链接自己的文字框；每次跨越链接才一次，整块重绘和滚动一帧
    // 同量级，就不必为几个像素的框做坐标换算。
    redraw();
}

// ==================== 预览文本选区 ====================

// 选区高亮笔刷：1x1 半透明蓝（RGBA）预缩放成 128×128 的均匀色块，按块平铺。
//
// 为什么不用 fl_color + alpha：Fl_Color 没有 alpha，fl_rectf 画出来是不透明的，
// 会把文字整片盖住。Windows GDI 下 FLTK 只有 Fl_RGB_Image(RGBA) 走真正的
// AlphaBlend（Fl_GDI_Graphics_Driver::draw_rgb → alpha_blend_），所以高亮只能
// 用一张 RGBA 图。而且 draw() 只在图片的「逻辑尺寸」上做混合（传 WP/HP 不等于
// w()/h() 时不会缩放，只截取子图），所以必须先 copy() 成目标尺寸的均匀色块。
static Fl_RGB_Image* selection_brush()
{
    static Fl_RGB_Image* brush = nullptr;
    if (!brush)
    {
        static const unsigned char px[4] = { 0x33, 0x99, 0xFF, 0x50 };  // alpha ≈ 31%
        Fl_RGB_Image base(px, 1, 1, 4);
        brush = static_cast<Fl_RGB_Image*>(base.copy(128, 128));
    }
    return brush;
}

void ViewWidget::reset_selection()
{
    m_sel.clear();
    m_sel_block = -1;
    m_sel_dragging = false;
    reset_find_state();
}

void ViewWidget::reset_find_state()
{
    m_findStart = pecia::TextSelection::Pos{};
    m_findEnd = pecia::TextSelection::Pos{};
    m_findNeedle.clear();
    m_findValid = false;
}

void ViewWidget::clear_selection()
{
    reset_selection();
    redraw();
}

// 预览内查找。为什么不做"源文件偏移 → 渲染位置"的映射：md → HTML → 文本
// run 这条链没有反向信息（AGENTS 红线 7 里的"预览 → 文档定位"仍是后续
// 计划），而预览里能搜的本来就只有渲染后的文字。所以直接在这份文字上查，
// 命中区间交给 TextSelection 画高亮 —— 用户看到的就是他找的那一段。
bool ViewWidget::find_text(const std::string& needle, bool caseSensitive,
                           bool wholeWord, bool forward, bool wrap,
                           bool* found, int* index, int* total)
{
    if (found) *found = false;
    if (index) *index = 0;
    if (total) *total = 0;
    if (!m_container || !has_content()) return false;
    // 分块模式没有整篇 document（块按视口实例化/释放），跨块查找属后续
    // 工作：这里明确返回 false，让调用方退回编辑区查找，不做半截实现。
    if (m_blocks && m_blocks->active()) return false;

    litehtml::document::ptr doc = m_container->document();
    if (!doc) return false;
    // 索引与 document 绑定：换文档（重渲染/切标签）后重建并丢掉旧锚点。
    if (!m_sel.valid() || m_sel.document() != doc.get()) {
        m_sel.build(doc.get(), m_container);
        m_sel_block = -1;
        reset_find_state();
    }
    if (!m_sel.valid()) return false;

    // Next 从上次命中的终点继续、Prev 从起点继续；关键词变了就从头/尾来。
    pecia::TextSelection::Pos from;
    if (m_findValid && m_findNeedle == needle)
        from = forward ? m_findEnd : m_findStart;

    pecia::TextSelection::Pos start, end;
    bool wrapped = false;
    if (!m_sel.find(needle, caseSensitive, wholeWord, forward, from, wrap,
                    start, end, index, total, &wrapped))
        return false;
    if (start.run < 0) return true;   // 可搜但未命中（仍算"已处理"）

    m_sel.set_range(start, end);
    m_findStart = start;
    m_findEnd = end;
    m_findNeedle = needle;
    m_findValid = true;
    if (found) *found = true;

    // 命中不在视口里才滚动，并留出三分之一屏的上下文（和浏览器一致：
    // 已经在眼前就不动画面）。
    std::vector<litehtml::position> rects;
    m_sel.rects(rects);
    if (!rects.empty()) {
        const int top = (int)rects.front().y;
        const int bottom = (int)rects.back().y + (int)rects.back().height;
        if (top < m_scroll_y + 8 || bottom > m_scroll_y + h() - 8)
            scroll_to(top - h() / 3);   // scroll_to 内部按内容高度钳制
    }
    redraw();
    return true;
}

bool ViewWidget::copy_selection()
{
    if (!m_sel.has_range() || !m_sel.document_alive()) return false;
    const std::string t = m_sel.text();
    if (t.empty()) return false;
    // clipboard=1：Windows 上就是 Ctrl+C 用的那个剪贴板。
    Fl::copy(t.c_str(), (int)t.size(), 1);
    return true;
}

void ViewWidget::select_all()
{
    if (!m_container || !has_content()) return;

    litehtml::document::ptr doc;
    int block = -1;
    if (m_blocks && m_blocks->active())
    {
        // 分块模式：没有「整篇 document」，全选退化为「视口顶端所在的那一块」。
        // 跨块选区属于后续工作，这里至少让 Ctrl+A 在超大文档里也有可见效果。
        int i = m_blocks->block_at(m_scroll_y);
        if (i < 0) return;
        const pecia::BlockLayout::Block& b = m_blocks->block((size_t)i);
        if (!b.doc) return;
        doc = b.doc;
        block = i;
    }
    else
    {
        doc = m_container->document();
    }
    if (!doc) return;

    m_sel.build(doc.get(), m_container);
    m_sel.select_all();
    m_sel_block = block;
    m_sel_dragging = false;
    redraw();
}

bool ViewWidget::selection_point(int mx, int my, litehtml::pixel_t& doc_x, litehtml::pixel_t& doc_y) const
{
    if (!m_container) return false;
    doc_x = (litehtml::pixel_t)(mx - x() + m_scroll_x);
    int cy = my - y() + m_scroll_y;
    if (m_blocks && m_blocks->active())
    {
        if (m_sel_block < 0 || (size_t)m_sel_block >= m_blocks->count()) return false;
        const pecia::BlockLayout::Block& b = m_blocks->block((size_t)m_sel_block);
        if (!b.doc || b.doc.get() != m_sel.document()) return false;
        cy -= b.offset;
    }
    else if (!m_container->document() || m_container->document().get() != m_sel.document())
    {
        return false;
    }
    doc_y = (litehtml::pixel_t)cy;
    return true;
}

bool ViewWidget::selection_begin_at(int mx, int my)
{
    if (!m_container || !has_content()) return false;

    litehtml::document::ptr doc;
    int block = -1;
    int cy = my - y() + m_scroll_y;
    if (m_blocks && m_blocks->active())
    {
        int i = m_blocks->block_at(cy);
        if (i < 0) return false;
        const pecia::BlockLayout::Block& b = m_blocks->block((size_t)i);
        if (!b.doc) return false;
        doc = b.doc;
        block = i;
        cy -= b.offset;
    }
    else
    {
        doc = m_container->document();
    }
    if (!doc) return false;

    // 索引按 document 缓存：同一篇文档里连点几次不必重建（文字几何只在
    // 换文档/重排时变，那两处都会 reset_selection）。
    if (!m_sel.valid() || m_sel.document() != doc.get())
        m_sel.build(doc.get(), m_container);
    if (!m_sel.valid()) return false;

    const litehtml::pixel_t doc_x = (litehtml::pixel_t)(mx - x() + m_scroll_x);
    const litehtml::pixel_t doc_y = (litehtml::pixel_t)cy;
    pecia::TextSelection::Pos pos;
    if (!m_sel.hit_text(doc_x, doc_y, pos)) return false;   // 没落在文字上 → 保持拖拽滚动

    m_sel.begin(pos);
    m_sel_block = block;
    m_sel_dragging = true;
    return true;
}

bool ViewWidget::selection_extend_at(int mx, int my)
{
    if (!m_sel_dragging) return false;
    litehtml::pixel_t dx = 0, dy = 0;
    if (!selection_point(mx, my, dx, dy)) return false;
    pecia::TextSelection::Pos pos;
    if (!m_sel.hit(dx, dy, pos)) return false;
    m_sel.extend(pos);
    redraw();
    return true;
}

void ViewWidget::draw_selection(int ox, int oy, const litehtml::position& clip)
{
    if (!m_sel.has_range()) return;
    if (!m_sel.document_alive())
    {
        reset_selection();
        return;
    }

    std::vector<litehtml::position> rects;
    m_sel.rects(rects);
    if (rects.empty()) return;

    const int cx0 = (int)clip.x;
    const int cy0 = (int)clip.y;
    const int cx1 = cx0 + (int)clip.width;
    const int cy1 = cy0 + (int)clip.height;
    const int kTile = 128;   // 与 selection_brush() 的尺寸一致

    Fl_RGB_Image* brush = selection_brush();
    for (const litehtml::position& r : rects)
    {
        int x0 = ox + (int)r.x;
        int y0 = oy + (int)r.y;
        int x1 = x0 + (int)r.width;
        int y1 = y0 + (int)r.height;
        if (x0 < cx0) x0 = cx0;
        if (y0 < cy0) y0 = cy0;
        if (x1 > cx1) x1 = cx1;
        if (y1 > cy1) y1 = cy1;
        if (x1 <= x0 || y1 <= y0) continue;

        // 平铺会画到 rect 之外：用局部裁剪把每一行压回自己的框。
        fl_push_clip(x0, y0, x1 - x0, y1 - y0);
        for (int ty = y0; ty < y1; ty += kTile)
            for (int tx = x0; tx < x1; tx += kTile)
                brush->draw(tx, ty);
        fl_pop_clip();
    }
}

int ViewWidget::handle(int event)
{
    switch (event)
    {
    case FL_FOCUS:
    case FL_UNFOCUS:
        // Fl_Widget 默认对 FL_FOCUS 返回 0，于是 take_focus() 失败：点击预览后
        // 焦点仍留在编辑区，Ctrl+C / 全选 / 翻页事件永远送不到这里。
        // 自绘控件必须显式接受焦点（FLTK 内置输入类控件都是这么做的）。
        return 1;

    case FL_ENTER:
        update_hover(Fl::event_x(), Fl::event_y());
        return 1;
    case FL_LEAVE:
    {
        // 光标是窗口级的，离开控件必须还原，否则手型会残留到别的控件上；
        // 同时清掉链接的 :hover，避免变红的字留在画面上。
        if (m_hover_hand) {
            m_hover_hand = false;
            fl_cursor(FL_CURSOR_ARROW);
        }
        if (litehtml::element::ptr old = m_hover_anchor.lock()) {
            m_hover_anchor.reset();
            if (litehtml::document::ptr doc = old->get_document()) {
                litehtml::position::vector boxes;
                doc->on_mouse_leave(boxes);
                redraw();
            }
        }
        return 1;
    }
    case FL_MOVE:
        // 悬停：链接 → 手型光标 + 变红（页边留白仍按原来的拖拽滚动）。
        update_hover(Fl::event_x(), Fl::event_y());
        return 0;   // 不吞事件：提示框等其它处理照常
    case FL_PUSH:
    {
        // 右键不参与拖拽/滚动条逻辑，直接交给 MainWindow 组装的菜单。
        // 坐标用窗口相对值：FLTK 的 popup() 在传了 menu_button 时会自动
        // 叠加窗口偏移，传根坐标就会把菜单弹到屏幕左上方向外。
        if (Fl::event_button() == FL_RIGHT_MOUSE) {
            take_focus();
            if (m_context_cb) m_context_cb(Fl::event_x(), Fl::event_y());
            return 1;
        }
        // 点击预览即获得键盘焦点，PageUp/PageDown/Home/End 才能作用在这里。
        take_focus();
        // 左键点击判定的起点（见 FL_RELEASE / dispatch_link_click）。
        m_click_x = Fl::event_x();
        m_click_y = Fl::event_y();
        m_click_moved = false;
        m_drag_start_x = Fl::event_x();
        m_drag_start_y = Fl::event_y();
        m_drag_start_scroll_x = m_scroll_x;
        m_drag_start_scroll_y = m_scroll_y;

        const int sb_w = 10;
        const int sb_h = 10;
        int mx = Fl::event_x();
        int my = Fl::event_y();
        bool in_vscroll = (mx >= x() + w() - sb_w);
        bool in_hscroll = (my >= y() + h() - sb_h);

        if (in_vscroll && has_content()) {
            int total_h = content_height();
            int vis_h = (content_width() > w()) ? h() - sb_h : h();
            int thumb_h = pecia::scroll_geom::thumb_length(total_h, vis_h);
            int thumb_y = y() + pecia::scroll_geom::thumb_offset(total_h, vis_h, m_scroll_y, thumb_h);
            if (my >= thumb_y && my <= thumb_y + thumb_h) {
                m_dragging_vscroll = true;
                return 1;
            }
        }
        if (in_hscroll && has_content()) {
            int total_w = content_width();
            int vis_w = (content_height() > h()) ? w() - sb_w : w();
            int thumb_w = pecia::scroll_geom::thumb_length(total_w, vis_w);
            int thumb_x = x() + pecia::scroll_geom::thumb_offset(total_w, vis_w, m_scroll_x, thumb_w);
            if (mx >= thumb_x && mx <= thumb_x + thumb_w) {
                m_dragging_hscroll = true;
                return 1;
            }
        }
        // 双击图片 → 打开本体图片（本地文件用系统默认程序，远程图还没落盘
        // 时交给浏览器）。判在拖选之前：双击不该顺手锚定一段文字。
        if (Fl::event_button() == FL_LEFT_MOUSE && Fl::event_clicks() > 0 &&
            open_image_at(mx, my)) {
            return 1;
        }
        // 命中文字 → 开始拖选；没命中（页边留白 / 段落空隙）保持原来的
        // 拖拽滚动（触摸场景要靠它平移内容）。
        if (Fl::event_button() == FL_LEFT_MOUSE && selection_begin_at(mx, my)) {
            redraw();
            return 1;
        }
        // 内容区左键也必须吃掉（返回 1）：Fl_Group::handle 只会把后续
        // FL_DRAG / FL_RELEASE 继续送给"按下时返回 1"的控件。返回 0 的话
        // 拖拽滚动和"单击打开链接"（在 FL_RELEASE 派发）都会收不到事件。
        return 1;
    }
    break;

    case FL_DRAG:
    {
        if (!has_content()) break;

        // 超过 3px 就不是点击了：触摸拖动/滚动条拖动都不能顺带打开链接。
        {
            int dx0 = Fl::event_x() - m_click_x;
            int dy0 = Fl::event_y() - m_click_y;
            if ((dx0 > 3 || dx0 < -3 || dy0 > 3 || dy0 < -3))
                m_click_moved = true;
        }

        // 垂直滚动条拖动
        if (m_dragging_vscroll) {
            int total_h = content_height();
            int sb_h = 10;
            int vis_h = (content_width() > w()) ? h() - sb_h : h();
            int thumb_h = pecia::scroll_geom::thumb_length(total_h, vis_h);
            int dy = Fl::event_y() - m_drag_start_y;
            int target = pecia::scroll_geom::drag_scroll_target(
                m_drag_start_scroll_y, dy, total_h, vis_h, thumb_h);
            scroll_to(target);
            return 1;
        }

        // 水平滚动条拖动
        if (m_dragging_hscroll) {
            int total_w = content_width();
            int sb_w = 10;
            int vis_w = (content_height() > h()) ? w() - sb_w : w();
            int thumb_w = pecia::scroll_geom::thumb_length(total_w, vis_w);
            int dx = Fl::event_x() - m_drag_start_x;
            int target = pecia::scroll_geom::drag_scroll_target(
                m_drag_start_scroll_x, dx, total_w, vis_w, thumb_w);
            scroll_to_x(target);
            return 1;
        }

        // 选字拖动：优先于内容平移（按下时命中了文字才会走到这里）。
        if (m_sel_dragging) {
            selection_extend_at(Fl::event_x(), Fl::event_y());
            return 1;
        }

        // 内容区域触摸拖动
        const int sb_w = 10;
        const int sb_h = 10;
        int mx = Fl::event_x();
        int my = Fl::event_y();
        bool in_vscroll = (mx >= x() + w() - sb_w);
        bool in_hscroll = (my >= y() + h() - sb_h);
        if (in_vscroll || in_hscroll) {
            break;
        }
        int dx = Fl::event_x() - m_drag_start_x;
        int dy = Fl::event_y() - m_drag_start_y;
        scroll_to(m_drag_start_scroll_y - dy);
        scroll_to_x(m_drag_start_scroll_x - dx);
        return 1;
    }

    case FL_RELEASE:
        m_dragging_vscroll = false;
        m_dragging_hscroll = false;
        // 选字拖动结束：拖出了区间就保留（这一步绝不顺带打开链接）；
        // 只是点了一下文字（没形成区间）→ 折叠选区，仍然按"单击链接"处理。
        if (m_sel_dragging) {
            m_sel_dragging = false;
            if (m_sel.has_range()) {
                redraw();
                return 1;
            }
            reset_selection();
        }
        // 左键"单击"（没拖动、没按在滚动条上）→ 让 litehtml 命中测试 <a>。
        // 拖动是滚动内容，松手不应该顺带打开链接（与浏览器行为一致）。
        if (Fl::event_button() == FL_LEFT_MOUSE && !m_click_moved && has_content()) {
            const int sb_w = 10;
            const int sb_h = 10;
            const int mx = Fl::event_x();
            const int my = Fl::event_y();
            if (mx < x() + w() - sb_w && my < y() + h() - sb_h)
                dispatch_link_click(mx, my);
        }
        return 1;

    case FL_KEYBOARD:
    {
        // 选区快捷键：焦点在预览时优先处理，避免与编辑区的 Ctrl+C/A 混淆。
        if (Fl::event_state() & FL_COMMAND) {
            const int key = Fl::event_key();
            if (key == 'c' || key == 'C') {
                if (copy_selection()) return 1;
            } else if (key == 'a' || key == 'A') {
                select_all();
                return 1;
            }
        }
        if (Fl::event_key() == FL_Escape && m_sel.has_range()) {
            clear_selection();
            return 1;
        }

        // 仅预览时没有编辑器可用，键盘翻页必须由预览自己处理。
        if (!has_content()) break;
        const int lineStep = 40;
        const int pageStep = std::max(lineStep, h() - lineStep);
        int target = m_scroll_y;
        bool handled = true;
        switch (Fl::event_key()) {
        case FL_Page_Down: target += pageStep; break;
        case FL_Page_Up:   target -= pageStep; break;
        case FL_Home:      target = 0; break;
        case FL_End:       target = content_height() - h(); break;
        case FL_Up:        target -= lineStep; break;
        case FL_Down:      target += lineStep; break;
        default:
            if (Fl::event_key() == ' ')
                target += (Fl::event_state() & FL_SHIFT) ? -pageStep : pageStep;
            else
                handled = false;
            break;
        }
        if (!handled) break;
        scroll_to(target);
        return 1;
    }

    case FL_MOUSEWHEEL:
    {
        // Ctrl+滚轮 → 缩放，与编辑区同一套字号状态（+1 / -1 一级）
        if (Fl::event_ctrl()) {
            if (m_zoom_cb) m_zoom_cb(Fl::event_dy() < 0 ? +1 : -1);
            return 1;
        }
        // Shift+滚轮 或 触控板水平滚轮（event_dx != 0）→ 水平滚动
        int dx = Fl::event_dx();
        if (Fl::event_shift() || dx != 0) {
            int step = (dx != 0) ? dx * 40 : Fl::event_dy() * 40;
            scroll_to_x(m_scroll_x + step);
        } else {
            scroll_to(m_scroll_y + Fl::event_dy() * 40);
        }
        return 1;
    }

    case FL_DND_ENTER:
    case FL_DND_DRAG:
        return 1;
    case FL_DND_RELEASE:
        return 1;
    case FL_PASTE:
    {
        const char* fname = Fl::event_text();
        if (fname && *fname) {
            if (m_open_cb) m_open_cb(fname);
            return 1;
        }
        break;
    }
    }
    return Fl_Widget::handle(event);
}

// ==================== MainWindow ====================
