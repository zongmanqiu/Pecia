#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <FL/Fl.H>
#include <FL/Fl_Double_Window.H>
#include <FL/Fl_Window.H>
#include <FL/fl_draw.H>
#include <memory>
#include <map>
#include <set>
#include <list>
#include <unordered_map>
#include <string>
#include <utility>
#include <vector>
#include <functional>
#include "litehtml.h"
#include "image_export.h"
#include "text_width_cache.h"
#include "block_layout.h"
#include "selection.h"
#include <FL/Fl_Shared_Image.H>
#include <FL/Fl_SVG_Image.H>
#include <FL/Fl_JPEG_Image.H>
#include <FL/Fl_PNG_Image.H>
#include <FL/Fl_Image.H>

// 预览阶段耗时诊断：仅在 PECIA_PROFILE=1 时把 (阶段名, 毫秒) 追加到
// exe 同级 preview_profile.log。默认完全关闭（一次 getenv + 分支）。
// 存在的理由：大文档打开慢必须能回答「慢在预处理 / 建 DOM / 布局 / 绘制
// 哪一段」，靠外部采样只能看到一个总数（见 temp/预览内存优化方案.md）。
void mdv_prof_ms(const char* tag, double ms);

// 同一条诊断通道（PECIA_PROFILE=1 → exe 同级 preview_profile.log），但记的是
// 整数量：块数、总高 px、实测块数。分块渲染的效果只能靠这几个数判断
// （块切了多少、估算模型收敛到多少 px/KB、有没有实例化整篇）。
void mdv_prof_int(const char* tag, long long value);

// 同上，记一行自由文本（分块窗口的块级快照：字节/估算高度/实测高度/偏移）。
void mdv_prof_str(const char* tag, const std::string& text);

class MyContainer;

struct FontInfo { Fl_Font face; int size; int ascent; int descent; int height; int x_height; int decoration = 0; };

// Result of resolving one CSS font-family value: the FLTK face actually drawn
// with, plus the Windows face name it corresponds to (used for GDI metrics, so
// measurement and drawing agree).
struct ResolvedFont { Fl_Font face; std::string name; };

struct GifAnim {
    unsigned char* pixels; int w, h, ch;
    int frame_count; int* delays; int current_frame = 0;
    Fl_RGB_Image* image = nullptr;
    std::string cache_key; MyContainer* container = nullptr;
};

// 文本测量缓存见 text_width_cache.h —— 抽成独立类型是为了能用纯单测覆盖
// 「键的每个维度（文本 / face / size）都必须参与比较」这条契约。

