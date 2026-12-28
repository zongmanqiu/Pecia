// MainWindow.h - top-level window with tabs, menu, find bar, status bar
#pragma once

#include "core/Theme.h"
#include "core/Config.h"
#include "core/DraftStore.h"
#include "core/EncodingCore.h"
#include "ui/WindowFrame.h"
#include "core/ShortcutCore.h"
#include "mdview/preprocess.h"   // PreviewHeading
#include "mdview/preview_gate.h" // PreviewRenderGate
#include "ui/ToolHost.h"         // IToolHost: contract for the in-process tool windows (m025)
#include <FL/Fl_Double_Window.H>
#include <vector>
#include <string>
#include <functional>
#include <map>
#include <atomic>
#include <memory>

// Buffer sizes above this open with word wrap forced OFF. Normal documents
// are cheap to wrap, but pathological ones (one huge logical line) measure
// every character via GDI and cost roughly 50 ms/MB, so keep a ceiling; the
// user can still enable wrap manually afterwards.
//
// NOTE: this used to double as the markdown preview's size limit, and any
// document over it silently rendered a blank preview panel. That limit is
// gone on purpose (2026-10-05): a file you can open is a file you should be
// able to preview, and a silent blank gives the user no way to tell "too
// big" from "my markdown is broken". Slow is the user's choice; crashing the
// process on their unsaved tabs is not. See refreshPreview() for the O(1)
// "did the text change" test that makes large previews bearable.
//
// 2026-10-24: raised 4 MB -> 10 MB. Measured wrap layout is ~1 ms/MB for
// ordinary line lengths (20 MB: ~20 ms), so 4 MB was needlessly tight for
// modern documents.
static const int kWrapLimitBytes = 10 * 1024 * 1024;   // 10 MB
static const long long kTrimSkipBytes = 8LL * 1024 * 1024;   // skip working-set trim above this

// Above this size the status bar counts lines incrementally (the naive
// count_lines(0, pos) scan takes ~0.4 s on a 390 MB file).
static const int kStatLineIncrementalLimitBytes = 32 * 1024 * 1024;  // 32 MB


class Fl_Menu_Bar;
class Fl_Menu_Button;
class Fl_Tabs;
class Fl_Group;
class Editor;
class Fl_Output;
class Fl_Button;
class Fl_Text_Buffer;
class Fl_Menu_Button;
class HoverMenuBar;
class TitleBar;
class Document;
class SidePanel;   // ui/SidePanel.h（左侧文件树/大纲面板）
class FindReplace;
class GoTo;
class LuaEngine;
class PreviewPanel;
class PreviewDivider;

// 分隔条宽度（定义在 ui/MainWindow_preview.cpp，滚轮命中带也要用它换算预览列）
extern int kDividerW;

struct ShortcutDialogRow;

struct Fl_Menu_Item;
// Main menu bar definition (defined in ui/MenuTable.cpp).
extern Fl_Menu_Item g_menu[];

// MainWindow
//   Multi-tab text editor window. Each tab holds its own Document +
//   Fl_Text_Editor. The find bar, menu bar and status bar are shared.

class MainWindow : public Fl_Double_Window, public IToolHost {public:
    // Return the just-picked menu item from a menu callback widget (or
    // nullptr). Shared across translation units (menu callbacks).
    static Fl_Menu_Item *menuClickedItem(Fl_Widget *w);


public:
    MainWindow(int w, int h, const char *title = nullptr,
               std::filesystem::path draftRoot = {},
               std::filesystem::path configDir = {},
               std::filesystem::path tempRoot = {},
               std::wstring aiChatLogPath = {});
    ~MainWindow();

    static void reportConfigRecovery(const Config::LoadRecovery &recovery);
    bool restoreCrashDrafts();
    bool cleanupDraftArtifacts();

    // --- Custom frame support (border(0) + self-drawn title bar) ---
    // Maximized state. Tracked to sync the title bar restore/maximize
    // button icon. The actual geometry is handled by Windows natively
    // via ShowWindow(SW_MAXIMIZE) / ShowWindow(SW_RESTORE).
    // Public so the subclass proc can sync on system-initiated changes.
    bool m_maximized = false;
    // 上次已经重画过的边框签名，按窗口实例保存。曾经是 draw() 里的
    // function-local static：所有 MainWindow 共用一份，第二个窗口会拿
    // 第一个窗口的签名跳过自己的边框失效（多窗签名串窗）。
    unsigned long long m_bandSig = 0;
    void toggleMaximize();

    // Apply the persisted geometry once the custom frame is installed
    // (see fixTaskbarCb): re-applies the exact saved position - undoing the
    // -NC_PAD frame shift that FLTK's own coordinates do not compensate -
    // and re-maximizes when the window was closed maximized. main() calls
    // this before show(); the values are consumed inside fixTaskbarCb.
    void setRestoreGeometry(int x, int y, bool maximized);

    Fl_Menu_Bar    *menuBar() const { return m_menu; }   // 右键菜单复用主菜单项
    const char *menuKeyForItem(const Fl_Menu_Item *item) const;
    Fl_Menu_Item *menuItemByKey(const char *key) const;

    // 右键菜单（编辑区与预览区**完全同一份**）：
    //   Edit 白名单（平铺）+ View ▶ + Markdown ▶（后两者整份复刻菜单栏）。
    // readOnly=true（预览）时只保留"复制/全选"，其余 Edit 动作置灰。
    // `cap` 是剩余槽位容量；返回写入槽位数（含结尾 {nullptr}），0 = 组装失败。
    // 组装实现放在 editor/Editor.cpp（Editor 被独立测试链接，需要同一符号）。
    // Public 为了能被 mainwindow_smoke 直接断言。
    int buildContextMenu(Fl_Menu_Item *out, int cap, bool readOnly) const;
    // 弹出上面这份菜单（编辑区 / 预览区共用）。x/y 是窗口内坐标
    // （Fl::event_x/y 语义）；FLTK 的 popup() 传了 menu_button 时会自动
    // 叠加窗口偏移，这里不能再转屏幕坐标。
    void showContextMenu(int x, int y, bool readOnly);
    // FLTK's editor has built-in Ctrl+Z/X/C/V/A bindings. Allow those only
    // while the registry still owns the corresponding action.
    bool nativeEditorShortcutAllowed(int key, unsigned mods) const;
    bool hasShortcutBinding(int key, unsigned mods) const;
    bool isMenuBarVisible() const { return m_showMenuBar; }
    // Go To is navigation for ordinary read-only documents, but is disabled
    // in preview-only mode (same rule for menu, command and shortcut paths).
    bool canGoToLine() const;

    // Open a file into a new tab (or reuse an existing tab if the file
    // is already open).
    void openFile(const char *path);

    // ── Host/agent path (core/HostOps "doc.open") ────────────────────────
    // The agent talks to THIS window, so the file has to open HERE: the
    // normal openFile() would, in single-tab mode, hand the file to a
    // SECOND Pecia process and leave the agent editing the old document
    // while another window shows the new one. (For a non-product exe such
    // as the smoke test, that "second process" is the test itself - it
    // spawned a copy of itself, and the copy spawned another...)
    //
    // This variant never spawns a process and never shows a modal dialog:
    // when the active document has unsaved changes it REFUSES instead of
    // silently discarding them. `err` carries the reason on failure.
    bool openFileForHost(const char *path, std::string *err);

