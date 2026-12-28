#include "preview_panel.h"
#include "preprocess.h"
#include "core/I18n.h"       // localized render-failure messages
#include "core/PathUtils.h"
#include "core/OpLog.h"
#include <FL/Fl.H>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <exception>

namespace {

int previewScrollRange(ViewWidget *view)
{
    const int range = view->content_height() - view->h();
    return range > 0 ? range : 1;
}

} // namespace

// ----------------------------------------------------------------------------
// 异步渲染：常驻后台线程 + 覆盖式请求。
//   renderAsync() → 记录最新请求（覆盖旧请求），worker 空闲时立即消费
//   worker 循环   → 取最新请求 → md_to_html（ratex 进程/ mmdr FFI 均在线程内）
//   pump()        → 主线程定时器；有结果且版本最新 → applyResult（litehtml 布局）
//   UI 线程永不阻塞（不 join 渲染线程）。
// ----------------------------------------------------------------------------

PreviewPanel::PreviewPanel()
    : m_container(std::make_shared<MyContainer>())
    , m_view(new ViewWidget(0, 0, 100, 100, m_container.get()))
    , m_stop(false)
{
    m_container->set_viewport_size(100, 100);
    // Wire the container's anchor-scroll callback to the preview view so that
    // clicking a TOC entry (scrollToAnchor -> on_anchor_click) actually moves
    // the view. Without this the callback stays null and the jump no-ops.
    m_container->set_scroll_callback([this](int y) {
        if (m_view) m_view->scroll_to(y);
    });
    // 远程图片下载完成/失败 → 去抖合并后重排预览（下载线程回主线程后触发）。
    // V-07: 以前每张图完成或失败都立刻 load_and_render（全量重排 + 滚动清零
    // + 清选区），同一篇文档 10 张图会被拽回顶部 10 次。这里 80ms 去抖把
    // 连续到达的完成事件合并成一次，并交给 reload_preserving_view() 保留滚动
    // 位置与选区。
    m_container->set_remote_done_callback([this]() {
        try {
            if (!m_view) return;
            if (!m_remoteReflowArmed) {
                m_remoteReflowArmed = true;
                Fl::add_timeout(0.08, remoteReflowTimerCb, this);
            }
        } catch (const std::exception &e) {
            opLog("preview remote_done callback exception: %s", e.what());
        } catch (...) {
            opLog("preview remote_done callback unknown exception");
        }
    });
    m_container->set_remote_settled_callback([this]() {
        if (m_remoteSettledCb) m_remoteSettledCb();
    });
    m_worker = std::thread([this]() { workerLoop(); });
}

PreviewPanel::~PreviewPanel()
{
    // 容器被远程下载任务以 shared_ptr 持有，可能比本面板活得更久；下面这些
    // 回调捕获的是本面板/视图的裸 this。回调都在主线程读取成员后触发，
    // 与此处同线程，所以先清空即可阻断 delete m_view 之后的慢网下载回调
    // 打进已释放对象（UAF）。注意 m_container 在成员表里声明在 m_view 之前，
    // 这里必须显式先清回调、再删视图，不能依赖成员析构顺序。
    if (m_container) {
        m_container->set_remote_done_callback({});
        m_container->set_remote_settled_callback({});
        m_container->set_scroll_callback({});
        m_container->set_anchor_callback({});   // 由 ViewWidget 构造时注册
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
        m_cv.notify_all();
    }
    // 必须 join：m_worker 是成员，带 joinable 线程析构会 terminate。
    // 覆盖式请求保证最多只有一份 md_to_html 在途；m_stop 已让 worker 丢弃
    // 排队任务，但已经进入 md_to_html 的那一次没有取消点（Rust FFI 侧不提供
    // 协作中断），强拆只会把 UAF 换成更难查的崩溃。极端大文档下这段等待是
    // 已知代价，保留原行为。
    if (m_worker.joinable()) m_worker.join();
    if (m_pumpArmed) {
        m_pumpArmed = false;
        Fl::remove_timeout(timerCb, this);
    }
    if (m_remoteReflowArmed) {
        m_remoteReflowArmed = false;
        Fl::remove_timeout(remoteReflowTimerCb, this);
    }
    delete m_view;
}