class MyContainer : public litehtml::document_container,
                   public std::enable_shared_from_this<MyContainer> {
public:
    MyContainer();
    ~MyContainer() override;
    void set_document(const std::shared_ptr<litehtml::document>& doc);
    void clear_images();

    // 视口裁剪矩形（屏幕坐标）。由 ViewWidget::draw() 在每次绘制前设置。
    //
    // 为什么需要：litehtml 的 render_item::draw_children() 只用 is_visible()
    // （display / visibility）过滤，**不看 clip**；clip 只被透传给 set_clip()
    // 做 CSS overflow 裁剪。于是一篇 100 张图的文档，每帧都会把 100 张图
    // 全过一遍 draw_image()，屏幕外的图照样创建按布局框尺寸的缩放副本
    // （760x570x4 ≈ 1.65 MB/张）。这不是假设，是 render_item.cpp:841 的
    // 直读结论。
    //
    // 这里只做「完全不相交就跳过」的快速排除：部分可见的图照常绘制，
    // 所以不影响正确性，只省成本。
    void set_view_clip(const litehtml::position& clip)
    {
        m_view_clip = clip;
        m_has_view_clip = true;
    }
    void clear_view_clip() { m_has_view_clip = false; }

    // 供测试/诊断查询：当前缩放缓存占用的字节数与条目数。
    size_t scaled_cache_bytes() const { return m_scaledBytes; }
    size_t scaled_cache_count() const { return m_scaledImages.size(); }
    size_t image_cache_count() const { return m_images.size(); }
    bool has_image_in_cache(const std::string& key) const { return m_images.count(key) != 0; }
    size_t image_cache_bytes() const { return m_imageBytes; }
    uint64_t image_cache_pixels() const { return m_imagePixels; }
    size_t logged_image_denials() const { return m_loggedImageDenials.size(); }
    size_t logged_image_denial_bytes() const { return m_loggedImageDenialBytes; }
    size_t text_width_cache_size() const { return m_textWidthCache.size(); }
    size_t draw_image_calls() const { return m_draw_image_calls; }
    size_t draw_image_skipped() const { return m_draw_image_skipped; }
    void reset_draw_counters() { m_draw_image_calls = m_draw_image_skipped = 0; }

    // 图片解码预算：单图上限保留，聚合预算覆盖所有已解码的位图/GIF 帧。
    // 聚合预算高于单图上限，保证一张合规大 GIF 仍能显示；超出时按 LRU
    // 淘汰最久未访问的图（含动画），而不是无限累积。
    static constexpr uint64_t kMaxImagePixels = 64ull * 1024ull * 1024ull;
    static constexpr uint64_t kMaxBitmapDecodePixels = 32ull * 1024ull * 1024ull;
    static constexpr size_t kMaxImageFileBytes = 32u * 1024u * 1024u;
    static constexpr uint64_t kMaxAggregateImagePixels = 96ull * 1024ull * 1024ull;
    static constexpr size_t kMaxAggregateImageBytes = 384u * 1024u * 1024u;
    static constexpr int kMinGifDelayMs = 100;
    static constexpr size_t kMaxLoggedImageDenials = 64;
    static constexpr size_t kMaxLoggedImageDenialBytes = 8u * 1024u;

    // 换文档时清空文本测量缓存。生命周期跟文档走：同一份 HTML 反复重排
    // （拖分隔条 / 缩放）时测量结果依然有效，换文件则整批作废。
    void clear_text_width_cache() { m_textWidthCache.clear(); }

    // V-44: 绘制帧可见图追踪。begin_draw_frame 清空上一帧集合，draw_image
    // 把真正落在视口内的图片 key 记入；分块模式在帧尾调用
    // prune_images_to_visible 释放不可见图片/GIF 的像素缓冲并停掉其定时器。
    void begin_draw_frame();
    void prune_images_to_visible();
    // GIF 帧变化后只重绘所属预览视图（不再 Fl::first_window()->redraw()）。
    void set_repaint_callback(std::function<void()> cb) { m_repaint_cb = std::move(cb); }

    std::shared_ptr<litehtml::document> document() const { return m_doc; }
    void set_viewport_size(int w, int h);
    void set_font_scale(float s) { m_font_scale = s; }
    float font_scale() const { return m_font_scale; }

    // 预览基准字体（编辑器当前字体名，来自 View > Font 的字体对话框）。预览的正文/
    // 代码都跟随它：md_to_html 把它写在注入 CSS 的第一个候选，这里再据此解析
    // 兜底 face（CSS 候选全部不可用时使用）。UI 线程调用。
    void set_base_font_name(const std::string& name);

    using scroll_to_cb_t = std::function<void(int)>;
    void set_scroll_callback(scroll_to_cb_t cb) { m_scroll_cb = std::move(cb); }

    // 分块模式下的锚点跳转：那时没有单一 document，无法按元素定位，改由视图
    // 在块表里查 id（见 ViewWidget::scroll_to_anchor）。
    using anchor_cb_t = std::function<void(const std::string&)>;
    void set_anchor_callback(anchor_cb_t cb) { m_anchor_cb = std::move(cb); }

    // 非锚点链接点击回调（http(s) / 本地相对路径）。litehtml 在 <a> 上
    // 「按下+抬起同一元素」时触发 on_anchor_click()；纯 "#锚点" 由容器自己
    // 滚动，其余 URL 一律原样交回上层。预览层不碰 ShellExecute —— 协议白名单
    // 和「相对当前文档目录解析」都在 MainWindow 做，与编辑区 Ctrl+Click 一致。
    using link_cb_t = std::function<void(const std::string&)>;
    void set_link_callback(link_cb_t cb) { m_link_cb = std::move(cb); }

    // 远程图片下载完成回调（主线程触发；用于通知视图重绘）
    using remote_done_cb_t = std::function<void()>;
    void set_remote_done_callback(remote_done_cb_t cb) { m_remote_done_cb = std::move(cb); }

    // 单个远程图片结束（成功或失败）后的通知。用于把「最后一笔下载完成」
    // 交给已有的 scheduleTrimSoon() 做工作集回收；不改变重绘/占位逻辑。
    using remote_settled_cb_t = std::function<void()>;
    void set_remote_settled_callback(remote_settled_cb_t cb) { m_remote_settled_cb = std::move(cb); }

    // litehtml 接口
    litehtml::uint_ptr create_font(const litehtml::font_description&, const litehtml::document*, litehtml::font_metrics*) override;
    void delete_font(litehtml::uint_ptr) override;
    litehtml::pixel_t text_width(const char*, litehtml::uint_ptr) override;
    void draw_text(litehtml::uint_ptr, const char*, litehtml::uint_ptr, litehtml::web_color, const litehtml::position&) override;
    litehtml::pixel_t pt_to_px(float) const override;
    litehtml::pixel_t get_default_font_size() const override;
    const char* get_default_font_name() const override;
    void draw_list_marker(litehtml::uint_ptr, const litehtml::list_marker&) override;
    void load_image(const char*, const char*, bool) override;
    void get_image_size(const char*, const char*, litehtml::size&) override;
    void draw_image(litehtml::uint_ptr, const litehtml::background_layer&, const std::string&, const std::string&) override;
    void draw_solid_fill(litehtml::uint_ptr, const litehtml::background_layer&, const litehtml::web_color&) override;
    void draw_linear_gradient(litehtml::uint_ptr, const litehtml::background_layer&, const litehtml::background_layer::linear_gradient&) override;
    void draw_radial_gradient(litehtml::uint_ptr, const litehtml::background_layer&, const litehtml::background_layer::radial_gradient&) override;
    void draw_conic_gradient(litehtml::uint_ptr, const litehtml::background_layer&, const litehtml::background_layer::conic_gradient&) override;
    void draw_borders(litehtml::uint_ptr, const litehtml::borders&, const litehtml::position&, bool) override;
    void set_caption(const char*) override;
    void set_base_url(const char*) override;
    // 预览产物目录（exe 同级 temp/<文档名>-<PID>/）。远程图片直接下载到这里，
    // 用URL 里的原始文件名与真实扩展名 —— 于是这个目录本身就是一份完整
    // 自包含的网页资源：浏览器直接打开 index.html 即可，导出到别处也只是
    // 把整个文件夹复制过去。不再另设 temp\*.img 缓存（同一张图会存两份，
    // 且哈希名既不可读也打不开）。
    void set_asset_dir(const std::string& dir)
    {
        if (m_asset_dir != dir) m_remoteDirReserved = false;
        m_asset_dir = dir;
    }
    // Export and preview share one URL->asset-name table, including its
    // collision suffixes, under the allocator's own mutex.
    const std::shared_ptr<RemoteImageNameAllocator>& remote_names() const
    { return m_remoteNames; }

    // 双击图片时「打开哪一个文件」：
    //   · 本地图  → 文档目录 + src（已做 %XX 解码）的绝对路径；
    //   · 远程图  → 预览产物目录里按 URL 原名落盘的那份文件（与浏览器/导出
    //     共用同一份，不再下载）；还没下载完/下载失败时返回原 URL，上层用
    //     浏览器打开（与链接点击同一个动作）。
    // 返回空串 = 不是可打开的图片（扩展名不在白名单），或本地文件不存在。
    // 上层据返回值是 http(s) 还是路径决定用浏览器还是系统默认程序。
    std::string image_open_target(const std::string& src);

    // Manual refresh only: ignore the persistent remote-image cache and the
    // per-run asset files, so the next layout downloads fresh bytes. The
    // caller must clear m_images first (PreviewPanel::applyResult does), so
    // replacing the files cannot leave an old decoded image behind.
    void set_force_remote_refresh(bool on) { m_force_remote_refresh = on; }
    void link(const std::shared_ptr<litehtml::document>&, const litehtml::element::ptr&) override;
    void on_anchor_click(const char*, const litehtml::element::ptr&) override;
    void on_mouse_event(const litehtml::element::ptr&, litehtml::mouse_event) override;
    void set_cursor(const char*) override;
    void transform_text(std::string&, litehtml::text_transform) override;
    void import_css(std::string&, const std::string&, std::string&) override;
    void set_clip(const litehtml::position&, const litehtml::border_radiuses&) override;
    void del_clip() override;
    // 当前 FLTK 裁剪栈深度（只统计 litehtml 的 set_clip/del_clip 配对）。
    // 分块绘制时每块都会重启一次 draw，若某一块的 set_clip 没有配对 del_clip，
    // 后续块的全部绘制都会被裁在错误区域里 —— 表现就是「大片空白 + 内容错位」。
    int clip_depth() const { return m_clip_depth; }
    void get_viewport(litehtml::position&) const override;
    litehtml::element::ptr create_element(const char*, const litehtml::string_map&, const std::shared_ptr<litehtml::document>&) override;
    void get_media_features(litehtml::media_features&) const override;
    void get_language(std::string&, std::string&) const override;

    static void gif_timer_cb(void* data);

private:
    struct RemoteDone;                       // 远程图片下载任务（cpp 内定义）
    struct RemoteFail;                       // 远程下载失败任务（cpp 内定义）
    struct RemoteGenerationState;            // 每代图片请求的有效性与 pending
    static void remote_download_done_cb(void* data);  // 主线程回调（成功）
    static void remote_download_fail_cb(void* data);  // 主线程回调（失败 → 占位）
    std::shared_ptr<litehtml::document> m_doc;
    int m_viewport_w = 800, m_viewport_h = 600;
    float m_screen_dpi = 96.0f;
    float m_font_scale = 1.0f;   // 预览字体缩放（Ctrl+滚轮）
    std::string m_base_url;
    std::string m_asset_dir;
    bool m_force_remote_refresh = false;   // one render only (see setter)
    std::shared_ptr<RemoteImageNameAllocator> m_remoteNames =
        std::make_shared<RemoteImageNameAllocator>();
    bool m_remoteDirReserved = false;
    std::map<std::string, Fl_Image*> m_images;
    // 全容器解码图片聚合预算与 LRU（头部 = LRU，尾部 = MRU）。每个 key 的
    // 像素/字节记账与 m_images / m_gifs / m_owned_pixels 同步维护。
    struct ImageMem { size_t bytes; uint64_t pixels; };
    std::unordered_map<std::string, ImageMem> m_imageMem;
    std::list<std::string> m_imageLru;
    std::unordered_map<std::string, std::list<std::string>::iterator> m_imageLruIndex;
    size_t m_imageBytes = 0;
    uint64_t m_imagePixels = 0;
    // 按 路径@WxH 键的缩放缓存。存的是「按布局框尺寸」的副本（1.65 MB/张量级），
    // 是图片内存的大头，所以用真 LRU（按字节淘汰单条）而不是「满 N 条全清」——
    // 后者在图片数超过上限的文档里会退化成每帧重建全部（见方案 6.2.2）。
    std::map<std::string, Fl_Image*> m_scaledImages;
    std::list<std::string> m_scaledLru;                     // 头部 = LRU，尾部 = MRU
    std::unordered_map<std::string, std::list<std::string>::iterator> m_scaledLruIndex;
    size_t m_scaledBytes = 0;
    // 缩放缓存上限。32 MiB ≈ 19 张 1.65 MB 的副本；条目上限防小图无限增长。
    static constexpr size_t kScaledCacheMaxBytes = 32u * 1024u * 1024u;
    static constexpr size_t kScaledCacheMaxCount = 256;

    litehtml::position m_view_clip;
    bool m_has_view_clip = false;
    int m_clip_depth = 0;               // litehtml set_clip/del_clip 的配对数
    // 文本测量缓存。文档级缓存，但有容量上限（V-44：分块大文档跨块累积
    // 几百万唯一词会吃掉几百 MB；TextWidthCache 内部按条目数/估算字节超限
    // 清空重建 —— 宽度重测只影响速度，不影响正确性）。
    pecia::TextWidthCache m_textWidthCache;
    // 绘制计数（只读诊断用，零成本：两个自增）
    size_t m_draw_image_calls = 0;
    size_t m_draw_image_skipped = 0;
    std::map<std::string, GifAnim*> m_gifs;
    // Self-owned image pixel buffers and how they were allocated.
    // pair <ptr, fromStbi>: fromStbi==true means stbi_image_free, false means
    // delete[]. stbi_load/stbi_load_gif return stbi_malloc'd memory while the
    // scaled copies are new unsigned char[] - the two MUST NOT be freed the
    // same way (delete[] on a malloc'd block is undefined behavior).
    struct OwnedPixels {
        unsigned char* ptr = nullptr;
        bool fromStbi = false;
        std::string key;          // 归属的图片缓存 key（分块回收按 key 释放）
    };
    std::vector<OwnedPixels> m_owned_pixels;
    std::set<std::string> m_visibleImageKeys;   // 最近一帧实际绘制到的图片 key
    std::function<void()> m_repaint_cb;         // GIF 帧更新 → 重绘预览视图
    scroll_to_cb_t m_scroll_cb;
    anchor_cb_t m_anchor_cb;             // 分块模式的锚点跳转（见 set_anchor_callback）
    link_cb_t m_link_cb;                 // 非锚点链接（http(s)/本地相对路径）
    remote_done_cb_t m_remote_done_cb;   // 远程图片下载完成（主线程）
    remote_settled_cb_t m_remote_settled_cb;   // 全部远程图结束（成功/失败）
    std::shared_ptr<RemoteGenerationState> m_remoteState;
    // URL -> generation state for downloads currently in flight on the UI
    // thread. Comparing the state (not just the URL) prevents a stale callback
    // from erasing a newer generation's entry after clear_images().
    std::map<std::string, std::shared_ptr<RemoteGenerationState>> m_remoteInFlight;
    mutable std::map<std::string, bool> m_loggedImageDenials;
    mutable size_t m_loggedImageDenialBytes = 0;
    std::map<std::string, ResolvedFont> m_font_map;   // CSS font-family 值 → 解析结果
    std::string m_base_font_name;                     // 预览基准字体名（编辑器字体）
    Fl_Font     m_base_face = -1;                     // 基准字体解析结果（-1=未安装）
    ResolvedFont resolve_family(const std::string&);
    Fl_Image* load_image_file(const std::string&);
    Fl_Image* load_bitmap_file(const std::string&, const std::string& key);   // stb_image 加载位图（本地/缓存）
    Fl_Image* load_gif_file(const std::string& file, const std::string& key);  // GIF 多帧加载（本地/远程缓存），注册动画，返回首帧
    void dispose_gif(const std::map<std::string, GifAnim*>::iterator& it); // cancel timer + free one registered instance
    Fl_Image* load_svg_text(const std::string&, const std::string& key);      // mmdr FFI 渲染 SVG 文本为位图
    void remember_owned_pixels(const std::string& key, unsigned char* ptr, bool fromStbi);
    void touch_image_key(const std::string& key);     // 提到图片 LRU 的 MRU 端
    void forget_image_key(const std::string& key);    // 从聚合预算与 LRU 中摘除
    bool reserve_image_budget(uint64_t pixels, size_t bytes); // 按 LRU 淘汰至预算内
    void register_image_mem(const std::string& key, uint64_t pixels, size_t bytes);
    void release_image_key(std::string key);   // 释放单张图（按值：调用方可能传入 m_imageLru 中的引用）
    // 按 URL 类型分派加载缓存文件（SVG/GIF/位图）。远程"下载完成"与
    // "缓存已存在"两条路径必须共用它，否则会首次显示、之后变占位。
    Fl_Image* load_cached_image(const std::string& cache_file, const std::string& url);
    std::string resolve_image_path(const std::string&, const std::string&) const;

    // 缩放缓存：真 LRU（命中提到 MRU；插入前按字节/条目淘汰最久未用的单条）
    Fl_Image* find_scaled(const std::string& key);
    bool insert_scaled(const std::string& key, Fl_Image* img);  // false = 由调用方显示并释放，不入缓存
    void drop_scaled(const std::string& key);
    void clear_scaled();
};