    // Host/agent path for "doc.new": a fresh empty document in place of the
    // active one, refusing when that would discard unsaved changes.
    bool newFileForHost(std::string *err);

    // Host/agent path for "doc.save": saves in place, never opening the
    // Save-As chooser or the lossy-encoding confirmation. Refuses for an
    // untitled document (no path) instead of prompting for a name.
    bool doSaveForHost(int tabIndex, std::string *err);

    // Create a fresh empty tab.
    void newFile();

    // Close the active tab. Returns false if the user cancels.
    bool closeCurrentTab();

    // Close a specific tab by index (called from TitleBar).
    // Register / unregister this window's host operations in the
    // core/HostOps registry (implementations in ui/MainWindow_ops.cpp).
    // Constructor registers; destructor unregisters.
    void registerHostOps();
    void unregisterHostOps();

    // File operations (public: also driven by the HostOps registry,
    // see ui/MainWindow_ops.cpp; may show the usual save prompts).
    bool checkSaveBeforeClose(int tabIndex);
    bool doSave(int tabIndex);
    bool doSaveAs(int tabIndex);
    void closeTab(int index);

    // Tab strip right-click menu (wired from TitleBar): close all tabs
    // except the one under the cursor, or copy its file path.
    void showTabContextMenu(int tabIndex);
    void closeOtherTabs(int keepIndex);
    void copyTabPath(int tabIndex);

    // Called when the user turns off multi-tab mode. Each non-active tab
    // is detached into its own Pecia process: tabs with a file path are
    // opened in a new window via ShellExecuteA, and tabs with unsaved
    // changes are saved first (Save As for "Unnamed" tabs). The active
    // tab stays in this window. Returns false if the user cancelled a
    // Save As prompt, in which case the multi-tab mode is left unchanged.
    bool detachExtraTabsToNewWindows();

    // Launch a new Pecia process with the given file. Used by openFile in
    // single-tab mode: a second open must not replace the open document,
    // so the new file goes into its own window instead.
    bool spawnWindowWithFile(const char *path);

    // Shared open-file plumbing (ui/MainWindow_files.cpp):
    //   replaceActiveTabWithFile - load the file and put it in place of the
    //                            active tab (the file is loaded FIRST, so a
    //                            failed load cannot destroy the document
    //                            that is currently open).
    //   addFileAsNewTab        - load the file into a brand new tab.
    //   afterFileOpened         - the tail every successful open shares
    //                            (recent files, title, layout, preview).
    bool replaceActiveTabWithFile(const char *path);
    bool addFileAsNewTab(const char *path);
    void afterFileOpened(const char *path);

    // Called by handle() / cbModify to refresh the status bar on demand.
    void tick();

    // Persist settings on exit.
    void saveSettings();

    // Query/set the Always-on-Top state (used by both the View menu
    // toggle and the title bar pin button).
    bool alwaysOnTop() const;
    void setAlwaysOnTop(bool on);

public:

    static void cbNew(Fl_Widget *w, void *data);
    static void cbNewWindow(Fl_Widget *w, void *data);
    static void cbOpen(Fl_Widget *w, void *data);
    static void cbSave(Fl_Widget *w, void *data);
    static void cbSaveAs(Fl_Widget *w, void *data);
    static void cbClose(Fl_Widget *w, void *data);
    static void cbExit(Fl_Widget *w, void *data);
    static void cbClearRecent(Fl_Widget *w, void *data);
    static void cbUndo(Fl_Widget *w, void *data);
    static void cbRedo(Fl_Widget *w, void *data);
    static void cbCut(Fl_Widget *w, void *data);
    static void cbCopy(Fl_Widget *w, void *data);
    static void cbPaste(Fl_Widget *w, void *data);
    static void cbDelete(Fl_Widget *w, void *data);
    static void cbSelectAll(Fl_Widget *w, void *data);
    // 在光标处插入当前时间/日期（记事本同款，F5）。有选区时替换选区。
    // 格式走系统本地区域设置（GetTimeFormatEx/GetDateFormatEx），
    // 所以中文系统出中文格式、英文系统出英文格式，无需维护格式表。
    static void cbTimeDate(Fl_Widget *w, void *data);
    static void cbSearchSelection(Fl_Widget *w, void *data); // 按配置的搜索引擎搜索选中内容
    static void cbSendToAi(Fl_Widget *w, void *data);        // 选中内容引用到 AI 输入框（不自动发送、保留选区）

    // (m025) the AI chat runs in-process as m_aiChat; showAIChat() creates
    // it on demand. No ensure-running dance any more.

    // 把任意文本作为用户消息推送给 AI 聊天窗口（未开则自动开窗；
    // 面板轮询到日志新增会自动发出请求）。供 Lua 控制台 pecia.ai_send 与 MCP ai.send 共用；
    // 菜单右键“引用到 AI”走的是 prefillInput（只填输入框、不发送），不经过这里。
    bool sendToAiChat(const std::string &text, std::string *errMsg) override;
    // Same as sendToAiChat, but also reports the byte offset of the appended
    // user turn. MCP's ai.send uses it so a client can poll ai.get(after=offset)
    // and reliably get THIS question's reply instead of a stale one.
    bool sendToAiChatWithOffset(const std::string &text, std::string *errMsg,
                                long long *offsetOut);
    static void cbFind(Fl_Widget *w, void *data);
    static void cbFindNext(Fl_Widget *w, void *data);
    static void cbFindPrev(Fl_Widget *w, void *data);
    static void cbReplace(Fl_Widget *w, void *data);
    static void cbZoomIn(Fl_Widget *w, void *data);
    static void cbZoomOut(Fl_Widget *w, void *data);
    static void cbZoomReset(Fl_Widget *w, void *data);
    static void cbAbout(Fl_Widget *w, void *data);
    static void cbToggleWrap(Fl_Widget *w, void *data);
    static void cbToggleLineNumbers(Fl_Widget *w, void *data);
    static void cbSettings(Fl_Widget *w, void *data);
    static void cbShortcuts(Fl_Widget *w, void *data);
    static void cbRefreshAll(Fl_Widget *w, void *data);
    static void cbOpenScriptFolder(Fl_Widget *w, void *data);
    static void cbCheckUpdates(Fl_Widget *w, void *data);
    static void cbUserGuide(Fl_Widget *, void *);   // Help > user guide (offline HTML)
    // New View menu toggles
    static void cbToggleStatusbar(Fl_Widget *w, void *data);
    static void cbToggleMenuBar(Fl_Widget *w, void *data);
    static void cbToggleScriptBar(Fl_Widget *w, void *data);
    static void cbToggleHighlightLine(Fl_Widget *w, void *data);
    static void cbToggleShowWhitespace(Fl_Widget *w, void *data);
    static void cbToggleRoundedCorners(Fl_Widget *w, void *data);
    static void cbToggleWindowShadow(Fl_Widget *w, void *data);
    // New View menu dialogs
    static void cbSelectFont(Fl_Widget *w, void *data);
    static void cbStatistics(Fl_Widget *w, void *data);
    static void cbGotoLine(Fl_Widget *w, void *data);