void PreviewPanel::workerLoop()
{
    // 红线 6: 线程入口首层兜底，任何 C++ 异常都不能逃出 std::thread 触发
    // std::terminate。内层逐轮捕获后继续常驻，避免一次异常把 worker 打死。
    try {
        for (;;) {
            try {
                std::string markdown, build_dir, doc_dir, base_font;
                bool force_remote = false;
                int version = 0;
                {
                    std::unique_lock<std::mutex> lock(m_mutex);
                    m_cv.wait(lock, [this]() { return m_stop || m_hasRequest; });
                    if (m_stop) return;
                    markdown = m_requestMd;
                    build_dir = m_requestBuildDir;
                    doc_dir = m_requestDocDir;
                    base_font = m_requestFont;
                    force_remote = m_requestForceRemote;
                    version = m_requestVersion;
                    m_hasRequest = false;              // 只处理最新请求（覆盖式）
                }
                std::vector<PreviewHeading> headings;
                std::string html;
                bool failed = false;
                std::string failMsg;
                auto w0 = std::chrono::steady_clock::now();
                try {
                    html = md_to_html(markdown, build_dir, doc_dir, &headings, base_font);
                } catch (const std::bad_alloc &) {
                    failed = true;
                    failMsg = I18n::get("preview.fail.oom");
                } catch (...) {
                    failed = true;
                    failMsg = I18n::get("preview.fail.render");
                }
                mdv_prof_ms("preprocess(md_to_html)", std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - w0).count());
                // 诊断：PECIA_DUMP_HTML=1 时把产出的 HTML 落盘到 exe 同级
                // preview_dump.html，供离线探针（temp/probe_*.exe）用同一份输入复现
                // 「预处理之后再解析」的成本，从而把 preprocess 与 parse 彻底分开。
                {
                    static const bool dump = [] {
                        const char* v = getenv("PECIA_DUMP_HTML");
                        return v && *v && *v != '0';
                    }();
                    if (dump && !html.empty()) {
                        std::string p = pathutil::exeDir() + "/preview_dump.html";
                        if (FILE* f = fopen(p.c_str(), "wb")) {
                            fwrite(html.data(), 1, html.size(), f);
                            fclose(f);
                        }
                    }
                }
                if (failed) {
                    // 失败结果同样只在仍是最新请求时交付。旧 #19: m_workerBusy
                    // 只在版本匹配时清 —— 旧版本完成时新请求可能正在排队/
                    // 渲染，无条件清忙会让 pump 定时器停续，最新结果永不显示。
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (version == m_nextVersion) {
                        m_pendingHtml.clear();
                        m_pendingHeadings.clear();
                        m_pendingError = failMsg;
                        m_pendingVersion = version;
                        m_workerBusy = false;
                    }
                    continue;
                }

                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (version == m_nextVersion) {    // 仍是最新请求 → 交付结果
                        m_pendingHtml = std::move(html);
                        m_pendingHeadings = std::move(headings);
                        m_pendingError.clear();
                        m_pendingForceRemote = force_remote;
                        m_pendingVersion = version;
                        m_workerBusy = false;          // 只有最新请求完成才清忙
                    }
                }
            } catch (const std::exception &e) {
                opLog("preview worker iteration exception: %s", e.what());
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_hasRequest) m_workerBusy = false;
            } catch (...) {
                opLog("preview worker iteration unknown exception");
                std::lock_guard<std::mutex> lock(m_mutex);
                if (!m_hasRequest) m_workerBusy = false;
            }
        }
    } catch (const std::exception &e) {
        opLog("preview worker thread failed: %s", e.what());
    } catch (...) {
        opLog("preview worker thread unknown exception");
    }
}

void PreviewPanel::clear()
{
    m_view->set_rendering(false);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_nextVersion;                       // 作废所有在途结果
        m_pendingVersion = 0;
        m_pendingHtml.clear();
        m_pendingHeadings.clear();
        m_pendingError.clear();
        m_pendingForceRemote = false;
        m_hasRequest = false;
        m_workerBusy = false;   // 作废的在途结果不会交付；旧 #19 另见 workerLoop
    }
    m_view->clear();
    // 清掉上一份文档可能留下的失败提示，否则换文档后会显示过期的错误。
    m_view->set_render_error("");
}