class ViewWidget : public Fl_Widget {
    MyContainer* m_container;
    // 分块（虚拟化）布局：只有超过 kChunkThreshold 的文档才启用，普通文档仍走
    // 「一个 document」的全量路径 —— 后者已经足够快（166 KB 的 md 只要 175 ms），
    // 而且全量路径下搜索/选中/锚点都是天然可用的。分块是为了让 1 MB 级文档的
    // 内存与视口成正比（实测 594 MB → 38 MB），代价是多块之间的交互要单独处理。
    std::unique_ptr<pecia::BlockLayout> m_blocks;
    int m_scroll_y = 0;
    int m_scroll_x = 0;
    bool m_wrap = true;
    int m_drag_start_x = 0;
    int m_drag_start_y = 0;
    int m_drag_start_scroll_x = 0;
    int m_drag_start_scroll_y = 0;
    // 左键"点击"判定：按下与抬起要落在同一位置附近，才当作链接点击
    // （拖动超过 3px 是触摸滚动/拖选，绝不能顺带打开链接）。
    int m_click_x = 0;
    int m_click_y = 0;
    bool m_click_moved = false;
    // 预览内文本选区（P2：单块内拖选 + 逐行高亮 + 复制渲染文字）。
    // 全量模式选的就是 m_container->document()；分块模式只覆盖「开始拖选的
    // 那一块」（跨块选区要按块拼接文字，属后续工作），m_sel_block 记块下标。
    pecia::TextSelection m_sel;
    int  m_sel_block = -1;        // -1 = 全量文档；>=0 = 分块模式下的块下标
    bool m_sel_dragging = false;  // 左键选字拖动进行中
    // 预览内查找：上次命中的首/尾位置（Next 从尾继续、Prev 从首继续）与当时
    // 的关键词。关键词变了或换了文档就作废，下一次从文首/文末重新开始。
    pecia::TextSelection::Pos m_findStart;
    pecia::TextSelection::Pos m_findEnd;
    std::string m_findNeedle;
    bool m_findValid = false;
    // 悬停在 <a href> 上：手型光标 + 链接变红（:hover 样式）。
    // 只在「进入/离开链接」时让 litehtml 重算一次样式；同一链接内逐词移动
    // 不重算 —— 否则每挪过一个词就是一次全树样式检查，大文档会明显卡顿。
    bool m_hover_hand = false;
    litehtml::element::weak_ptr m_hover_anchor;
    bool m_dragging_vscroll = false;
    bool m_dragging_hscroll = false;
    bool m_rendering = false;             // 后台渲染进行中（空内容时显示 Rendering...）
    // 渲染失败提示（空内容时显示在中间，替代 "Rendering..."）。
    // 预览没有大小上限了，超大文档走到 litehtml 布局阶段可能 oom；
    // 那时必须有一句可读的话，而不是让异常逃出事件循环把整个进程带走。
    std::string m_renderError;
    std::string m_current_html;       // 当前渲染的 HTML 内容（用于导出）
    std::function<void(const std::string&)> m_open_cb;  // 拖放打开路径回调
    // 双击图片回调：本地文件（或远程图的原 URL）原样交回 MainWindow。
    // 与链接同一约定 —— 预览层不判断协议、不调 ShellExecute。
    std::function<void(const std::string&)> m_file_open_cb;
    std::function<void(int)> m_zoom_cb;                 // Ctrl+滚轮缩放回调（+1/-1）
    // 右键菜单回调：参数是窗口内坐标（Fl::event_x/y 语义，FLTK popup 需要）。
    // 菜单内容（视图开关 / Markdown 动作）由 MainWindow 组装，预览本身仍是
    // 只读的 —— 这里只负责把右键交出去。
    std::function<void(int, int)> m_context_cb;
    // Scrollbar colors (theme-driven; defaults match old hardcoded values
    // so the widget still works before setScrollbarColors is called).
    Fl_Color m_trackColor = fl_rgb_color(240, 240, 240);
    Fl_Color m_thumbColor = fl_rgb_color(180, 180, 180);
    // 防抖重排：wrap 模式下宽度变化时不立即 re-render（大文档 ~50ms/次，
    // 拖动分隔条时连续触发会阻塞 UI）。延迟到拖动停止后才重排。
    int m_pending_render_width = -1;   // 待重排宽度，-1 = 无待处理
    bool m_debounce_active = false;    // FLTK 定时器是否已注册
public:
    // 超过这个 HTML 体积就改用分块渲染。256 KB 是本机实测的分界：低于它的
    // 文档全量 parse 只要 ~200 ms、稳态内存不到 100 MB，走全量路径既快又没
    // 有虚拟化带来的边界问题（块间距、锚点、选中都要单独照顾）。
    static constexpr size_t kChunkThreshold = 256 * 1024;