    // View > AI Chat. (m037: "Tools > Lua Script..." is gone with the Lua
    // console window - scripts run from the script bar, drafts live as data.)
    static void cbAIChat(Fl_Widget *w, void *data);

    // View > Markdown Preview - toggle the two-pane preview layout.
    static void cbTogglePreview(Fl_Widget *w, void *data);
    // Markdown > Preview Only - swap the two panes for a full-width
    // preview (editor hidden). Turning the preview off and back on keeps
    // whichever of the two layouts was last used.
    static void cbTogglePreviewOnly(Fl_Widget *w, void *data);
    // Markdown menu: manual refresh / open HTML in browser / auto-refresh interval.
    static void cbRefreshPreview(Fl_Widget *w, void *data);
    static void cbOpenPreviewInBrowser(Fl_Widget *w, void *data);
    static void cbExportHtml(Fl_Widget *w, void *data);
    static void cbSetAutoRefresh(Fl_Widget *w, void *data);
    static void cbToggleScrollSync(Fl_Widget *w, void *data);

    // Run a Lua script against the active document. The engine applies
    // the result as one undoable operation. `output` receives the print()
    // sink contents, `errMsg` the Lua error on failure. Returns false if
    // there is no active document or the script failed.
    // `paramValues` (m025): pre-filled --!param values - the Lua console
    // passes its dialog results through here so BOTH run paths share this
    // exact function; null (script bar) keeps the in-house dialog flow.
    bool executeLuaScript(const std::string &script,
                          std::string *output = nullptr,
                          std::string *errMsg = nullptr,
                          const std::vector<std::pair<std::string, std::string>> *paramValues = nullptr) override;

    // IToolHost: does an open document exist at all (the Lua console
    // switches to its local scratch mode when it does not).

    // Insert text into the active document: replaces the selection if one
    // exists, otherwise inserts at the cursor. Used by the AI chat window.
    // Returns false with *errMsg set on failure.
    bool insertAiText(const std::string &text, std::string *errMsg = nullptr) override;

    // Active tab's full UTF-8 text (Markdown preview source); empty when
    // there is no active tab.
    std::string activeDocumentText() const;

    // 当前标签有没有"可预览的内容"（去掉 BOM 后不全是空白）。
    // 判据见 ui/PreviewMode.h；空文档不允许"仅预览"（否则编辑区被隐藏、
    // 预览面板一片空白，用户无处输入也点不动，会以为窗口卡死）。
    bool hasPreviewContent() const;

    // 预览状态归一化（仅一条检查）：仅预览 + 空文档 → 整个关闭预览，回纯
    // 编辑；菜单"仅预览"置灰状态同步。只在 addTab() / refreshPreview() /
    // statusUpdateCb() 三个入口调用。
    void normalizePreviewState();

    // Clear the active document's selection (used by the AI chat tool
    // after it consumed the selection for Append Selection - otherwise
    // the AI reply sent back via insertAiText would replace the original
    // selection). Returns false with *errMsg set when no document.
    bool clearSelection(std::string *errMsg = nullptr) override;

    // Return the active document's current selection text. Used by the AI
    // chat tool (GSEL pipe frame). Returns false with *errMsg set when
    // there is no active document or no selection to copy.
    bool getSelectionText(std::string *text, std::string *errMsg = nullptr) override;

    // Snapshot the active document: payload is "cursor:selStart:selEnd\n" +
    // full doc text (UTF-8). Returns false with *errMsg set when there is no
    // active document or it is read-only.
    // NOTE (m037): the pipe frames these were built for are long gone, and no
    // production caller remains - the only caller is the smoke gate, which
    // uses them to assert the edit lock. Recorded here so nobody re-litigates
    // "the snapshot replace is not undoable": Fl_Text_Buffer::text() clears the
    // whole undo history, which is fine for a path nobody runs.
    bool getDocumentSnapshot(std::string *payload, std::string *errMsg = nullptr);

    // Apply a result payload back to the active document. `payload` has the
    // same "cursor:selStart:selEnd\n" + text shape as the snapshot. Applies the
    // text as ONE replacement (not undoable) and restores cursor/selection.
    bool applyDocumentSnapshot(const std::string &payload,
                               std::string *errMsg = nullptr);

    // ---- Lua draft, without a window (m037) ------------------------------
    // The console window is deleted; console.get / console.set / console.show
    // and script.save work on these instead. The text persists in
    // script.last.txt next to the exe, as the console used to do.
    const std::string &luaDraftText();
    void setLuaDraft(const std::string &text);
    bool showLuaDraftAsTab(std::string *errMsg = nullptr);

    // Human-visible outcome of a script run: a short verb in the status line.
    // `showDetails` (default) also opens the info window with the full text -
    // for a click in the script bar. An agent-triggered run passes false:
    // InfoWindow is modal, and a modal would stall the single-in-flight MCP
    // endpoint every time an agent iterates on a broken script.
    // `elapsedMs` is the wall-clock cost of the run (see LuaRunResult). A
    // negative value means "unknown": the status line then shows the plain
    // verb without a time instead of a made-up "0 ms".
    void reportScriptOutcome(bool ok, const std::string &out, const std::string &err,
                             bool showDetails = true, long long elapsedMs = -1);

    // The text currently shown in the status line. Exposed so a test can
    // assert on it without reaching into the widget tree and guessing which
    // Fl_Output is the status bar (the bar's content is localized, so a
    // content-sniffing lookup would only work in one language).
    std::string statusBarText() const;

    // Re-scan the exe-adjacent script/ folder and rebuild the script bar
    // buttons. Called by the Lua console after a Save As so a newly
    // saved script appears in the bar immediately (RLOAD pipe frame).
    void reloadScriptBar() override;

    // Scripts callback - runs the selected .lua file from the
    // exe-adjacent script/ folder. `data` is the script's relative
    // path ("pair" or "Formatting/trim"), owned by the menu/button
    // that fired. Works for the Tools > Scripts menu items, the
    // group dropdown buttons, and the root-script buttons alike.
    static void cbRunScript(Fl_Widget *w, void *data);
    // Switch the UI language. The selected language code is stashed in
    // the menu item's user_data (e.g. "en", "zh-CN"). The callback
    // reloads the I18n table, persists the choice, and refreshes the
    // status bar so the new language takes effect immediately.
    static void cbSetLanguage(Fl_Widget *w, void *data);
    // Switch the color theme preset (light/dark). user_data = preset name.
    static void cbSetTheme(Fl_Widget *w, void *data);
    // Open a file from the Recent Files submenu. The index is passed in
    // user_data; we look it up in Config::recentGet().
    static void cbOpenRecent(Fl_Widget *w, void *data);