bool PreviewPanel::hasContent() const { return m_view->has_content(); }

void PreviewPanel::setBaseUrl(const std::string &dir)
{
    m_container->set_base_url(dir.c_str());
}

void PreviewPanel::renderAsync(const std::string &markdown, const std::string &build_dir,
                               const std::string &doc_dir, bool forceRemoteRefresh)
{
    m_view->set_rendering(true);   // 空内容时显示 Rendering...
    // 容器把远程图片直接下载到这个目录（用 URL 原名），于是该目录同时就是
    // 预览的解码来源与浏览器/导出的资源目录 —— 同一张图只存一份。
    // 必须在请求之前设置：容器可能在 worker 渲染完、applyResult 布局时就开始
    // 下载，早设晚设都可能让第一批图又落回旧的缓存位置。
    if (m_container) m_container->set_asset_dir(build_dir);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_nextVersion;
        // A result already delivered to m_pending* but not pumped yet belongs
        // to the previous request. Invalidate it immediately; otherwise the
        // next pump can briefly apply the old document/title after B starts.
        m_pendingVersion = 0;
        m_pendingHtml.clear();
        m_pendingHeadings.clear();
        m_pendingError.clear();
        m_pendingForceRemote = false;
        m_requestMd = markdown;
        m_requestBuildDir = build_dir;
        m_requestDocDir = doc_dir;
        m_requestFont = m_baseFont;           // 本次请求的基准字体（预览跟随编辑器）
        m_requestForceRemote = forceRemoteRefresh;
        m_requestVersion = m_nextVersion;
        m_hasRequest = true;
        m_workerBusy = true;                   // 泵 keep 依据：请求已发或 worker 渲染中
        m_cv.notify_all();
    }
    // 挂起主线程 pump 定时器（每 30ms 检查一次结果）
    if (!m_pumpArmed) {
        m_pumpArmed = true;
        Fl::add_timeout(0.03, timerCb, this);
    }
}

void PreviewPanel::pump()
{
    try {
    std::string html;
    std::vector<PreviewHeading> headings;
    std::string error;
    bool forceRemote = false;
    bool hasResult = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_pendingVersion > 0 && m_pendingVersion == m_nextVersion) {
            html = std::move(m_pendingHtml);
            headings = std::move(m_pendingHeadings);
            error = std::move(m_pendingError);
            forceRemote = m_pendingForceRemote;
            m_pendingHtml.clear();
            m_pendingHeadings.clear();
            m_pendingError.clear();
            m_pendingVersion = 0;
            hasResult = true;
        } else if (m_pendingVersion > 0) {
            // Defensive: never apply a stale generation even if a future
            // producer forgets to clear it when superseding a request.
            m_pendingVersion = 0;
            m_pendingHtml.clear();
            m_pendingHeadings.clear();
            m_pendingError.clear();
        }
    }
    if (!hasResult) return;
    if (!error.empty()) {
        // 转换阶段就失败了（无大小上限下可能是 oom）：面板上给出原因，
        // 而不是停在 "Rendering..."。
        m_view->set_rendering(false);
        m_view->clear();
        m_view->set_render_error(error);
        if (m_headingsCb) m_headingsCb({});
        return;
    }
    applyResult(html, std::move(headings), forceRemote);
    } catch (const std::exception &e) {
        opLog("preview pump exception: %s", e.what());
    } catch (...) {
        opLog("preview pump unknown exception");
    }
}

void PreviewPanel::timerCb(void *data)
{
    auto *self = static_cast<PreviewPanel *>(data);
    if (!self) return;
    try {
        self->pump();
        // 请求未发完、worker 渲染中或在途结果未取完 → 泵继续；全部空闲才停
        bool keep = false;
        {
            std::lock_guard<std::mutex> lock(self->m_mutex);
            keep = self->m_hasRequest || self->m_workerBusy || self->m_pendingVersion > 0;
            if (!keep) self->m_pumpArmed = false;
        }
        if (keep) {
            Fl::add_timeout(0.03, timerCb, self);
        }
    } catch (const std::exception &e) {
        opLog("preview timerCb exception: %s", e.what());
    } catch (...) {
        opLog("preview timerCb unknown exception");
    }
}