    ViewWidget(int x, int y, int w, int h, MyContainer*);
    ~ViewWidget() override;
    void load_and_render(const std::string& html);
    // V-07: 远程图加载完成后的重排：保留滚动位置与选区（不像 load_and_render
    // 那样把滚动清零、清空选区）。
    void reload_preserving_view();
    void clear();
    bool has_content() const;
    // 是否处于分块模式（大文档）。诊断与测试用。
    bool block_mode() const { return m_blocks && m_blocks->active(); }
    pecia::BlockLayout* block_layout() const { return m_blocks.get(); }
    // 分块模式下按锚点 id 定位并滚动。返回 false 表示没找到（调用方退回全量路径）。
    bool scroll_to_anchor(const std::string& id);
    int content_height() const;
    int content_width() const;
    void scroll_to(int y);
    void scroll_to_x(int x);
    int scroll_y() const { return m_scroll_y; }
    int scroll_x() const { return m_scroll_x; }
    const std::string& current_html() const { return m_current_html; }
    void set_open_callback(std::function<void(const std::string&)> cb) { m_open_cb = std::move(cb); }
    // 双击图片：本地文件用系统默认程序打开；远程图还没落盘时给的是原 URL。
    // 只在「不在 <a> 里的图片」上触发（图片套在链接里时单击就是链接语义）。
    void set_file_open_callback(std::function<void(const std::string&)> cb) {
        m_file_open_cb = std::move(cb);
    }
    void set_rendering(bool r) { m_rendering = r; if (r) m_renderError.clear(); redraw(); }
    // 布局失败（通常是 oom）：显示一行原因，替代 Rendering...。
    void set_render_error(const std::string& msg) { m_renderError = msg; redraw(); }
    // Ctrl+滚轮缩放：step = +1 / -1（放大 / 缩小一级），与编辑区字号
    // 缩放完全同一套状态（MainWindow::setFontSize），不再有独立的预览比例。
    void set_zoom_callback(std::function<void(int)> cb) { m_zoom_cb = std::move(cb); }
    // 右键菜单（仅预览时是恢复菜单栏/状态栏等开关的唯一鼠标入口）
    void set_context_callback(std::function<void(int, int)> cb) { m_context_cb = std::move(cb); }
    void setScrollbarColors(Fl_Color track, Fl_Color thumb) {
        m_trackColor = track;
        m_thumbColor = thumb;
        redraw();
    }
    // 预览选区（只读）：有选区才允许复制；"全选"作用于当前块/整篇。
    bool has_selection() const { return m_sel.has_range() && m_sel.document_alive(); }
    bool copy_selection();   // 有选区 → 写系统剪贴板并返回 true
    void select_all();       // 全量模式 = 整篇；分块模式 = 视口所在块
    void clear_selection();
    // 预览内查找（仅预览时编辑区不可见，查找结果必须出现在预览里）。
    // 在渲染后的文字上查找并就地选中命中区间、滚动到可见位置。
    // 返回 false = 分块模式（没有整篇 document，暂不支持）或无内容，
    // 调用方据此退回编辑区查找。*found 表示本次是否命中，
    // *index/*total 是命中序号（1 基）与总数。
    bool find_text(const std::string& needle, bool caseSensitive, bool wholeWord,
                   bool forward, bool wrap, bool* found, int* index, int* total);
    // 丢弃上次命中的锚点（关键词变了 / 换文档时由 find_text 自己重置）。
    void reset_find_state();
    void draw() override;
    void resize(int X, int Y, int W, int H) override;
    int handle(int event) override;
private:
    // 分块路径：切分 + 首次实例化视口块。返回 false 表示这块 HTML 不适合分块
    // （结构异常 / 覆盖度不足），调用方必须退回全量路径。
    bool render_chunked(const std::string& html);
    // 分块绘制：只画可见块，并在前后各预取 1 块。
    void draw_chunked(int content_w, int content_h, const litehtml::position& clip);
    // 分块模式下把块实例化到「包含当前视口」的窗口。
    void ensure_visible_blocks(int content_h);
    // 把窗口内坐标换算成文档坐标并交给 litehtml 做命中测试（on_lbutton_down +
    // on_lbutton_up）。命中 <a> 时 litehtml 会回调 MyContainer::on_anchor_click，
    // 外链再由容器转交上层。返回 false = 没有可用的 document（未渲染/块未实例化）。
    bool dispatch_link_click(int mx, int my);
    // 悬停命中：按当前 document（分块模式扣块偏移）取指针下的元素，
    // 再沿 parent 链找最近的 <a href>。返回 false = 没有可用文档/未命中。
    bool element_at(int mx, int my, litehtml::element::ptr& out, int* block_out = nullptr) const;
    // 鼠标移动统一入口：更新手型光标 + 链接 :hover 样式（变红）。
    void update_hover(int mx, int my);
    // 双击命中图片 → 交给 m_file_open_cb（打开本体图片/原 URL）。
    // 返回 true = 已处理（调用方不再开始拖选）；图片在 <a href> 里则返回 false。
    bool open_image_at(int mx, int my);
    // ---- 选区内部实现 ----
    // 按下左键：命中文字才锚定并进入拖选，返回 true；否则调用方保持拖拽滚动。
    bool selection_begin_at(int mx, int my);
    // 拖动：扩展到当前指针位置（总是取最近的文本位置）。
    bool selection_extend_at(int mx, int my);
    // 窗口坐标 → 选区所属 document 的坐标（分块模式扣掉块偏移）。
    bool selection_point(int mx, int my, litehtml::pixel_t& doc_x, litehtml::pixel_t& doc_y) const;
    // 高亮：在 doc->draw 之后、外层裁剪之内逐行平铺半透明蓝。
    // ox/oy = 该 document 原点在屏幕上的位置。
    void draw_selection(int ox, int oy, const litehtml::position& clip);
    void reset_selection();   // 只清状态（不 redraw），供绘制/渲染路径调用
    // 防抖重排：resize 时注册 FLTK 定时器，延迟执行 re-render。
    static void debounce_timer_cb(void* data);
    void do_deferred_render();
    void cancel_deferred_render();
};