    // Buffer modify callback - keeps the * mark on the title in sync
    static void cbModify(int pos, int nInserted, int nDeleted,
                         int nRestyled, const char *deletedText,
                         void *cbArg);

    // Window close (X button) callback - distinct from cbClose (Ctrl+W)
    // which only closes the current tab.
    static void cbWindowClose(Fl_Widget *w, void *data);

    // Tab close button callback - called when the user clicks the X on
    // a tab in multi-tab mode.
    static void cbTabClose(Fl_Widget *w, void *data);
    // Individual tab page callback - handles FL_REASON_CLOSED from
    // FLTK's built-in tab close button.
    static void cbTabPageClose(Fl_Widget *w, void *data);

protected:
    // Drag & drop support + Ctrl+wheel zoom + global shortcut dispatch
    int handle(int event) override;
    void draw() override;
    void resize(int X, int Y, int W, int H) override;

private:
    friend struct MainWindowSmokeAccess;
    struct Tab {
        Document       *doc;
        Fl_Group       *page;     // the tab page (parent of the editor)
        Editor         *editor;
        std::string     draftId;
        unsigned long long draftContentRev = 0;
        bool            draftSavePending = false;
        std::shared_ptr<std::atomic<bool>> alive =
            std::make_shared<std::atomic<bool>>(true);
    };

    // --- Keyboard shortcut configuration (Settings > Shortcuts...) ---
    // (Re)read the shortcut.* config keys and rebuild:
    //   - every menu item's shortcut_ (popup labels + FLTK dispatch)
    //   - the handler registry (window ops, scripts, go-to bar)
    void applyShortcuts();
    // Effective combo for an action id: config value if set, else the
    // given default.
    ShortcutCombo shortcutComboFor(const char *id, int defKey,
                                   unsigned defMods);
    // Build the ShortcutDialog row list (menu + scripts + window ops +
    // Lua console + AI chat actions).
    std::vector<ShortcutDialogRow> buildShortcutRows();
    // Handler actions (dispatched by dispatchShortcut).
    void toggleGoToBar();        // menu.edit.goto (keeps toggle behavior)
    void cycleTab(int dir);      // win.nexttab / win.prevtab
    void minimizeWindow();       // win.minimize
    void togglePin();            // win.pin (always-on-top)
    ShortcutRegistry m_shortcutRegistry;
    std::map<std::string, std::function<void()>> m_shortcutHandlers;

    Fl_Menu_Bar    *m_menu;
    Fl_Tabs        *m_tabs;
    FindReplace    *m_findBar;
    GoTo           *m_goToBar;
    Fl_Output      *m_status;

    // ---- Markdown preview (two-pane: editor | preview) ----
    PreviewPanel   *m_preview = nullptr;      // 预览面板（首次开启时创建）
    PreviewDivider *m_previewDivider = nullptr; // 分隔条（比例 20%-80%）
    // 预览顶部按钮栏已删除（2026-10-20）：刷新→Ctrl+R（同时刷新左侧面板）；
    // 大纲→Markdown/Outline（打开左侧面板的大纲页，文案与面板页签同源：
    // panel.outline）；面板→视图/侧面板 或 Ctrl+B。
    // 预览视图从内容区顶缘开始。
    std::vector<std::string> m_tocLabels;    // 菜单项文本（text 指针指向其 c_str，先 reserve 保地址稳定）
    std::vector<int>         m_tocLevels;    // 与 m_tocLabels 平行的标题层级（1..6，决定缩进/字重/主次色）
    std::vector<std::string> m_tocIds;       // 菜单项锚点 id（user_data 指向其 c_str，先 reserve 保地址稳定）
    std::vector<int>         m_outlineLines; // 源码侧标题行号（1-based），与 m_sidePanel 当前的大纲条目同序；
                                             // 预览那条路填不出来（保持空），点击时按需重提（见 jumpToHeadingLine）
    bool            m_previewActive = false;  // 预览模式是否开启
    // 纯预览：预览吃满整个内容区，编辑区（含标签页）与分隔条隐藏。与
    // m_previewActive 正交——后者是"有没有预览"，这是"预览怎么排"。
    bool            m_previewOnly = false;
    float           m_previewRatio = 0.5f;    // 左栏（编辑区）占比（仅分屏时有效）
    bool            m_autoRefreshArmed = false; // 自动刷新循环定时器已挂起
    bool            m_previewDestroyPending = false; // 关闭预览的延迟销毁已排期
    // "内容变没变"判据（O(1)，见 mdview/preview_gate.h 的说明）：
    //   曾用 std::string m_lastRenderedMd 存一份全文再逐字节比较，代价是
    //   每次刷新 tick 三次全量分配+拷贝（buffer()->text()、
    //   std::string(text)、m_lastRenderedMd=md）——50 MB 文档时每 5 秒
    //   150 MB 且全在 UI 线程。**因为这个开销**，代码曾对 >4 MB 的文档
    //   直接跳过预览（静默空白）。根因是判据而不是大文档本身，所以修的是
    //   判据、限制已彻底移除：能打开就能预览，慢是用户自己的选择。
    PreviewRenderGate m_previewGate;
    std::string     m_previewDir;              // 预览输出目录（exe 同级 temp/<文档名>/）
    std::string     m_tempRootOverride;
    std::shared_ptr<std::atomic<bool>> m_exportCancel; // 非空表示自包含导出正在后台取图
    bool            m_scrollSyncArmed = false;// 滚动同步轮询已挂起
    bool            m_scrollSyncEnabled = false; // 滚动同步开关（Markdown > Scroll Sync）
    int             m_lastEditorScroll = 0;   // 上次编辑滚动条位置（滚动同步去抖）
    int             m_autoRefreshMs = 5000;   // 自动刷新间隔(ms)，0=关闭(仅手动)

