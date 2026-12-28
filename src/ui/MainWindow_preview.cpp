// MainWindow_preview.cpp - Markdown preview integration.
// Two-pane layout: editor (m_tabs) | PreviewDivider | PreviewPanel.
// Ratio clamped to 20%-80% (AGENTS.md); auto-refresh is debounced by the
// configured interval (0 = manual only) and follows the active tab.
#include "MainWindow.h"
#include "core/Config.h"
#include "core/EncodingCore.h"
#include "core/I18n.h"
#include "core/OpLog.h"
#include "core/UiBridge.h"
#include "editor/Document.h"
#include "editor/Editor.h"
#include "mdview/mmdr_ffi.h"
#include "mdview/image_export.h"
#include "mdview/preview_panel.h"
#include "ui/Layout.h"   // MENU_H（仅注释引用；按钮栏删除后本文件不再用它）
#include "ui/PreviewMode.h"   // 空文档判据（仅预览的准入条件）
#include "ui/SidePanel.h"     // 左侧面板（layoutPreviewPanes 需要完整类型）
#include "AIChat/AIChatPane.h" // 右区另一种占位（m037）
#include "ui/FindReplace.h"   // 仅预览时把查找交给预览（setPreviewFinder）
#include <FL/Fl.H>
#include <FL/Fl_Menu_Bar.H>
#include <FL/Fl_Menu_Item.H>
#include <FL/Fl_Tabs.H>
#include <FL/fl_draw.H>
#include <FL/fl_utf8.h>
#include <FL/filename.h>   // fl_filename_name / fl_filename_ext
#include <FL/platform.H>
#include <shellapi.h>
#include <shobjidl.h>   // IFileSaveDialog（另存为 HTML 的路径选择）
#include "core/PathUtils.h"   // fromUtf8（本地相对路径解析）
#include <filesystem>
#include <string.h>   // _strnicmp：协议白名单（与编辑区 Ctrl+Click 同一判断）
#include <algorithm>   // std::all_of：PID 目录名数字校验
#include <cerrno>
#include <memory>
#include <utility>

// --------------------------------------------------------------------------
// 预览临时目录管理（exe 同级 temp/<文档名>-<PID>/）：
//   - PID 后缀保证多进程同名文档天然隔离，无需锁
//   - 启动时清理：扫描 temp/*，进程已不存在的残留目录删除（崩溃兜底）
//   - 退出时清理：删除自己进程的预览目录（正常退出）
// --------------------------------------------------------------------------

static std::string previewTempRoot()
{
    wchar_t wbuf[MAX_PATH];
    if (!GetModuleFileNameW(NULL, wbuf, MAX_PATH)) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string dir(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, &dir[0], n, nullptr, nullptr);
    auto pos = dir.find_last_of("/\\");
    if (pos != std::string::npos) dir = dir.substr(0, pos);
    return dir + "\\temp";
}