void PreviewPanel::remoteReflowTimerCb(void *data)
{
    auto *self = static_cast<PreviewPanel *>(data);
    if (!self) return;
    try {
        self->m_remoteReflowArmed = false;
        if (self->m_view && self->m_view->has_content())
            self->m_view->reload_preserving_view();
    } catch (const std::exception &e) {
        opLog("preview remote reflow exception: %s", e.what());
    } catch (...) {
        opLog("preview remote reflow unknown exception");
    }
}

void PreviewPanel::applyResult(const std::string &html, std::vector<PreviewHeading> headings,
                               bool forceRemoteRefresh)
{
    m_view->set_rendering(false);
    // 自动刷新后保持垂直滚动百分比位置
    float ratio = 0.0f;
    if (m_view->has_content() && m_view->content_height() > 0)
        ratio = (float)m_view->scroll_y() / (float)previewScrollRange(m_view);
    // Manual Refresh only: drop the decoded images (and their owned pixel
    // buffers) before re-laying out. load_and_render() would otherwise keep
    // them because the HTML is unchanged, and the force flag would have no
    // effect. Text widths are cleared for the same reason (same HTML, but a
    // full refresh is the user's explicit request).
    if (forceRemoteRefresh && m_container) {
        m_container->clear_images();
        m_container->clear_text_width_cache();
    }
    if (m_container) m_container->set_force_remote_refresh(forceRemoteRefresh);
    m_view->load_and_render(html);
    if (m_container) m_container->set_force_remote_refresh(false);
    // Failure (e.g. bad_alloc laying out a huge document) leaves no content,
    // so content_height() is 0 and scrolling must be skipped. load_and_render
    // already reports the reason into the panel.
    if (ratio > 0.0f && m_view->content_height() > 0)
        m_view->scroll_to((int)(ratio * previewScrollRange(m_view)));
    m_view->redraw();
    if (m_headingsCb) m_headingsCb(headings);
}

void PreviewPanel::scrollToAnchor(const std::string &id)
{
    // 分块模式（大文档）没有单一 document，锚点只能在块表里找；命中块就跳到
    // 块首。先试这条路径，失败再退回全量路径的元素查找。
    if (m_view->has_content() && !id.empty() && m_view->scroll_to_anchor(id)) {
        m_view->redraw();
        return;
    }
    // on_anchor_click expects a fragment URL starting with '#'. TOC ids are
    // bare ("toc-N"), so prepend the '#' here or the jump would silently no-op.
    if (m_container && m_view->has_content() && !id.empty()) {
        std::string href = "#" + id;
        m_container->on_anchor_click(href.c_str(), nullptr);
    }
}

void PreviewPanel::setFontScale(float scale, float anchorRatio)
{
    // 与编辑区字号统一的缩放比例：编辑区 6..48 相对基准字号可到 0.4..4.0，
    // 这里按同一范围夹紧，保证两边百分比一致。
    if (scale < 0.4f) scale = 0.4f;
    if (scale > 4.0f) scale = 4.0f;
    // 没变化就不重新布局（Ctrl+滚轮在上下限处会反复触发）
    if (scale > m_fontScale - 0.001f && scale < m_fontScale + 0.001f) return;
    m_fontScale = scale;
    // 缩放只作为基准传给 MyContainer：它把值用在 get_default_font_size()
    // （根字号），CSS 里的字号/行高/间距都是相对单位，一次乘出全篇比例。
    if (m_container) m_container->set_font_scale(scale);
    // 重新渲染当前 HTML（保持滚动比例），让布局按新基准重算
    float ratio = anchorRatio >= 0.0f ? anchorRatio
                  : (m_view->content_height() > 0)
                  ? (float)m_view->scroll_y() / (float)previewScrollRange(m_view) : 0.0f;
    if (ratio < 0.0f) ratio = 0.0f;
    if (ratio > 1.0f) ratio = 1.0f;
    if (m_view->has_content()) {
        m_view->load_and_render(m_view->current_html());
        m_view->scroll_to((int)(ratio * previewScrollRange(m_view)));
    }
    m_view->redraw();
}