    // ---- 左侧视图面板（文件树 / 大纲，两个 Tab 在顶部切换）----
    //   挂在内容区最左，纵跨编辑器与预览；关闭时宽度为 0（不占空间）。
    //   与「编辑器|预览」一样是分栏：Panel | Divider(4px 可拖动) | 内容区。
    //   入口：视图 > 侧面板 / Ctrl+B。
    static constexpr int kSideDividerW = 4;   // 侧栏分隔条宽（与预览分隔条一致）
    SidePanel      *m_sidePanel = nullptr;    // 首次打开时创建
    PreviewDivider *m_sideDivider = nullptr; // 侧栏分隔条（打开面板时创建）
    bool            m_sidePanelOpen = false;
    int             m_sidePanelW = 0;         // 持久宽度(px)，0=按窗口比例取默认
    int             sidePanelWidth() const;   // 0 = 关闭
    int             contentLeft() const;      // 内容区左缘 = 面板宽 + 分隔条宽
    void            toggleSidePanel();
    void            syncSidePanel();          // 重设 root/当前文档/大纲
    void            refreshOutline();         // 从当前文档重新提取标题 → 面板大纲
    void            jumpToHeadingLine(const std::string &anchor);  // 大纲点击 → 编辑器跳到对应源码行
    void            syncAutoRefreshMenu();    // 同步 Auto Refresh 菜单勾选
    static void     scrollSyncCb(void *data); // 编辑滚动 → 预览滚动（150ms 轮询）
    void            startScrollSync();
    void            stopScrollSync();
    static void     autoRefreshLoopCb(void *data); // 固定间隔循环：无条件按档位刷新
    static void     destroyPreviewCb(void *data);  // 关闭预览的延迟销毁（0.1s 后）
    // 摘掉并释放预览面板 + 分隔条（先 remove 再 delete，见 MainWindow_preview.cpp）。
    // 由 destroyPreviewCb 和析构共用：窗口带着面板死去会让面板的 pump 定时器
    // 打在已释放的 view 上。
    void            shutdownPreview();
    // 打开 .md/.markdown 后延后一帧按配置开预览（Options > 打开 .md 文件时）。
    // 延后是为了不让同步渲染拖住"打开文件"这一步本身。
    static void     autoPreviewCb(void *data);
    int             m_pendingAutoPreviewMode = 0;  // 待生效的 Config::AutoPreviewMode
    void            startAutoRefreshLoop();   // 按 m_autoRefreshMs 启动循环
    void            stopAutoRefreshLoop();
    // 立即用当前标签内容刷新。force=true 时无视"内容未变"判据重渲染
    // —— 手动刷新（Markdown 菜单 / Ctrl+R）必须真的
    // 重跑一次，否则用户点了没反应。
    void            refreshPreview(bool force = false);
    void            togglePreview();            // 开/关预览模式
    // m037: the bar between the editor and the right zone belongs to the ZONE,
    // not to the preview - the AI chat pane needs it too. Created on first use by
    // togglePreview() and by openAiChatZone(); never freed by preview teardown.
    void            ensureZoneDivider();
    // The second bar (preview | AI), created when the AI column is opened.
    void            ensureAiDivider();
    // Column widths for the current flags: editor / preview / AI, with the
    // floors the two columns need. Shared by the layout and both bar
    // callbacks - two copies of this math is how a bar moves the wrong column.
    void            columnWidths(int contentW, bool noEditor,
                                 int *editorW, int *prevW, int *aiW) const;
    int             editorColumnWidth(int contentW) const;
    // 设定"是否仅预览"的目标状态（幂等，不翻面）——菜单是 toggle，
    // "打开 .md 时"这句配置要的是"设成某个状态"。
    void            setPreviewOnly(bool on);
    void            togglePreviewOnly();        // 分屏 ⇄ 纯预览（预览全宽）
    // 把"仅预览"同步成每份文档的编辑锁（Document::setEditLocked）。
    // 所有写入入口查 Document::isEditable()，保存/另存为只看 isReadOnly()。
    void            syncEditLock();
    // 仅预览下的查找：在预览的渲染文本里查找并把命中选中、滚动到可见位置
    // （编辑区不可见，命中必须出现在用户看得见的地方）。返回 false = 预览
    // 不支持（未渲染 / 分块大文档），FindReplace 据此退回编辑区查找。
    bool            previewFindText(const char *needle, bool caseSensitive,
                                    bool wholeWord, bool forward, bool wrap,
                                    bool *found, int *index, int *total);
    // 把编辑区字号换算成预览字体比例（预览比例 = 字号/基准字号）。
    // 定义在 MainWindow_preview.cpp：MainWindow.cpp 只有 PreviewPanel 的
    // 前向声明，不能直接访问它的成员。
    void            syncPreviewFontScale(float anchorRatio = -1.0f);
    // 两栏排布。contentH = 内容区全高（含 find/go-to 栏占位），tabsH = 扣掉
    // 栏位后的可视高度；侧栏/分隔条用 contentH（不被栏位挤短）。
    void            layoutPreviewPanes(int contentTop, int contentH, int tabsH);
    // 同步 Markdown > Preview / Preview Only 两个勾选状态（语言切换后菜单项
    // 标签被重写，所以两处查找：原始英文路径 + 翻译后路径）。
    void            syncPreviewMenu();
    // 仅预览或当前文档不可编辑：菜单栏「编辑」按与右键菜单同一套稳定
    // action key 判定置灰，只留复制/全选/查找三项；切标签后重新同步。
    // 实现在 editor/Editor.cpp，与 buildContextMenu 共用同一条规则。
    void            syncEditMenuReadOnly();
    void            rebuildPreviewToc(const std::vector<PreviewHeading> &headings); // 重建目录数据
    void            showOutlineInSidePanel();   // 打开左侧面板并切到大纲页
    void            setAutoRefresh(int ms);     // 设置自动刷新间隔并持久化
    void            openPreviewInBrowser();     // 导出 HTML 并用默认浏览器打开（与"另存为"同一实现）
    // 预览里点击链接：http/https 交给系统浏览器（与编辑区 Ctrl+Click 同一套
    // 协议白名单）；其余按"相对当前文档目录"解析，存在就在 Pecia 里打开。
    void            openPreviewLink(const std::string &url);
    // 预览里双击图片：目标若是 http(s)（远程图还没落盘）→ 系统浏览器；
    // 否则就是磁盘上的本体图片文件 → 系统默认程序（不经过 Pecia 编辑器）。
    // 与链接点击共用同一套协议判断，两处行为不会漂移。
    void            openPreviewImageTarget(const std::string &target);
    void            exportHtmlToFile();         // 另存为自包含 HTML（文件框选路径）
public:
    bool            exportHtmlToDirectory(const std::string &outDir,
        std::function<void(bool, int)> done = {}); // 渲染后后台本地化远程图，UI 线程回调
    static void  cbToggleSidePanel(Fl_Widget *, void *);  // 菜单：左侧面板开关
    static void  cbShowOutlineInPanel(Fl_Widget *, void *);  // 菜单：打开侧面板大纲
    void  scrollPreview(int dy);                // 预览垂直滚动
    static void cleanupDeadPreviewDirs(const std::string &root = {}); // 启动时清理死进程残留预览目录
    void  cleanupOwnPreviewDir();               // 退出时删除自己的预览目录
    void  cleanupOldTempDirs(const std::string &root = {}); // 退出时清理 7 天前的临时文件（启用时）
    Config         *m_cfg;
    Theme           m_theme;       // theme colors (loaded from Config)
    TitleBar       *m_titleBar;   // custom-drawn title bar (replaces OS title bar)

    // Lua scripting (Tools > Lua Script...). Since m037 the console has no
    // window at all (its draft is data, see m_luaDraft) and the AI chat is a
    // pane in its own column (m_aiChat), created lazily and kept alive across
    // hide/show. Since m040 the pane takes no host pointer: it never writes
    // to the document.
    class LuaEngine *m_luaEngine = nullptr;