// UTF-8 -> UTF-16（Win32 宽字符 API 用；路径源字符串均为本进程生成的 UTF-8）
static std::wstring widen(const std::string &utf8)
{
    if (utf8.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &w[0], n);
    while (!w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}

// UTF-16 -> UTF-8（FindFirstFileW 等返回值转回项目统一编码）
static std::string narrow(const wchar_t *w)
{
    if (!w || !*w) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    std::string s(n - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

static void removeDirTree(const std::string &dir)
{
    SHFILEOPSTRUCTW op = {};
    op.wFunc = FO_DELETE;
    std::wstring wdir = widen(dir);
    std::wstring from = wdir + L"\\\0";
    from.push_back(L'\0');   // SHFileOperationW 的 pFrom 必须以双 NUL 结尾
    op.pFrom = from.c_str();
    op.fFlags = FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    SHFileOperationW(&op);
    RemoveDirectoryW(wdir.c_str());
}

void MainWindow::cleanupDeadPreviewDirs(const std::string &rootOverride)
{
    std::string root = rootOverride.empty() ? previewTempRoot() : rootOverride;
    if (root.empty()) return;
    CreateDirectoryW(widen(root).c_str(), NULL);
    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(widen(root + "\\*").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        std::string name = narrow(fd.cFileName);
        if (name == "." || name == ".." || name == "pecia-drafts") continue;
        // 目录名尾部 -PID（非该格式的目录不碰，可能是用户自己的文件）
        auto dash = name.find_last_of('-');
        if (dash == std::string::npos || dash + 1 >= name.size()) continue;
        std::string pidStr = name.substr(dash + 1);
        bool digits = !pidStr.empty() &&
            std::all_of(pidStr.begin(), pidStr.end(), [](char c) { return c >= '0' && c <= '9'; });
        if (!digits) continue;
        DWORD pid = (DWORD)atol(pidStr.c_str());
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (h) { CloseHandle(h); continue; }   // 进程活着（含 PID 复用误判 → 少删，无害）
        removeDirTree(root + "\\" + name);
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
}

void MainWindow::cleanupOwnPreviewDir()
{
    if (!m_previewDir.empty()) removeDirTree(m_previewDir);
}

// 退出时清理 7 天前的临时文件：遍历 exe 同级 temp/ 下的子目录和文件，
// 最后写入时间超过 7 天（预览缓存残留、ops 日志、崩溃 dmp/txt）则删除。
void MainWindow::cleanupOldTempDirs(const std::string &rootOverride)
{
    if (m_cfg && !m_cfg->getCleanupTempOld()) return;
    std::string root = rootOverride.empty()
        ? (m_tempRootOverride.empty() ? previewTempRoot() : m_tempRootOverride)
        : rootOverride;
    if (root.empty()) return;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    ULONGLONG now100ns = ((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime;
    ULONGLONG sevenDays = (ULONGLONG)7 * 24 * 3600 * 10000000ULL;

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(widen(root + "\\*").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        std::string name = narrow(fd.cFileName);
        if (name == "." || name == ".." || name == "pecia-drafts") continue;
        // 按最后写入时间清理（目录内文件变动会更新时间）：
        // 目录（预览缓存残留）整体删除；文件（ops 日志/崩溃 dmp/txt）直接删。
        ULONGLONG ft = ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32)
                     | fd.ftLastWriteTime.dwLowDateTime;
        if (now100ns > ft + sevenDays) {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                removeDirTree(root + "\\" + name);
            else
                DeleteFileW(widen(root + "\\" + name).c_str());
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
}


// 分隔条宽度：布局与滚轮命中带共用同一份（声明在 ui/MainWindow.h）。
// 不能放进匿名 namespace——那会和 extern 声明打架，MSVC 报"不明确的符号"。
int kDividerW = 4;

// MainWindow 成员实现：活动标签全文
std::string MainWindow::activeDocumentText() const
{
    if (m_tabsList.empty()) return {};
    int idx = activeTabIndex();
    if (idx < 0 || idx >= (int)m_tabsList.size()) return {};
    const Tab &t = m_tabsList[idx];
    if (!t.doc || !t.doc->buffer()) return {};
    Fl_Text_Buffer *buffer = t.doc->buffer();
    const int length = buffer->length();
    if (length <= 0) return {};
    const char *text = buffer->text();
    if (!text) return {};
    // text() is NUL-terminated but may also contain embedded NULs when a host
    // operation inserted an explicit-length range. The buffer length is the
    // authoritative content size; constructing from char* would truncate the
    // preview, outline and standalone export at the first NUL.
    std::string s(text, static_cast<size_t>(length));
    free((void *)text);
    return s;
}

// 当前标签有没有"可预览的内容"。
//
// ★ 这段判据的存在理由（不能直接用 text.empty()）：空文档不允许进入"仅预览"。
//   用户 2026-10-31 的场景是"开着仅预览 → 新建文件"——编辑区被 m_tabs->hide()
//   藏掉，预览面板因为内容为空走进 clear()，于是整块内容区是一片纯底色：没有
//   光标、没有标签页、滚轮不动、点什么都没反应，新手只会认为窗口卡死了。
//
// ★ 开销约束：本函数跑在自动刷新的每个 tick 上（refreshPreview 入口），所以
//   长度 0 与超长都走 O(1) 短路，只有"短且可能全空白"的文档才真的取全文。
bool MainWindow::hasPreviewContent() const
{
    if (m_tabsList.empty()) return false;
    int idx = activeTabIndex();
    if (idx < 0 || idx >= (int)m_tabsList.size()) return false;
    const Tab &t = m_tabsList[idx];
    if (!t.doc || !t.doc->buffer()) return false;
    const int len = t.doc->buffer()->length();
    if (len <= 0) return false;                                  // 新建/清空
    if ((size_t)len > preview_mode::kBlankScanCap) return true;   // 不必看内容
    const char *text = t.doc->buffer()->text();
    if (!text) return false;
    const bool blank = preview_mode::isBlank(text, (size_t)len);
    free((void *)text);
    return !blank;
}

namespace {
// Look up a Markdown-menu item: by its original English path first (the menu
// array is built from g_menu), then by the translated path - after a language
// switch applyLanguageToMenu() has rewritten the labels, so the English path
// no longer matches.
Fl_Menu_Item *markdownMenuItem(Fl_Menu_Bar *menu, const char *engPath,
                               const char *i18nKey)
{
    if (!menu) return nullptr;
    std::string p = std::string(I18n::get("menu.markdown")) + "/" +
                    I18n::get(i18nKey);
    Fl_Menu_Item *item = (Fl_Menu_Item *)menu->find_item(engPath);
    if (!item) item = (Fl_Menu_Item *)menu->find_item(p.c_str());
    return item;
}
}  // namespace

// Keep the two Markdown-menu check marks in sync with the state.
//   Split Preview = preview shown beside the editor
//   Preview Only  = preview covers the whole content area
//
// ★ 两者**互斥**，同一时刻最多勾一个（用户 2026-10-31 反馈两个能同时选中）：
//   早先的语义是"有没有预览"和"预览怎么排"两条正交的轴，所以仅预览时两个都
//   会打勾；现在把它们当成三选一里的两个互斥模式 —— 没预览时两个都不勾。
//
// ★ 空文档时"仅预览"必须**置灰**。只做"进入后自动降级"会留下一个更糟的观感：
//   用户在空文档上点它 → setPreviewOnly() 拒绝 → 停在分屏 → 看起来是"点了没
//   反应"。入口直接不可用，才是和"空文档不存在仅预览这个状态"自洽的呈现。
void MainWindow::syncPreviewMenu()
{
    if (!m_menu) return;
    if (Fl_Menu_Item *it = markdownMenuItem(
            m_menu, "Markdown/Preview", "menu.markdown.preview")) {
        if (m_previewActive && !m_previewOnly) it->set(); else it->clear();
    }
    if (Fl_Menu_Item *it = markdownMenuItem(
            m_menu, "Markdown/Preview Only", "menu.markdown.previewonly")) {
        if (m_previewActive && m_previewOnly) it->set(); else it->clear();
        if (hasPreviewContent()) it->activate(); else it->deactivate();
    }
    // 仅预览或当前文档不可编辑：菜单栏「编辑」与右键菜单同一套灰度（只留
    // 复制/全选/查找三项）。分屏预览且文档可编辑时全部可用。
    syncEditMenuReadOnly();
    m_menu->redraw();
}

// The zone divider (m037). It used to be built inside the preview panel's
// lazy block, which left a chat-only right zone with a null divider and the
// layout dereferenced it. One creation site, two callers.
// The editor column's width from its ratio, with the same 20%~80% clamp the
// first bar's callback uses.
int MainWindow::editorColumnWidth(int contentW) const
{
    int editorW = (int)(contentW * m_previewRatio);
    if (editorW < (int)(contentW * 0.20f)) editorW = (int)(contentW * 0.20f);
    if (editorW > (int)(contentW * 0.80f)) editorW = (int)(contentW * 0.80f);
    return editorW;
}

void MainWindow::columnWidths(int contentW, bool noEditor,
                              int *editorW, int *prevW, int *aiW) const
{
    const bool prevOn = m_previewActive && m_preview;
    const bool aiOn   = m_aiChatDocked && m_aiChat;
    const bool editorShown = !noEditor && (prevOn || aiOn);
    // The chat's floor is its own button row, measured in the current
    // language (m040 cut it from four buttons to two, so 320 was already wrong).
    const int aiMin = (m_aiChatDocked && m_aiChat) ? m_aiChat->minRowWidth() : 200;
    const int prevMin = 160;    // a preview this narrow is mostly whitespace
    const int edFloor = (int)(contentW * 0.20f);

    int edW = (!prevOn && !aiOn) ? contentW
            : (editorShown ? editorColumnWidth(contentW) : 0);
    // One bar per visible seam: editor|column, and preview|AI.
    const int bars = (editorShown ? 1 : 0) + (prevOn && aiOn ? 1 : 0);

    // Both columns want their floor and the stack cannot give it: the editor
    // yields first (down to its own 20% floor) - it only gets narrower, while a
    // chat below aiMin loses buttons it cannot re-place.
    if (editorShown && prevOn && aiOn) {
        const int need = aiMin + prevMin + bars * kDividerW;
        if (contentW - edW < need) {
            edW = contentW - need;
            if (edW < edFloor) edW = edFloor;
            if (edW < 1) edW = 1;
        }
    }

    int stackW = contentW - edW - bars * kDividerW;
    if (stackW < 1) stackW = 1;

    int ai = 0, prev = 0;
    if (prevOn && aiOn) {
        ai = (int)(stackW * m_aiRatio);
        if (ai < aiMin) ai = aiMin;
        // The chat floor outranks the preview's comfort: below prevMin the
        // preview still renders (it wraps), a chat under aiMin loses buttons
        // that cannot re-place. prevMin only asks the editor to yield above.
        if (ai > stackW - 1) ai = stackW - 1;
        if (ai < 1) ai = 1;
        prev = stackW - ai;
        if (prev < 1) prev = 1;
    } else if (aiOn) {
        ai = stackW;
    } else {
        prev = stackW;
    }
    if (editorW) *editorW = edW;
    if (prevW)   *prevW = prev;
    if (aiW)     *aiW = ai;
}

void MainWindow::ensureZoneDivider()
{
    if (m_previewDivider) return;
    m_previewDivider = new PreviewDivider(0, 0, kDividerW, 100);
    // 分隔条颜色与编辑区边框统一（状态栏/行号列同色 bgChrome）
    m_previewDivider->setDividerColor(m_theme.colors().background2);
    m_previewDivider->hide();
    add(m_previewDivider);
    m_previewDivider->onDrag = [this](float ratio) {
        // 分隔条按整窗宽度算比例；有侧栏时换算成"内容区（侧栏右侧）"的比例
        const int cl = contentLeft();
        if (cl > 0) {
            const float cw = (float)(w() - cl);
            if (cw > 1.0f) ratio = (ratio * (float)w() - (float)cl) / cw;
        }
        if (ratio < 0.20f) ratio = 0.20f;
        if (ratio > 0.80f) ratio = 0.80f;
        m_previewRatio = ratio;
        layoutTabs();
    };
}

// The bar between the preview column and the AI column. Same widget as the
// first bar, but its ratio is "share of the right stack", so it converts
// through columnWidths() instead of inventing its own math.
void MainWindow::ensureAiDivider()
{
    if (m_aiDivider) return;
    m_aiDivider = new PreviewDivider(0, 0, kDividerW, 100);
    m_aiDivider->setDividerColor(m_theme.colors().background2);
    m_aiDivider->hide();
    add(m_aiDivider);
    m_aiDivider->onDrag = [this](float ratio) {
        const int cl = contentLeft();
        const int cw = w() - cl;
        if (cw < 1) return;
        int edW = 0, prevW = 0, aiW = 0;
        columnWidths(cw, false, &edW, &prevW, &aiW);
        const int stackLeft = cl + edW + kDividerW;
        const int stackW = prevW + kDividerW + aiW;
        if (stackW < 1) return;
        const int pointerX = (int)(ratio * (float)w());
        float r = (float)(pointerX - stackLeft) / (float)stackW;
        if (r < 0.15f) r = 0.15f;
        if (r > 0.85f) r = 0.85f;
        m_aiRatio = r;
        layoutTabs();
    };
}

void MainWindow::togglePreview()
{
    if (m_previewActive) {
        // 当前是"仅预览"：菜单里的"分屏预览"要表达的是"切回分屏"，不是关预览。
        // 两项互斥，所以点另一项 = 切换模式，而不是把预览整个关掉。
        if (m_previewOnly) {
            setPreviewOnly(false);
            return;
        }
        // 关闭：先隐藏并转移焦点（避免 delete 时 FLTK 焦点/鼠标指针悬垂崩溃），
        // 面板延迟到下一事件循环销毁（届时无排队事件引用它）
        m_previewActive = false;
        // 模式一并复位：下次打开回到"分屏预览"，不要记住"仅预览"（否则
        // 用户下次开预览会莫名其妙地满屏，而菜单项又都不勾）
        m_previewOnly = false;
        stopAutoRefreshLoop();
        stopScrollSync();
        // 编辑锁跟着模式走：关预览就恢复可编辑（保留 isReadOnly 半句，
        // 那是文件本身的状态，与这里无关）。
        syncEditLock();
        if (m_preview) {
            if (Fl::focus() == m_preview->view()) {
                Tab *t = activeTab();
                if (t && t->editor) Fl::focus(t->editor);
            }
            m_preview->view()->hide();
        }
        if (m_previewDivider) m_previewDivider->hide();
        layoutTabs();
        if (!m_previewDestroyPending) {
            m_previewDestroyPending = true;
            Fl::add_timeout(0.1, destroyPreviewCb, this);
        }
        syncPreviewMenu();
        return;
    }

    // 开启：首次创建面板
    // 若 0.1s 前的"关闭"销毁仍挂起，必须先取消，否则 destroyPreviewCb 到时
    // 会把刚重新激活的面板删掉，留下悬垂的 m_preview（use-after-free）。
    if (m_previewDestroyPending) {
        Fl::remove_timeout(destroyPreviewCb, this);
        m_previewDestroyPending = false;
    }
    ensureZoneDivider();
    if (!m_preview) {
        m_preview = new PreviewPanel();
        // 远程图全部落盘后复用已有的工作集回收（2s 去抖；大文档由
        // trimSoonCb 内部跳过）。只回收 working set，不改变缓存/文件/布局。
        m_preview->setRemoteSettledCallback([this]() { scheduleTrimSoon(); });
        // 预览滚动条颜色与编辑区统一：轨道 background1，滑块 background2
        m_preview->view()->setScrollbarColors(
            m_theme.colors().background1,
            m_theme.colors().background2);
        // 拖放打开文件
        m_preview->view()->set_open_callback([this](const std::string &path) {
            openFile(path.c_str());
        });
        // 预览里点链接：与编辑区 Ctrl+Click 同一套打开规则（见 openPreviewLink）。
        m_preview->setLinkCallback([this](const std::string &url) {
            openPreviewLink(url);
        });
        // 双击图片：本体文件用系统默认程序打开（见 openPreviewImageTarget）。
        m_preview->view()->set_file_open_callback([this](const std::string &target) {
            openPreviewImageTarget(target);
        });
        // Ctrl+滚轮缩放：与编辑区走同一个字号状态（setFontSize），
        // 预览比例 = 编辑字号/基准字号，不再维护独立的预览比例。
        m_preview->view()->set_zoom_callback([this](int step) {
            setFontSize(fontSize() + step);
        });
        // 右键菜单：与编辑区**完全同一份**（Edit 白名单 + View ▶ + Markdown ▶），
        // 只读=true 只把会改原文的项置灰。见 MainWindow::showContextMenu。
        m_preview->view()->set_context_callback([this](int x, int y) {
            showContextMenu(x, y, /*readOnly=*/true);
        });
        // 打开预览时按当前字号初始化，保证编辑区与预览的比例一致。
        syncPreviewFontScale();
        // 渲染完成 → 重建目录树
        m_preview->setHeadingsCallback([this](const std::vector<PreviewHeading> &hs) {
            rebuildPreviewToc(hs);
        });
        // 加入窗口（Fl_Group 层）
        m_preview->view()->hide();
        add(m_preview->view());

        // 预览顶部按钮栏已删除（2026-10-20 用户反馈：一行按钮太占地，而
        // 三个功能全都有更顺手的入口）。功能去向：
        //   · 刷新  → Ctrl+R（Markdown/Refresh，同时刷新左侧面板当前页）
        //   · 大纲  → Markdown/Outline（打开左侧面板并切到大纲页）
        //   · 面板  → 视图/侧面板 或 Ctrl+B（原本就与工具栏重复）
        // 预览视图因此从内容区顶缘开始，少占一行 MENU_H。
    }

    m_previewActive = true;
    m_preview->view()->show();
    m_previewDivider->show();
    m_previewGate.invalidate();   // 强制首次渲染
    layoutTabs();
    refreshPreview();   // 开启即渲染当前内容（含未保存的编辑）
    startAutoRefreshLoop();
    startScrollSync();

    syncPreviewMenu();
}

void MainWindow::cbTogglePreview(Fl_Widget *w, void *data)
{
    try {
    auto *win = static_cast<MainWindow *>(data ? data : w->window());
    if (win) win->togglePreview();
    } catch (...) {
        opLog("MainWindow::cbTogglePreview: swallowed exception");
    }
}

// Markdown > Preview Only：预览吃满整个内容区（编辑区隐藏）。
// 与"分屏预览"互斥（用户 2026-10-31 定调）：
//   · 没预览        → 直接以"仅预览"打开
//   · 分屏预览中    → 切到仅预览
//   · 已经是仅预览  → 取消勾选 = 关掉预览（与分屏预览那个开关对称）
void MainWindow::togglePreviewOnly()
{
    if (!m_previewActive) {
        setPreviewOnly(true);
        return;
    }
    if (m_previewOnly) {
        // 先把模式退回复位，否则 togglePreview() 会把它当成"切回分屏"而不是关闭
        m_previewOnly = false;
        togglePreview();
        return;
    }
    setPreviewOnly(true);
}

// 把编辑区字号换算成预览字体比例（预览比例 = 字号/基准字号）。
void MainWindow::syncPreviewFontScale(float anchorRatio)
{
    if (!m_preview) return;
    m_preview->setFontScale((float)fontSize() / (float)m_baseFontSize, anchorRatio);
}

// 设定"仅预览"的目标状态（幂等）。菜单要的是翻面，而"打开 .md 文件时 =
// 仅预览"这类配置要的是"设成某个状态"——两者共用这一处实现。
void MainWindow::setPreviewOnly(bool on)
{
    // ★ 空文档不允许"仅预览"（三条规则之二）：想开就直接不开——"打开 .md =
    //   仅预览"遇空文件会落到纯编辑；已在仅预览而文档变空的由
    //   normalizePreviewState() 兜住（它整个关闭预览）。菜单侧还有置灰兜底。
    if (on && !hasPreviewContent()) return;
    if (!m_previewActive) {
        // 没有预览时先开：togglePreview() 会读 m_previewOnly 决定排布
        m_previewOnly = on;
        togglePreview();
        syncEditLock();
        syncPreviewMenu();
        // 第一次进入仅预览也必须转移焦点：编辑区此刻已被隐藏，焦点留在那里
        // 用户会把字打进看不见的文档（下方分支有同样的处理）。
        if (m_previewOnly && m_preview && m_preview->view())
            Fl::focus(m_preview->view());
        return;
    }
    if (m_previewOnly == on) return;
    m_previewOnly = on;
    layoutTabs();
    // 焦点必须跟着走：进入纯预览时编辑区不可见，焦点留在那儿会让用户把字
    // 打进看不见的文档；退出时要把焦点还给编辑器，否则没法继续输入。
    if (m_previewOnly) {
        if (m_preview && m_preview->view()) Fl::focus(m_preview->view());
    } else if (Tab *t = activeTab()) {
        Fl::focus(t->editor);
    }
    syncEditLock();
    syncPreviewMenu();
}

// 把"仅预览"翻译成每份文档的编辑锁。所有既有写入拦截点都已改查
// Document::isEditable()，所以一处置位就能同时覆盖编辑区键盘/IME/粘贴、
// Lua 与管道、AI 插入、查找替换；保存/另存为只看 isReadOnly()，不受影响。
// 多标签场景下逐份同步，退出时整批解锁（新标签在 addTab 里补一次）。
void MainWindow::syncEditLock()
{
    for (auto &t : m_tabsList)
        if (t.doc) t.doc->setEditLocked(m_previewOnly);

    // 查找随编辑能力一起切换：仅预览下编辑区不可见，命中必须在预览里看得见，
    // 所以把查找交给预览处理（在渲染文本上找并高亮）；退出时恢复编辑区查找，
    // 同时清掉预览里的查找选区。
    if (m_findBar) {
        if (m_previewOnly) {
            m_findBar->setPreviewFinder(
                [this](const char *needle, bool cs, bool ww, bool forward,
                       bool wrap, bool *found, int *index, int *total) {
                    return previewFindText(needle, cs, ww, forward, wrap,
                                           found, index, total);
                });
        } else {
            m_findBar->setPreviewFinder(FindReplace::preview_find_cb_t());
            if (m_preview && m_preview->view()) m_preview->view()->clear_selection();
        }
    }
}

// 仅预览的查找：在预览的渲染文本里找（编辑区隐藏，源文本里的偏移用户既看
// 不到也用不上）。分块大文档没有整篇 document，find_text 会返回 false，
// FindReplace 据此退回编辑区查找 —— 不做半截实现。
bool MainWindow::previewFindText(const char *needle, bool caseSensitive,
                                 bool wholeWord, bool forward, bool wrap,
                                 bool *found, int *index, int *total)
{
    if (found) *found = false;
    if (index) *index = 0;
    if (total) *total = 0;
    if (!m_previewOnly || !m_preview || !m_preview->view()) return false;
    if (!needle || !*needle) return false;
    return m_preview->view()->find_text(needle, caseSensitive, wholeWord,
                                        forward, wrap, found, index, total);
}

void MainWindow::cbTogglePreviewOnly(Fl_Widget *w, void *data)
{
    try {
    auto *win = static_cast<MainWindow *>(data ? data : w->window());
    if (win) win->togglePreviewOnly();
    } catch (...) {
        opLog("MainWindow::cbTogglePreviewOnly: swallowed exception");
    }
}

// 关闭预览的延迟销毁：事件队列清空后再删除面板（避免 FLTK 悬垂指针崩溃）
// 预览面板与它的分隔条都是本窗口的子控件：必须先从窗口摘掉再 delete，否则
// FLTK 会连着我们自己释放的那份一起销毁，留下 PreviewPanel（30ms pump 定时器
// + 渲染线程）指向已释放的 view。延迟关闭的 destroyPreviewCb 与 ~MainWindow
// 走同一条路。
void MainWindow::shutdownPreview()
{
    m_previewDestroyPending = false;
    if (m_preview) {
        if (m_preview->view()) remove(m_preview->view());
        delete m_preview;
        m_preview = nullptr;
    }
    // m039: both bars stay - they are column furniture, they hold no timer and
    // no thread, so they cannot outlive their owner the way the panel did;
    // layoutPreviewPanes hides whichever bar has no seam beside it today.
}

void MainWindow::destroyPreviewCb(void *data)
{
    auto *win = static_cast<MainWindow *>(data);
    if (!win) return;
    // Red line 6: timer callback around a teardown path - never let an
    // exception escape into the event loop (fastfail, no dump).
    try {
        win->m_tocLabels.clear();
        win->m_tocLevels.clear();
        win->m_tocIds.clear();
        win->shutdownPreview();
        // 释放 mmdr FFI 的全局字体索引缓存 + 内存精简
        mmdr_fontdb_clear();
        win->scheduleTrimSoon();
    } catch (...) {
        opLog("destroyPreviewCb: swallowed exception");
    }
}

void MainWindow::cbRefreshPreview(Fl_Widget *w, void *data)
{
    try {
    auto *win = static_cast<MainWindow *>(data ? data : w->window());
    if (!win) return;
    // "Refresh" 是预览与左侧面板共用的唯一手动入口（菜单 Markdown > Refresh /
    // Ctrl+R）：面板文件页重扫磁盘，大纲页重新提取标题；预览关闭时
    // refreshPreview() 自己会早退，所以只开面板时快捷键也有效。
    if (win->m_sidePanel && win->m_sidePanelOpen) {
        if (win->m_sidePanel->tab() == SidePanel::Files)
            win->m_sidePanel->rescan();
        else
            win->refreshOutline();
    }
    win->refreshPreview(true);   // 手动刷新：无条件重渲染
    } catch (...) {
        opLog("MainWindow::cbRefreshPreview: swallowed exception");
    }
}

// "当前标签可能换人/换内容"的时机统一做一次预览状态归一化：
//   ① 空文档 + 仅预览 → 退回分屏（否则编辑区被藏、预览空白，用户无处输入
//      也点不动，会以为窗口卡死 —— 2026-10-31 用户报的场景）；
//   ② 菜单"仅预览"的置灰状态跟着"当前文档是否为空"走（空文档时置灰，否则
//      用户点下去 setPreviewOnly() 会拒绝，看起来是"点了没反应"）。
//
// ★ 语义（用户 2026-10-31 定调的三条规则）：发现"仅预览 + 空文档"就**整个
//   关闭预览**，回纯编辑状态——不降级分屏、不清残影。降级分屏那版要额外
//   强刷预览清掉上一个文档的残影，多一套状态；直接关闭则面板整个销毁，
//   什么残留都没有，逻辑只剩这一条检查。
//
// ★ 调用点只有两处入口：addTab()（新建/打开/拖放，新文档出现的必经之路）和
//   refreshPreview()（切标签/手动刷新）。注意不要试图往 newFile/openFile/
//   switchToTab 里塞 —— newFile 单标签替换路径不经过 switchToTab，各写一份
//   迟早漏掉一条；statusUpdateCb 里也调它，兜住"分屏下把内容删空"的输入路径。
void MainWindow::normalizePreviewState()
{
    if (m_previewActive && m_previewOnly && !hasPreviewContent()) {
        // m_previewOnly 先复位：togglePreview() 读它区分"切回分屏"和"关闭"，
        // 这里要的是关闭。关闭分支自己会把焦点还给编辑器并 syncPreviewMenu。
        m_previewOnly = false;
        togglePreview();
    }
    else if (m_previewActive)
        syncPreviewMenu();
}

void MainWindow::setAutoRefresh(int ms)
{
    // 只接受合法档位（防垃圾值写坏配置）
    switch (ms) {
    case 0: case 1000: case 5000: case 10000: case 30000:
        break;
    default:
        return;
    }
    m_autoRefreshMs = ms;
    if (m_cfg) m_cfg->setPreviewAutoRefreshMs(ms);
    // 档位变化：重启循环定时器
    stopAutoRefreshLoop();
    if (m_previewActive) startAutoRefreshLoop();
}

void MainWindow::syncAutoRefreshMenu()
{
    if (!m_menu) return;
    // 路径用翻译后的 label 拼接（1s/5s 等数字档位不译）；
    // 启动时 label 可能尚未翻译（applyLanguageToMenu 在后），英文路径也试
    std::string label_en, label_i18n;
    if (m_autoRefreshMs == 0) {
        label_en = "Off";
        label_i18n = I18n::get("menu.markdown.off");
    } else {
        label_en = label_i18n = std::to_string(m_autoRefreshMs / 1000) + "s";
    }
    std::string en  = std::string("Markdown/Auto Refresh/") + label_en;
    std::string i18 = std::string(I18n::get("menu.markdown")) + "/" + I18n::get("menu.markdown.autorefresh") + "/" + label_i18n;
    Fl_Menu_Item *item = (Fl_Menu_Item *)m_menu->find_item(en.c_str());
    if (!item) item = (Fl_Menu_Item *)m_menu->find_item(i18.c_str());
    if (item) item->setonly();
    m_menu->redraw();
}

void MainWindow::cbSetAutoRefresh(Fl_Widget *w, void *data)
{
    try {
    auto *win = static_cast<MainWindow *>(data ? data : w->window());
    if (!win || !win->m_menu) return;
    // 档位值无法从 user_data 取：copy(g_menu, this) 会把所有有回调菜单项的
    // user_data 覆盖为窗口指针，且 FLTK 菜单回调的 data 是菜单 widget 的
    // user_data（nullptr）而非菜单项 user_data。因此直接从 mvalue()（最后
    // 选中的菜单项）的 label 解析：数字档位（1s/5s/10s/30s）不参与翻译。
    const Fl_Menu_Item *sel = win->m_menu->mvalue();
    if (!sel || !sel->text) return;
    int ms = -1;
    const char *t = sel->text;
    if (strcmp(t, "Off") == 0 ||
        strcmp(t, I18n::get("menu.markdown.off")) == 0) {
        ms = 0;
    } else {
        int n = 0;
        if (sscanf(t, "%ds", &n) == 1 && n > 0) ms = n * 1000;
    }
    if (ms < 0) return;
    win->setAutoRefresh(ms);
    } catch (...) {
        opLog("MainWindow::cbSetAutoRefresh: swallowed exception");
    }
}

// --------------------------------------------------------------------------
// 固定间隔循环刷新：每 m_autoRefreshMs 无条件刷新一次，与是否输入内容、
// 是否正在输入、是否停顿输入完全无关。预览面板隐藏 / 窗口最小化时跳过
// （不可见时刷新无意义，仅省资源）。
// --------------------------------------------------------------------------
void MainWindow::startAutoRefreshLoop()
{
    if (m_autoRefreshArmed || m_autoRefreshMs <= 0) return;
    m_autoRefreshArmed = true;
    Fl::add_timeout(m_autoRefreshMs / 1000.0, autoRefreshLoopCb, this);
}

void MainWindow::stopAutoRefreshLoop()
{
    if (!m_autoRefreshArmed) return;
    m_autoRefreshArmed = false;
    Fl::remove_timeout(autoRefreshLoopCb, this);
}

void MainWindow::autoRefreshLoopCb(void *data)
{
    auto *win = static_cast<MainWindow *>(data);
    if (!win || !win->m_autoRefreshArmed) return;

    // 不可见时跳过本次刷新（仅续期）
    bool minimized = false;
#if defined(_WIN32)
    HWND hwnd = fl_xid(win);
    minimized = hwnd && IsIconic(hwnd);
#endif
    // 仅预览（纯阅读）状态不自动刷新：编辑区不可见，用户既读不到也改不了
    // 源码，定时重渲染纯属白烧 CPU（大文档尤其明显）。这是全局唯一的例外
    // ——分屏预览下仍照常按档位刷新。手动 Ctrl+R 不受影响。
    // Red line 6: timer callback; refreshPreview() renders Markdown (alloc,
    // parse, FFI) and an escaping exception would fastfail the process.
    // Re-arm below runs even on failure so preview stays recoverable.
    try {
        if (win->m_previewActive && !win->m_previewOnly && win->m_preview &&
            win->m_preview->view()->visible() && !minimized) {
            win->refreshPreview();
        }
    } catch (...) {
        opLog("autoRefreshLoopCb: swallowed exception");
    }

    // 固定间隔续期：与输入无关，永远按档位循环
    Fl::repeat_timeout(win->m_autoRefreshMs / 1000.0, autoRefreshLoopCb, win);
}

void MainWindow::refreshPreview(bool force)
{
    if (!m_preview || !m_previewActive) return;
    // ★ 空文档一律退回分屏。当前标签变空的路有四条：新建文件、打开一个空
    //   文件、切到空标签、外部重载。归一化统一收进 normalizePreviewState()
    //   （addTab 也调用它），这里不重复写条件，也不要去 newFile/openFile/
    //   switchToTab 各写一份。必须在 gate 之前：shouldRender() 可能提前
    //   return，状态就没人纠正，用户会停在"编辑区消失 + 预览空白"的死局里。
    normalizePreviewState();
    // normalize 可能整个关闭了预览（仅预览 + 空文档），不能再往下渲染。
    if (!m_preview || !m_previewActive) return;
    // 内容变化判据：O(1) 的 (文档, 版本号)。切标签页 → 指针不同 → 必渲染；
    // 同一文档内编辑 → contentRev 变 → 必渲染；都没变 → 跳过，
    // 省掉一次全量取文 + 解析 + litehtml 布局。手动刷新走 force。
    // 旧实现留着一份全文 m_lastRenderedMd 做逐字节比较，每次 tick 要付
    // 三次全量分配+拷贝；这里曾因此对 >4 MB 的文档直接跳过预览（静默空白）。
    // 现在任何能打开的文档都走真实渲染，慢是用户自己的选择。
    // force 由 shouldRender() 自行消费（内部置 m_force），无需先 invalidate。
    Tab *t = activeTab();
    const Document *doc = (t && t->doc) ? t->doc : nullptr;
    const unsigned long long rev = doc ? doc->contentRev() : 0;
    if (!m_previewGate.shouldRender(doc, rev, force))
        return;
    std::string md = activeDocumentText();
    // 设置文档基础目录（解析相对图片路径；未命名标签则为空）
    std::string base;
    {
        if (t && t->doc && t->doc->filePath() && t->doc->filePath()[0]) {
            base = t->doc->filePath();
            auto pos = base.find_last_of("/\\");
            if (pos != std::string::npos) base = base.substr(0, pos + 1);
        }
        m_preview->setBaseUrl(base);
    }
    if (md.empty()) {
        m_preview->clear();
        return;
    }
    // build_dir：exe 同级 temp/<文档名>-<PID>/（多进程同名文档天然隔离；
    // 公式/meimaid/本地图片拷贝/HTML 的统一输出）
    std::string buildDir = m_tempRootOverride;
    if (buildDir.empty()) {
        // pathutil::exeDir() uses length-sized conversion and does not
        // truncate installation paths longer than MAX_PATH.
        buildDir = pathutil::exeDir();
        if (!buildDir.empty()) buildDir += "\\temp";
    }
    if (!buildDir.empty()) {
        // 文档名（未命名用 untitled），作为预览子目录前缀
        std::string docName = "untitled";
        if (t && t->doc && t->doc->filePath() && t->doc->filePath()[0]) {
            std::string fp = t->doc->filePath();
            auto slash = fp.find_last_of("/\\");
            if (slash != std::string::npos) fp = fp.substr(slash + 1);
            auto dot = fp.find_last_of('.');
            if (dot != std::string::npos) fp = fp.substr(0, dot);
            if (!fp.empty()) docName = fp;
        }
        buildDir += "\\" + docName + "-" + std::to_string(GetCurrentProcessId());
    }
    m_previewDir = buildDir;
    // 创建目录层级：temp/ 与 temp/<文档名>-<PID>/（CreateDirectory 只建最末层）
    if (!buildDir.empty()) {
        std::string tempRoot = buildDir.substr(0, buildDir.find_last_of("/\\"));
        CreateDirectoryW(widen(tempRoot).c_str(), NULL);
        CreateDirectoryW(widen(buildDir).c_str(), NULL);
    }
    // 异步渲染：md_to_html 在后台线程（ratex/ mmdr 不阻塞 UI）
    // 注意：不再清图片缓存——公式/mermaid PNG 按内容哈希命名，内容变了
    // 文件名自然变，未变的图片命中容器缓存（load_image_file 的 m_images），
    // 避免每次刷新全量重新解码。
    // 预览跟随编辑器字体：把 editor_font 交给预览（写入注入 CSS 首位候选 +
    // 容器兜底 face）。每次渲染前同步，View > Font 切换后由 cbSelectFont 触发刷新。
    {
        char previewFont[64] = {0};
        if (m_cfg) m_cfg->getEditorFont(previewFont, sizeof(previewFont));
        m_preview->setBaseFont(previewFont);
    }
    // force 只在手动刷新（Ctrl+R / Refresh）时为 true：绕过远程图缓存并
    // 重新下载；定时刷新和打开文件仍复用缓存。
    m_preview->renderAsync(md, buildDir, base, force);
}

void MainWindow::scrollPreview(int dy)
{
    if (m_preview && m_preview->hasContent())
        m_preview->view()->scroll_to(m_preview->view()->scroll_y() + dy);
}

// --------------------------------------------------------------------------
// 滚动同步：编辑区滚动 → 预览按比例滚动（150ms 轮询编辑滚动条位置）
// 开关：Markdown > Scroll Sync（默认关，Config 持久化）
// --------------------------------------------------------------------------
void MainWindow::cbToggleScrollSync(Fl_Widget *w, void *data)
{
    try {
    auto *win = static_cast<MainWindow *>(data ? data : w->window());
    if (!win) return;
    win->m_scrollSyncEnabled = !win->m_scrollSyncEnabled;
    if (win->m_cfg) win->m_cfg->setPreviewScrollSync(win->m_scrollSyncEnabled);
    if (win->m_scrollSyncEnabled) {
        win->startScrollSync();
    } else {
        win->stopScrollSync();
    }
    if (Fl_Menu_Item *item = win->menuItemByKey("menu.markdown.scrollsync")) {
        if (win->m_scrollSyncEnabled) item->set();
        else item->clear();
    }
    if (win->m_menu) win->m_menu->redraw();
    } catch (...) {
        opLog("MainWindow::cbToggleScrollSync: swallowed exception");
    }
}

void MainWindow::startScrollSync()
{
    if (!m_scrollSyncEnabled || m_scrollSyncArmed) return;
    m_scrollSyncArmed = true;
    m_lastEditorScroll = -1;
    Fl::add_timeout(0.15, scrollSyncCb, this);
}

void MainWindow::stopScrollSync()
{
    if (!m_scrollSyncArmed) return;
    m_scrollSyncArmed = false;
    Fl::remove_timeout(scrollSyncCb, this);
}

void MainWindow::scrollSyncCb(void *data)
{
    auto *win = static_cast<MainWindow *>(data);
    if (!win || !win->m_scrollSyncArmed) return;

    // Red line 6: timer callback - swallow exceptions (no fastfail).
    try {
        // 编辑区滚动比例
        Tab *tab = win->activeTab();
        if (tab && tab->editor) {
            float ratio = tab->editor->verticalScrollRatio();
            int key = (int)(ratio * 10000.0f);
            if (key != win->m_lastEditorScroll) {
                win->m_lastEditorScroll = key;
                if (win->m_preview && win->m_preview->hasContent()) {
                    const int target = (int)(ratio * (float)win->m_preview->scrollRange());
                    win->m_preview->view()->scroll_to(target);
                }
            }
        }
    } catch (...) {
        opLog("scrollSyncCb: swallowed exception");
    }
    if (win->m_scrollSyncArmed) {
        Fl::add_timeout(0.15, scrollSyncCb, win);
    }
}

// ---------------------------------------------------------------------------
// 自包含页面输出 —— "导出 HTML" 与 "在浏览器中打开" 的【唯一】实现。
//
// 为什么必须只有一份：这两条功能以前各写一套（一个重新渲染并落盘、一个
// 读回 index.html 做局部改写），结果就是两边对"本地图要不要拷、远程图要不要
// 下载、文件叫什么"的判断逐渐分叉 —— 用户看到的正是"导出正常，但直接打开
// 那个 index.html 不行"。凡是要落到磁盘上给人看的 HTML，都必须走这里。
//
// outDir 已存在且可写；本函数在其中产出：
//   index.html        —— 页面本体
//   <原文件名>        —— 文档里的本地相对图片（保持原名与相对结构）
//   <URL 原文件名>    —— 远程图片，命中预览缓存或当场下载
//   formulas/ mermaid/—— 公式与图表位图
// 返回 false 表示连 index.html 都没写成；*remoteRemaining > 0 表示页面里仍有
// 远程地址（离线打开会缺图），调用方应如实告知用户而不是假装成功。
static void reportStandaloneWriteError(const std::string& path)
{
    std::string msg = I18n::get("error.save_failed");
    const auto replaceFirst = [&](const std::string& value) {
        const size_t pos = msg.find("%s");
        if (pos == std::string::npos) return;
        msg.replace(pos, 2, value);
    };
    replaceFirst(path);
    replaceFirst(I18n::strerrorLocalized(errno));
    if (UiBridge *bridge = uiBridge())
        bridge->message(I18n::get("error.title"), msg.c_str(), I18n::get("dlg.ok"));
}

static std::string editorFontName(const Config *cfg);

struct StandaloneExportDone {
    MainWindow *window;
    std::shared_ptr<std::atomic<bool>> alive;
    std::string html;
    std::string outDir;
    std::function<void(bool, int)> done;
    bool cancelled = false;
};

bool MainWindow::exportHtmlToDirectory(const std::string &outDir,
                                       std::function<void(bool, int)> done)
{
    const auto failEarly = [&](bool report) {
        if (report) reportStandaloneWriteError(outDir + "\\index.html");
        if (done) done(false, 0);
        return false;
    };
    if (m_exportCancel || outDir.empty()) return failEarly(false);
    Tab *tab = activeTab();
    if (!tab || !tab->doc || !tab->doc->buffer()) return failEarly(false);
    const std::string md = activeDocumentText();
    if (md.empty()) return failEarly(false);

    std::string html;
    bool assetError = false;
    try {
        html = md_to_html(md, outDir, tab->doc->filePath(), nullptr,
                          editorFontName(m_cfg), true, &assetError, false);
    } catch (...) {
        errno = EIO;
        html.clear();
    }
    if (html.empty() || assetError) {
        if (html.empty()) errno = EIO;
        return failEarly(true);
    }

    m_exportCancel = std::make_shared<std::atomic<bool>>(false);
    auto alive = m_alive;
    const auto liveRemoteNames = m_preview ? m_preview->remoteNameAllocator() : nullptr;
    const auto remoteNames = liveRemoteNames ? liveRemoteNames->fork() : nullptr;
    localize_remote_images_async(
        std::move(html), outDir, default_remote_fetch(), m_exportCancel,
        [this, alive, outDir, done = std::move(done)](
            std::string localized, bool cancelled) mutable {
            auto *task = new StandaloneExportDone{
                alive->load() ? this : nullptr, alive, std::move(localized),
                outDir, std::move(done), cancelled};
            Fl::awake(finishStandaloneExportCb, task);
        },
        remoteNames);
    return true;
}

void MainWindow::finishStandaloneExportCb(void *data)
{
    auto *task = static_cast<StandaloneExportDone *>(data);
    if (!task) return;
    const std::unique_ptr<StandaloneExportDone> owner(task);
    // Red line 6: Fl::awake callback - never let an exception escape.
    bool notified = false;
    try {
        if (!task->alive->load() || !task->window) {
            if (task->done) { notified = true; task->done(false, 0); }
            return;
        }
        MainWindow *self = task->window;
        self->m_exportCancel.reset();
        bool ok = false;
        int remaining = 0;
        if (!task->cancelled) {
            sanitizeBrowserHtml(task->html);
            remaining = count_remote_image_srcs(task->html);
            ok = writeHtmlFileAtomic(task->html, task->outDir + "\\index.html");
            if (!ok) reportStandaloneWriteError(task->outDir + "\\index.html");
        }
        if (task->done) { notified = true; task->done(ok, remaining); }
    } catch (...) {
        opLog("finishStandaloneExportCb: swallowed exception");
        if (!notified) {
            try { if (task->done) task->done(false, 0); }
            catch (...) { opLog("finishStandaloneExportCb: done callback failed"); }
        }
    }
}

// 基准【字体名】（如 "Consolas"），不是字号。md_to_html 的 base_font 形参只
// 被写进 CSS font-family 的首位候选，不参与 font-size。原先这里传的是
// "%dpx" 字号串，于是导出页里出现 font-family: '15px' 这种无效声明 ——
// 浏览器忽略它，而字号其实也没跟上（body 字号由 CSS 固定），等于两个目的
// 都没达成。预览侧的字号缩放走 MyContainer::m_font_scale，与本参数无关。
static std::string editorFontName(const Config* cfg)
{
    char fb[64] = {0};
    if (cfg) cfg->getEditorFont(fb, sizeof(fb));
    return fb;
}

// 预览里点击链接。与编辑区 Ctrl+Click 完全同一套打开规则：
//   · http/https → 系统默认浏览器（协议白名单，其余协议一律不处理）
//   · 相对路径   → 相对"当前文档目录"解析，存在就在 Pecia 里打开（同拖放）
//   · "#锚点"    → mdview 自己滚动，不会走到这里
void MainWindow::openPreviewLink(const std::string &url)
{
    if (url.empty() || url[0] == '#') return;

    auto startsWithNoCase = [](const std::string &s, const char *p, size_t n) {
        return s.size() >= n && _strnicmp(s.c_str(), p, n) == 0;
    };
    if (startsWithNoCase(url, "http://", 7) ||
        startsWithNoCase(url, "https://", 8)) {
        std::wstring w = widen(url);
        if (!w.empty())
            ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    // 其它带协议的（mailto: / file: / javascript: …）不处理：编辑区 Ctrl+Click
    // 也只放行 http/https，两处行为必须一致。
    if (url.find("://") != std::string::npos) return;

    Tab *tab = activeTab();
    if (!tab || !tab->doc) return;
    std::string base = tab->doc->filePath();
    if (base.empty()) return;   // 未保存的新文档没有基准目录
    auto slash = base.find_last_of("/\\");
    if (slash == std::string::npos) return;
    base.resize(slash + 1);     // 含尾部路径分隔符

    // "other.md#sec" 依然是打开 other.md；只看文件部分。
    std::string rel = url;
    auto hash = rel.find('#');
    if (hash != std::string::npos) rel.resize(hash);
    if (rel.empty()) return;

    std::filesystem::path p = pathutil::fromUtf8(rel);
    if (p.is_relative()) p = pathutil::fromUtf8(base) / p;
    p = p.lexically_normal();
    std::error_code ec;
    if (!std::filesystem::exists(p, ec) || ec) return;
    std::string utf8 = p.u8string();
    openFile(utf8.c_str());
}

void MainWindow::openPreviewImageTarget(const std::string &target)
{
    if (target.empty()) return;

    const bool remote = _strnicmp(target.c_str(), "http://", 7) == 0 ||
                        _strnicmp(target.c_str(), "https://", 8) == 0;
    std::wstring w = widen(target);
    if (w.empty()) return;
    if (remote) {
        // 远程图还没落盘（下载中/失败）：与链接点击同一个动作，交给浏览器。
        ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    }
    // 本地文件（原生图或已落盘的远程图）：用系统默认程序打开本体，不经编辑器。
    std::error_code ec;
    if (!std::filesystem::exists(pathutil::fromUtf8(target), ec) || ec) return;
    ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void MainWindow::openPreviewInBrowser()
{
    if (m_exportCancel || !m_preview || !m_previewActive || !m_preview->hasContent()) return;

    std::string outDir = m_previewDir;
    if (outDir.empty()) {
        outDir = m_tempRootOverride.empty() ? previewTempRoot() : m_tempRootOverride;
        if (outDir.empty()) return;
        outDir += "\\preview";
        CreateDirectoryW(widen(outDir).c_str(), NULL);
    }

    exportHtmlToDirectory(outDir, [outDir](bool ok, int remoteLeft) {
        if (!ok) return;
        const std::string path = outDir + "\\index.html";
        ShellExecuteW(NULL, L"open", widen(path).c_str(), NULL, NULL, SW_SHOWNORMAL);
        if (remoteLeft > 0) {
            char msg[512];
            // The translation is DATA (%s), never the format string: a
            // stray '%' in a customized language file must not be varargs UB.
            std::snprintf(msg, sizeof(msg), "%s\n\n%d",
                          I18n::get("export.partial"), remoteLeft);
            if (UiBridge *b = uiBridge())
                b->message("Pecia", msg, I18n::get("dlg.ok"));
        }
    });
}

void MainWindow::cbOpenPreviewInBrowser(Fl_Widget *w, void *data)
{
    try {
    auto *win = static_cast<MainWindow *>(data ? data : w->window());
    if (win) win->openPreviewInBrowser();
    } catch (...) {
        opLog("MainWindow::cbOpenPreviewInBrowser: swallowed exception");
    }
}

// 另存为 HTML：与"在浏览器打开"共用同一条渲染链路，区别只在落点。
//
// 为什么是"选文件夹、导出一个文件夹"而不是"选一个 .html"：
//   自包含的 markdown 导出必然产生一串旁证文件（图片、KaTeX 公式 SVG、
//   Mermaid 图）。让用户只挑一个 .html，浏览器打开后照样看不到图 —— 页
//   面的相对引用在孤立文件里全部断链。用户真正要的是"一个能整份发给别
//   人的东西"，那它就必须是文件夹：选个位置，落一个以文档命名的子目录，
//   index.html 与所有资源都在里面。
// 因此这里重新走一遍 md_to_html（而不是拷预览目录的 index.html：那份
// 引用是相对预览目录的，搬走就断），输出目录直接就是用户选的位置。
void MainWindow::exportHtmlToFile()
{
    if (m_exportCancel) return;
    Tab *tab = activeTab();
    if (!tab || !tab->doc || !tab->doc->buffer()) return;

    std::string srcPath = tab->doc->filePath();

    // 输出子目录名 = 文档名去扩展名；未保存的新文档用 pecia。
    std::string folderName = "pecia";
    if (srcPath[0]) {
        const char *name = fl_filename_name(srcPath.c_str());
        const char *dot = fl_filename_ext(name);
        size_t stem = dot && dot[0] ? (size_t)(dot - name) : strlen(name);
        if (stem > 0) folderName.assign(name, stem);
    }
    // 文件系统不允许这些字符出现在目录名里（源文件名合法时一般不会命中，
    // 但文档名可能来自网络下载/临时文件，仍要兜住）。
    for (char &c : folderName)
        if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|') c = '_';
    while (!folderName.empty() && (folderName.back() == ' ' || folderName.back() == '.'))
        folderName.pop_back();
    if (folderName.empty()) folderName = "pecia";

    // 起始目录：源文档所在目录优先，否则当前工作目录。
    std::string startDir = ".";
    if (srcPath[0]) {
        const char *slash = strrchr(srcPath.c_str(), '\\');
        if (slash) startDir.assign(srcPath.c_str(), slash - srcPath.c_str());
    }
    WCHAR startDirW[FL_PATH_MAX];
    MultiByteToWideChar(CP_UTF8, 0, startDir.c_str(), -1, startDirW, FL_PATH_MAX);
    WCHAR folderNameW[FL_PATH_MAX];
    MultiByteToWideChar(CP_UTF8, 0, folderName.c_str(), -1, folderNameW, FL_PATH_MAX);

    // 文件夹选择器：让用户选"放在哪"，子目录名由我们定。
    IFileOpenDialog *pfd = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_IFileOpenDialog, (void**)&pfd);
    if (FAILED(hr) || !pfd) return;

    FILEOPENDIALOGOPTIONS opts = 0;
    pfd->GetOptions(&opts);
    pfd->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    pfd->SetTitle(widen(I18n::get("export.folder.title")).c_str());
    pfd->SetFileName(folderNameW);

    IShellItem *psiFolder = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(startDirW, nullptr, IID_IShellItem,
                                              (void**)&psiFolder)) && psiFolder) {
        pfd->SetFolder(psiFolder);
        psiFolder->Release();
    }

    hr = pfd->Show(nullptr);
    if (FAILED(hr)) { pfd->Release(); return; }

    IShellItem *psiResult = nullptr;
    hr = pfd->GetResult(&psiResult);
    if (FAILED(hr) || !psiResult) { pfd->Release(); return; }

    PWSTR pszPath = nullptr;
    std::string chosen;
    if (SUCCEEDED(psiResult->GetDisplayName(SIGDN_FILESYSPATH, &pszPath)) && pszPath) {
        const int pathChars = lstrlenW(pszPath);
        char *raw = nullptr;
        int rawLen = 0;
        if (pathChars > 0 &&
            wideToUtf8(pszPath, pathChars, &raw, &rawLen) && raw) {
            chosen.assign(raw, rawLen > 0 && raw[rawLen - 1] == '\0'
                                   ? static_cast<size_t>(rawLen - 1)
                                   : static_cast<size_t>(rawLen));
        }
        delete[] raw;
        CoTaskMemFree(pszPath);
    }
    psiResult->Release();
    pfd->Release();

    if (!chosen.empty()) {
        std::string outDir = chosen;
        if (!outDir.empty() && outDir.back() != '\\' && outDir.back() != '/') outDir += '\\';
        outDir += folderName;
        CreateDirectoryW(widen(outDir).c_str(), NULL);
        const std::string indexPath = outDir + "\\index.html";
        exportHtmlToDirectory(outDir, [indexPath](bool done, int remoteTotal) {
            if (!done) return;
            // 统一窗口：导出结果走 UiBridge 的主题化消息框，原生 MessageBox
            // 不跟主题、和产品其余对话框割裂。部分远程图未下载时用同一
            // 窗口报数（export.partial + 剩余数量）。
            if (UiBridge *b = uiBridge()) {
                if (remoteTotal > 0) {
                    char msg[1024];
                    std::snprintf(msg, sizeof(msg), "%s\n\n%d",
                                  I18n::get("export.partial"), remoteTotal);
                    b->message("Pecia", msg, I18n::get("dlg.ok"));
                } else {
                    b->message("Pecia", indexPath.c_str(), I18n::get("dlg.ok"));
                }
            }
        });
    }
}

void MainWindow::cbExportHtml(Fl_Widget *w, void *data)
{
    try {
    auto *win = static_cast<MainWindow *>(data ? data : w->window());
    if (win) win->exportHtmlToFile();
    } catch (...) {
        opLog("MainWindow::cbExportHtml: swallowed exception");
    }
}

// 在 layoutTabs() 末尾调用：按预览模式排布两栏（编辑区 | 分隔条 | 预览）。
// 非预览模式时保持原行为。预览列 = 预览内容（顶部按钮栏已删除）
// 左侧视图面板（若开启）占用内容区最左的一条，编辑器与预览整体右移。
//
// contentH 与 tabsH 的区别是关键：contentH = 内容区全高（到状态栏上缘），
// tabsH = 再扣掉 find/go-to 栏后的可视高度。侧栏与分隔条用 contentH——
// 它们不属于编辑器列，不该被查找栏挤短；否则栏位呼出时面板下方会露出
// 窗口默认灰底（用户 2026-10-20 反馈的"左侧一块深色"）。
void MainWindow::layoutPreviewPanes(int contentTop, int contentH, int tabsH)
{
    const int sideW = sidePanelWidth();
    if (m_sidePanel) {
        if (sideW > 0) {
            m_sidePanel->resize(0, contentTop, sideW, contentH);
            m_sidePanel->setColors(m_theme.colors(),
                                   m_cfg ? m_cfg->getUiFontSize() : 16);
            m_sidePanel->relayout();
            m_sidePanel->show();
        } else {
            m_sidePanel->hide();
        }
    }
    // 侧栏分隔条：与预览分隔条同宽同色，悬停同为 FL_CURSOR_WE。
    // 面板因窄窗口被 sidePanelWidth() 判定为 0 时，分隔条一并隐藏。
    if (m_sideDivider) {
        if (sideW > 0) {
            m_sideDivider->resize(sideW, contentTop, kSideDividerW, contentH);
            m_sideDivider->show();
        } else {
            m_sideDivider->hide();
        }
    }
    const int contentX = contentLeft();
    int contentW = w() - contentX;
    if (contentW < 1) contentW = 1;

    // Two independent columns (m039): 编辑 | 预览 | AI 对话. Each flag drives
    // only its own column; a column that is off simply takes no width, so one
    // column open lays out exactly like the old two-pane window.
    const bool prevOn = m_previewActive && m_preview;
    const bool aiOn   = m_aiChatDocked && m_aiChat;

    if (!prevOn && !aiOn) {
        m_tabs->show();
        m_tabs->resize(contentX, contentTop, contentW, tabsH);
        if (m_previewDivider) m_previewDivider->hide();
        if (m_aiDivider) m_aiDivider->hide();
        if (m_preview) m_preview->view()->hide();
        if (m_aiChat) m_aiChat->hide();
        return;
    }

    // 纯预览：编辑区（含标签页）与第一条分隔条隐藏。AI 列照旧独立存在，
    // 所以这里只是把"编辑区那一份"让给预览，不是把对话踢掉。
    const bool noEditor = (m_previewOnly && prevOn);
    int editorW = 0, prevW = 0, aiW = 0;
    columnWidths(contentW, noEditor, &editorW, &prevW, &aiW);

    if (noEditor) {
        m_tabs->hide();
        m_previewDivider->hide();
    } else {
        m_tabs->show();
        m_tabs->resize(contentX, contentTop, editorW, tabsH);
        m_previewDivider->resize(contentX + editorW, contentTop, kDividerW, tabsH);
        m_previewDivider->show();
        m_previewDivider->redraw();
    }

    const int stackLeft = contentX + editorW + (noEditor ? 0 : kDividerW);
    if (prevOn) {
        m_preview->view()->resize(stackLeft, contentTop, prevW, tabsH);
        m_preview->view()->show();
    } else if (m_preview) {
        // 只有对话列开着时，面板可能从来没建过——不能对它解引用。
        m_preview->view()->hide();
    }

    if (aiOn) {
        // The AI column is outermost. The second bar exists only when the
        // preview sits beside it; with the preview off, the first bar already
        // is its bar.
        if (prevOn) {
            m_aiDivider->resize(stackLeft + prevW, contentTop, kDividerW, tabsH);
            m_aiDivider->show();
            m_aiChat->resize(stackLeft + prevW + kDividerW, contentTop, aiW, tabsH);
        } else {
            m_aiDivider->hide();
            // no preview: stackLeft already includes the editor seam when
            // the editor is visible, and aiW==stackW. Do not add another
            // kDividerW here or the chat overflows the content rectangle.
            m_aiChat->resize(stackLeft, contentTop, aiW, tabsH);
        }
        m_aiChat->show();
    } else {
        if (m_aiDivider) m_aiDivider->hide();
        if (m_aiChat) m_aiChat->hide();
    }
}

// 菜单：目录... → 打开左侧面板并切到大纲页；再点一次收起面板。
// 不再单独弹一个目录窗口：侧栏大纲与预览共用同一批锚点，两个入口只会
// 增加一套需要同步的 UI；没开侧栏时这里直接把它打开。
// 开关语义：面板已开且正处大纲 Tab 时，本次点击改为收起（与「侧面板」
// 开关一致）；面板开着但在文件树 Tab 时仍先切到大纲，不收起。
void MainWindow::cbShowOutlineInPanel(Fl_Widget * /*w*/, void *data)
{
    try {
    auto *win = static_cast<MainWindow *>(data);
    if (win) win->showOutlineInSidePanel();
    } catch (...) {
        opLog("MainWindow::cbShowOutlineInPanel: swallowed exception");
    }
}

void MainWindow::showOutlineInSidePanel()
{
    if (m_sidePanelOpen && m_sidePanel &&
        m_sidePanel->tab() == SidePanel::Outline) {
        toggleSidePanel();          // 已在大纲页：再点一次 = 收起
        return;
    }
    if (!m_sidePanelOpen) toggleSidePanel();
    if (!m_sidePanel) return;
    m_sidePanel->setTab(SidePanel::Outline);
    refreshOutline();   // 当前文档文本 → 标题（预览开/关都可用）
}

// 重建目录数据（渲染完成回调，主线程）：标题正文与层级分别存入 m_tocLabels /
// m_tocLevels，锚点 id 存 m_tocIds（侧栏大纲直接消费同一批数据）。
void MainWindow::rebuildPreviewToc(const std::vector<PreviewHeading> &headings)
{
    m_tocLabels.clear();
    m_tocLevels.clear();
    m_tocIds.clear();
    m_tocLabels.reserve(headings.size());
    m_tocLevels.reserve(headings.size());
    m_tocIds.reserve(headings.size());
    for (const auto &h : headings) {
        int lv = h.level < 1 ? 1 : (h.level > 6 ? 6 : h.level);
        m_tocLabels.push_back(h.text);
        m_tocLevels.push_back(lv);
        m_tocIds.push_back(h.id);
    }
    // 侧栏大纲与预览同源：同一批标题、同一批锚点 id
    if (m_sidePanel && m_sidePanelOpen)
        // 渲染回调给的标题没有源码行号 → 行号数组留空；点击大纲时
    // MainWindow::jumpToHeadingLine 会按需重提一次（预览路径因此零额外成本）。
    m_sidePanel->setOutline(m_tocLabels, m_tocLevels, m_tocIds, std::vector<int>{});
}