    // Liveness token for deferrals FLTK cannot address by pointer
    // (Fl::add_timeout's data argument is the heap struct itself, so
    // remove_timeout(cb, this) does not reach them - see runScriptDeferred).
    // ~MainWindow clears it as its FIRST act; anything still queued reads the
    // flag, which stays valid because the queued copy holds a reference.
    std::shared_ptr<std::atomic<bool>> m_alive =
        std::make_shared<std::atomic<bool>>(true);
    class AIChatPane    *m_aiChat = nullptr;      // docked pane, not a window
    std::wstring        m_aiChatLogPath;
    std::wstring        aiChatLogPath() const;
    // m039: the preview column and the AI column are INDEPENDENT - two flags,
    // two bars, no precedence. Opening one never closes the other.
    bool               m_aiChatDocked = false;
    long long          m_aiChatElapsed = -1;      // secs while a request runs
    class PreviewDivider *m_aiDivider = nullptr;  // the preview | AI bar
    float              m_aiRatio = 0.45f;         // AI column's share of the stack

    // m037: the Lua console window is gone; the draft an agent writes with
    // console.set is a string, persisted in script.last.txt exactly as the
    // console did, and console.show opens it as an ordinary editor tab.
    std::string m_luaDraft;
    bool m_luaDraftLoaded = false;
    // Short result of the last script-bar/menu run, shown in the status line
    // until the next run or tab switch (the console's output pane no longer
    // exists, and out/err used to be dropped on the floor).
    //
    // It is kept as (i18n key + optional numeric argument) and NOT as a
    // rendered string: a rendered string cannot follow a language switch -
    // it would keep the wording of the language that was active when the
    // script ran. updateStatusBar() renders it on every repaint, so
    // s_applyLangDeferred()'s updateStatusBar() re-renders it in the new
    // language for free.
    struct StatusNotice {
        std::string key;               // i18n key; empty = no notice
        long long   arg = 0;           // the one number the label shows
        bool        hasArg = false;    // false = the label takes no argument

        bool empty() const { return key.empty(); }
        void clear() { key.clear(); arg = 0; hasArg = false; }
    };
    StatusNotice m_scriptNotice;
    // Wall-clock cost (ms) of the most recent script run; -1 = none/unknown.
    // Every run path (script bar, agent ops) writes it, so the status line
    // always describes the run it is reporting on.
    long long m_lastScriptMs = -1;

    // m037: create-if-absent WITHOUT showing (ai.get reads the log of a chat
    // the user never opened) / dock it in the right zone.
    class AIChatPane    *ensureAiChatPane();
    // AI column entry points (independent of the preview column).
    void openAiChatZone();          // idempotent open (ai.send uses it too)
    void closeAiZone();             // View > AI Chat when already open

    // m025: install/clear the script-facing dialog hooks (PromptDialog /
    // PickDialog) so the script layer stays free of ui/ includes.
    void installScriptUiHooks();
    void clearScriptUiHooks();
    const Theme *themePtr() { return &m_theme; }
    // m039: the column gate must compare the three rects against each other,
    // so it needs the preview's widget. The panel itself stays private - this
    // hands out the view, not the render chain.
    class PreviewPanel *previewPanel() const { return m_preview; }
    // m039: the two columns are independent state; the gate reads
    // them separately instead of through a combined "zone" flag.
    bool previewColumnOn() const { return m_previewActive; }
    int uiFontSizeForDialogs() const;
    // View > AI Chat - docks the chat pane (openAiChatZone is the same
    // call the ai.send op makes; the menu item itself toggles, see cbAIChat).
    void showAIChat();

    // Editor context-menu "Send to AI": quote the selected text into the AI
    // input box WITHOUT sending. Defined in MainWindow_lua.cpp where the
    // AIChatPane type is complete.
    void quoteToAiChat(const std::string &text);

    // Tools bar. The toolbar is a HoverMenuBar: every top-level item is
    // one script button ("Scripts"/Misc for loose root .lua files, one
    // item per level-1 subfolder), each with a submenu of its scripts.
    // Being a real menu bar gives it menu-bar hover/switch behaviour:
    // clicking one item pops its menu, then hovering other items
    // switches menus (stock Fl_Menu_Button::popup() cannot do this).
    class HoverMenuBar *m_scriptBar = nullptr;
    bool                m_showScriptBar = true;
    bool                m_showMenuBar = true;
    // Owned toolbar menu array (built by rebuildScriptBar() from
    // the script/ folder scan): one FL_SUBMENU item per toolbar button,
    // each followed by its script items (level-2 folders become nested
    // FL_SUBMENUs). Freed in the destructor and on every rebuild.
    Fl_Menu_Item *m_scriptBarMenu = nullptr;
    // Element count of m_scriptBarMenu: the array contains nested submenus
    // each terminated by an FLTK null entry, so the total length != the
    // position of the first null `.text` - we must walk the full count to
    // free every _strdup'd text/user_data_.
    int m_scriptBarMenuCount = 0;

    std::vector<Tab> m_tabsList;

    // Cached visibility of the status bar (View > Status Bar). When
    // false the bottom STATUS_H pixels are reclaimed by the editor.
    bool            m_showStatusbar = true;

    // Incremental status-bar line tracking: (cursor pos, line, line start)
    // cached from the last update, so big-file updates only scan the delta.
    // m_statBuf keys the cache to its buffer: switching tabs used to reuse
    // the previous document's byte offset/line as this one's anchor, which
    // both showed wrong line numbers and could scan tens of MB per switch.
    // The revision counter is deliberately NOT part of the key: it changes on
    // every keystroke, which reset the anchor and forced a full count_lines()
    // per character. A drifted line start is detected instead.
    int             m_statPos = -1;
    int             m_statLine = 1;
    int             m_statLineStart = 0;
    Fl_Text_Buffer *m_statBuf = nullptr;

    // ---- 内存整理（EmptyWorkingSet，见 MainWindow_timers.cpp）----
    void            scheduleTrimSoon();     // 打开/保存/另存为对话框结束后主动整理
    static void     trimSoonCb(void *data);

    // Reposition every tab page (and its editor) based on the current
    // status-bar / toolbar visibility. Pages always fill the full m_tabs
    // area vertically (no tab strip is shown - single-window mode only).
    void layoutTabs();

    // Build the script bar (script-driven HoverMenuBar only).
    void buildScriptBar();
    // (Re)build the script toolbar menu array from the script/ folder
    // scan: one "Scripts" dropdown item for the root .lua files (always
    // present; "(no scripts)" when empty), plus one dropdown item per
    // subfolder. Any existing m_scriptBarMenu array is freed first. Called
    // by buildScriptBar().
    void rebuildScriptBar();
    // Apply the shortcut.<id> combo to a script toolbar item (empty
    // combo -> no shortcut shown).
    void applyScriptItemShortcut(Fl_Menu_Item *item, const char *relPath);
    // Re-translate toolbar item labels after a language change.
    void updateScriptBarLabels();

    // Recent Files submenu backing array. The menu table uses
    // FL_SUBMENU_POINTER on the "Recent Files" entry, which makes FLTK
    // read the submenu from this array. We rebuild it whenever a file
    // is opened or saved (see refreshRecentMenu()).
    Fl_Menu_Item   *m_recentMenu;
    int             m_recentMenuSize;
    // Cached pointer to the "Recent Files" parent menu item, captured
    // once in the constructor (while the menu is still in English) so
    // refreshRecentMenu() can update its user_data() without having to
    // find_item() by English path - which would fail after the menu
    // has been translated to Chinese.
    Fl_Menu_Item   *m_recentMenuItem = nullptr;
    // Dynamic theme menu (FL_SUBMENU_POINTER): populated at startup
    // by scanning theme/ directory. Owned by MainWindow, freed in dtor.
    Fl_Menu_Item   *m_themeMenu = nullptr;
    int             m_themeMenuSize = 0;
    Fl_Menu_Item   *m_themeMenuItem = nullptr;
    // Dynamic language menu (FL_SUBMENU_POINTER): populated at startup
    // by scanning lang/ directory. Owned by MainWindow, freed in dtor.
    Fl_Menu_Item   *m_langMenu = nullptr;
    int             m_langMenuSize = 0;
    Fl_Menu_Item   *m_langMenuItem = nullptr;
    // Cached pointers to View menu toggle items, captured in the
    // constructor (while menu is still English) so saveSettings() and
    // applySettings() can read/update their state without find_item()
    // by English path - which fails after applyLanguageToMenu() has
    // translated the menu to Chinese.
    Fl_Menu_Item   *m_wrapItem = nullptr;
    Fl_Menu_Item   *m_lineNumbersItem = nullptr;
    // Cached pointers for the new View menu toggles.
    Fl_Menu_Item   *m_statusbarItem = nullptr;
    Fl_Menu_Item   *m_menuBarItem = nullptr;
    Fl_Menu_Item   *m_scriptBarItem = nullptr;
    Fl_Menu_Item   *m_sidePanelItem = nullptr;
    Fl_Menu_Item   *m_highlightLineItem = nullptr;
    Fl_Menu_Item   *m_showWhitespaceItem = nullptr;
    Fl_Menu_Item   *m_roundedCornersItem = nullptr;
    Fl_Menu_Item   *m_windowShadowItem   = nullptr;

    // Rebuild the Recent Files submenu from Config::recentGet(). Allocates
    // a fresh m_recentMenu; the old one is freed. Safe to call when the
    // list is empty - a single disabled "(empty)" entry is shown.
    void refreshRecentMenu();



    // Tab management
    int  findTabByPath(const char *path) const;
    // Normalized absolute identity (case-insensitive existing paths on
    // Windows); empty/unresolvable paths never match an unnamed tab.
    static std::string normalizedFilePath(const char *path);
    // Shared pre-destroy boundary for every tab deletion path. It never
    // dereferences the outgoing editor: its style ranges die with its page.
    void detachTabBars();
    // Invalidate a tab's Lua liveness token before erase/delete.
    void retireTabLiveness(Tab &tab);
    // Original-document identity for Lua runs and nested event pumps.
    // `generation` changes on every add/erase; a captured Document* and
    // buffer pointer are only safe to compare while the shared alive token
    // and generation still identify the same live Tab slot.
    struct LuaDocumentGuard {
        std::shared_ptr<std::atomic<bool>> windowAlive;
        unsigned long long generation = 0;
        const Document *doc = nullptr;
        const Fl_Text_Buffer *buffer = nullptr;
        // Revision at script start. A nested ui.wait must not overwrite edits
        // the user made while the script was suspended, even if tab identity
        // and the active index stayed unchanged.
        unsigned long long contentRev = 0;
        // Set when close/replace detaches this exact tab, before any object
        // deletion. Unlike comparing raw pointers after a generation change,
        // reading this shared token does not dereference the old Document.
        std::shared_ptr<std::atomic<bool>> tabAlive =
            std::make_shared<std::atomic<bool>>(true);
    };
    LuaDocumentGuard captureLuaDocumentGuard(const Tab &tab) const;
    bool validateLuaDocumentGuard(const LuaDocumentGuard &guard,
                                  std::string *why) const;
    // Advance only the revision baseline after this same Lua run successfully
    // called doc.apply_edit/replace_all. Identity/edit-lock checks remain.
    void noteLuaHostDocumentWrite(LuaDocumentGuard &guard) const;
    unsigned long long m_tabGeneration = 0;
    int  addTab(Document *doc, const char *label);
    void switchToTab(int index);
    int  activeTabIndex() const;
    Tab *activeTab();
    void updateTabLabel(int index);
    void scheduleDraftSave();
    void saveUnnamedDrafts();
    bool retireDraft(Tab &tab);
    static void draftSaveCb(void *data);
    // 首次出现未落盘草稿的时刻（GetTickCount64 秒）；连续输入会不断顺延
    // 2s 防抖，用它把陈旧窗口封顶，避免草稿在长时间打字期间一直停在旧版本。
    double m_draftPendingSince = 0.0;
    // 已排入"强制收尾"0.2s 定时器：陈旧上限到期后，后续按键只补 pending
    // 标记而不再 remove+add 定时器，否则按住键的 31ms 重复会饿死 0.2s 收尾。
    bool m_draftForceFlushPending = false;

    // State updates
    void updateTitle();
    void updateStatusBar();


    // If `enc` cannot represent the current buffer, offer to save as UTF-8
    // instead of writing '?' substitutions. Returns false when the user
    // cancels (or the buffer is not valid UTF-8 either, so no fallback can
    // help). On success, `enc` may be changed to Encoding::UTF8.
    bool resolveLossyEncoding(Document *doc, Encoding &enc);

    // Offer to save every dirty document before an action that kills this
    // process (self-update). Returns true when it is safe to continue:
    // nothing dirty, or the user saved everything. Returns false when the
    // user cancelled or a save failed, so the caller must abort. Public
    // because the update flow lives in free functions, not in MainWindow.
    bool confirmUnsavedBeforeUpdate();

    // Zoom helpers
    void setFontSize(int size);
    int  fontSize() const;

    // Find helpers
    void showFindBar(bool withReplace);
    void showGoToBar();

    // Recalculate line number column width based on the buffer's line
    // count. Called when files are opened, line numbers are toggled,
    // settings are applied, or the buffer is modified. Only updates
    // when the number of digits changes to avoid unnecessary redraws.
    void updateLinenumberWidth();

    // Style an Fl_File_Chooser with the current scheme + colors.

    // One-shot status bar refresh callback. We use Fl::add_timeout()
    // instead of Fl::add_idle() because timeouts fire exactly once and
    // don't need to be removed manually - this avoids idle-handler
    // leaks that would otherwise pile up on every key/mouse event.
    static void statusUpdateCb(void *data);

    // Cursor blink callback. Re-arms itself on each tick (~500ms) and
    // toggles the active editor's cursor visibility. Only the focused
    // editor's cursor is blinked to avoid waking hidden editors.
    static void cursorBlinkCb(void *data);
    static void autoSaveCb(void *data);
    int  m_autoSaveArmedInterval = -1;  // -1 = uninitialized; 0 = disabled
    bool m_cursorVisible;   // tracks the blink phase so we can re-apply it
                            // when switching tabs (newly-shown editor
                            // should start with a visible cursor)

    // Apply settings from Config to all open editors (called after the
    // settings dialog closes).
    void applySettings(class Config &cfg);

    // Re-read every setting from Config and update the UI to match.
    // Called by the file-change watcher when settings.ini is modified
    // by another Pecia process.
    void syncFromConfig();
    void scheduleAutoSave();
    // Surface a failed settings transaction in the status bar/op log.
    void reportConfigSaveFailure();

    // Reload the theme preset from m_cfg and re-colour the whole window
    // (chrome, menus, status bar, tabs and every open editor). Called by
    // cbSetTheme and after a settings.ini-driven theme change.
    void applyThemeColors();

    // Hover tooltips (FLTK Fl_Tooltip) follow the theme as well. Static:
    // the constructor applies it before the first applyThemeColors() call,
    // which only runs on theme switch / settings reload.
    static void applyTooltipTheme(const ThemeColors &tc, int uiFontSize);

    void refreshAll();
    void applyShortcutChanges();

    // Persisted scheme
    void applyScheme(const char *name);

    // Sync title bar state (tab data, maximized, pinned, etc.) and redraw.
    void syncTitleBar();

    // Re-translate every menu item label using the currently-loaded
    // I18n table. Called at startup and whenever the user picks a new
    // language from the Language submenu. Non-toggle items get the
    // standard 4-space leading indent so they align with toggle items'
    // checkbox slot; toggle items have no indent (matching g_menu).
    void applyLanguageToMenu();

    // Re-read every theme file's `name.<lang>` for the current UI language
    // and update the dynamic View > Theme submenu labels in place. The
    // submenu is built once from FL_SUBMENU_POINTER, so applyLanguageToMenu()
    // cannot reach it; call this whenever I18n::load() switches language.
    void refreshThemeMenuLabels();

    // One-time mapping of each localizable menu item to its I18n key,
    // captured while the menu is still in its original English form so
    // find_item() can locate every entry by its English path. After
    // this runs, applyLanguageToMenu() can re-translate labels at any
    // time without needing the (now translated) paths to find items.
    void buildMenuKeys();

    // Mapping table populated by buildMenuKeys() and consumed by
    // applyLanguageToMenu(). Each entry pins a pointer to a menu item
    // together with the I18n key used to translate its label. defShortcut
    // captures the item's BUILT-IN shortcut (from g_menu, before
    // applyShortcuts() applied any user config) so the Shortcuts dialog
    // can offer "Restore Defaults" with the real factory values.
    struct MenuKeyEntry {
        Fl_Menu_Item *item;
        const char   *key;
        bool          isTopLevel;  // true for menu bar entries (File, Edit, ...)
        int           defShortcut; // factory shortcut (key|mods), pre-config
    };
    std::vector<MenuKeyEntry> m_menuKeys;

    // Backing storage for translated menu labels. applyLanguageToMenu()
    // rewrites this vector on every call, then points each
    // Fl_Menu_Item::text at the c_str() of the corresponding entry.
    // The vector is reserve()d up front so push_back doesn't relocate
    // its std::string elements - that keeps the c_str() pointers
    // obtained in the second pass stable until the next call.
    std::vector<std::string> m_menuTexts;

    // Deferred language switch. When the user picks a new language from
    // the Language submenu we don't immediately call I18n::load + apply
    // - FLTK's pulldown menu window may still be holding pointers into
    // our menu items and rewriting their text mid-pulldown crashes the
    // app. Instead cbSetLanguage stashes the requested code here and
    // arms s_applyLangDeferred via Fl::add_timeout(0.0, ...) so the
    // work runs on the next event loop tick, after FLTK has fully
    // torn down the menu window.
    const char *m_pendingLangCode = nullptr;
    static void s_applyLangDeferred(void *data);

    // Deferred theme switch (mirrors the language pattern): the preset is
    // stashed and applied on the next event-loop tick via the static
    // callback, so FLTK has fully torn down the pulldown menu first.
    std::string m_pendingTheme;
    static void s_applyThemeDeferred(void *data);

    // Old #11: settings.ini changes arrive through Config::awakeChange while
    // a pulldown menu may still be in its modal FLTK loop. Rebuilding menu
    // labels / the script bar there invalidates item text pointers that the
    // open menu is holding. Coalesce watcher notifications and run
    // syncFromConfig once no menu/modal grab is active.
    bool m_configSyncScheduled = false;
    static void s_configSyncDeferred(void *data);

    // Deferred line-number width refresh (named callback so it can be
    // removed in the destructor; an anonymous lambda timeout would fire on
    // a destroyed 'this' if the window closes within the 0.0s window).
    static void s_updateLinenumberWidthCb(void *data);

private:
    static void finishStandaloneExportCb(void *data);
    // Helper used by handle() to dispatch global shortcuts before FLTK
    // sends them to whichever widget has focus.
    int dispatchShortcut(int key, int state);
    int buildContextMenu(Fl_Menu_Item *out, int cap, bool readOnly,
                         std::vector<const Fl_Menu_Item *> *sources) const;
    void dispatchContextMenuSelection(const Fl_Menu_Item *hit,
                                      const Fl_Menu_Item *source);

    // One-shot timeout that re-applies WS_EX_APPWINDOW after the window
    // is shown (border(0) strips it, which hides the app from the
    // taskbar on Windows).
    static void fixTaskbarCb(void *data);

    // Pending geometry to apply at the end of fixTaskbarCb (see
    // setRestoreGeometry). m_hasRestoreGeom gates the whole thing.
    bool m_hasRestoreGeom = false;
    int  m_restoreGeomX = 0, m_restoreGeomY = 0;
    bool m_restoreGeomMax = false;

    // True when startup re-maximized the window (it was closed maximized).
    // The first un-maximize then goes to the 800x600 "floor" size, centered,
    // instead of the remembered normal rect - this is the fallback the user
    // means by "托底". Cleared after that first restore.
    bool m_startedMaximized = false;

    // Native OLE drop target (PeciaDropTarget*) for file drag&drop.
    // Stored as void* to avoid exposing COM interfaces in the header.
    void *m_dropTarget = nullptr;
    // The "100% zoom" reference font size, captured once at startup from
    // Config::getFont(). The status bar's zoom percentage is computed as
    // (current_textsize * 100) / m_baseFontSize. Zoom operations (Ctrl+/-,
    // Ctrl+wheel) modify the editor's textsize() but NOT this value, so a
    // saved size of 14 from a previous session still displays as 100%
    // (since m_baseFontSize would also be 14 in that case).
    int  m_baseFontSize = 13;
    // Current editor text size (zoom-aware). Seeds from the persisted
    // editor_zoom_size on startup; setFontSize() keeps it in sync so
    // addTab() applies the live zoom to newly opened tabs.
    int  m_editorFontSize = 13;
    pecia::DraftStore m_draftStore;

    // Render a status notice in the CURRENT UI language. The notice keeps
    // its i18n key (see StatusNotice), so this is where the wording is
    // decided - and it is re-run on every repaint, which is what makes a
    // language switch re-render the notice instead of leaving the old
    // language's text on screen.
    std::string renderNotice(const StatusNotice &n) const;
};
