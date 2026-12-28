// test_mainwindow_smoke.cpp - assembly-level smoke test for the REAL main window.
//
// Why this exists
// ---------------
// Until 2026-10-23 the main window was not compiled into a single test: all
// eleven ui/MainWindow_*.cpp files, ui/MenuTable.cpp and ui/SidePanel.cpp had
// zero automated coverage. The other UI smoke test covers the dialogs only, so
// "menu / tabs / side panel / preview split are wired correctly" rested
// entirely on manual clicking.
//
// This target links the SAME sources Pecia.exe links (everything except
// main.cpp), so what it constructs is the product, not a lookalike: the custom
// frame, the native subclass chain, the shadow, the tab bar, the side panel,
// the preview pane, the status bar, and the menu table.
//
// What it proves: the window assembles, shows, lays out, survives every
// show/hide style toggle, can clone the view context menu, and can create and
// close a tab - without faulting. An access violation aborts the process, so
// reaching the end is itself the assertion.
//
// What it does NOT prove: pixels. Nothing here compares rendered output; the
// layout/paint contracts live in the per-module gates (vscroll_geom,
// vscroll_reach, export_e2e, match_highlight).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "test_assert.h"
#include "core/HostOps.h"
#include <map>

#include "core/Config.h"
#include "core/DraftStore.h"
#include "core/I18n.h"
#include "core/OpLog.h"
#include "core/Theme.h"
#include "ui/Layout.h"
#include "ui/MainWindow.h"
#include "ui/ShortcutDialog.h"
#include "editor/Document.h"
#include "editor/Editor.h"
#include "ui/SidePanel.h"
#include "ui/TitleBar.h"
#include "AIChat/AIChatPane.h"
#include "AIChat/AiChatLog.h"
#include "ui/SmokeTest.h"
#include "ui/ScriptDialogs.h"
#include "script/ScriptManager.h"
#include "mdview/container.h"
#include "mdview/image_export.h"
#include "mdview/preview_panel.h"

#include <FL/Fl.H>
#include <FL/Fl_Image_Surface.H>
#include <FL/Fl_Menu_Bar.H>
#include <FL/Fl_Output.H>
#include <FL/Fl_Text_Editor.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <vector>
#include <FL/Fl_Menu_Item.H>
#include <FL/Fl_Preferences.H>
#include <FL/Fl_RGB_Image.H>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace fs = std::filesystem;
static fs::path g_smokeRoot;

// Nested test cases temporarily change keys in the shared scratch config.
// Snapshot those two files and restore them on scope exit so one case cannot
// silently change the next case's inputs.
class ScopedConfigBackup {
public:
    ScopedConfigBackup() {
        if (g_smokeRoot.empty()) return;
        m_dir = g_smokeRoot;
        for (const char *n : {"settings.ini", "recent file.ini"}) {
            const fs::path p = m_dir / n;
            std::error_code ec;
            if (!fs::exists(p, ec)) continue;
            std::ifstream in(p, std::ios::binary);
            if (!in) continue;
            std::string data((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
            m_saved.push_back({p, data});
        }
    }
    ~ScopedConfigBackup() { restoreNow(); }
    void restoreNow() {
        std::error_code ec;
        for (const auto &kv : m_saved) {
            std::ofstream out(kv.first, std::ios::binary | std::ios::trunc);
            if (out) out.write(kv.second.data(), (std::streamsize)kv.second.size());
        }
        m_saved.clear();
    }

    // Force a key in the scratch settings.ini shared by this test process.
    //
    // A leftover value from an earlier case would otherwise silently change
    // what the next case asserts.
    // multi_tab=1 in particular: newFile() then ADDS a tab instead of
    // replacing the current one, so "close the last tab -> the window
    // hides" no longer holds and the test fails for reasons that have
    // nothing to do with the code under test. Pin the value the test
    // needs; the destructor restores the original file.
    void forceSetting(const char *key, const char *value) {
        const fs::path p = m_dir / "settings.ini";
        std::string data;
        {
            std::ifstream in(p, std::ios::binary);
            if (!in) {
                // No settings.ini yet: create a minimal one WITH the [Settings]
                // section header — without it Config's parser sees no section
                // and treats the key as missing, overwriting it with a default.
                std::ofstream out(p, std::ios::binary | std::ios::trunc);
                out << "[Settings]\n" << key << "=" << value << "\n";
                return;
            }
            data.assign((std::istreambuf_iterator<char>(in)),
                        std::istreambuf_iterator<char>());
        }
        const std::string k = std::string(key) + "=";
        bool replaced = false;
        std::string out;
        out.reserve(data.size() + 64);
        size_t pos = 0;
        while (pos <= data.size()) {
            size_t eol = data.find('\n', pos);
            if (eol == std::string::npos) eol = data.size();
            const std::string line = data.substr(pos, eol - pos);
            if (line.rfind(k, 0) == 0) {
                out += k + value + "\n";
                replaced = true;
            } else {
                out += line;
                if (eol < data.size()) out += "\n";
            }
            if (eol >= data.size()) break;
            pos = eol + 1;
        }
        if (!replaced) {
            if (!out.empty() && out.back() != '\n') out += "\n";
            out += k + value + "\n";
        }
        std::ofstream o(p, std::ios::binary | std::ios::trunc);
        if (o) o << out;
    }

private:
    fs::path m_dir;
    std::vector<std::pair<fs::path, std::string>> m_saved;
};

static fs::path luaDraftFilePath() {
    wchar_t exePath[32768];
    const DWORD n = GetModuleFileNameW(
        nullptr, exePath, sizeof(exePath) / sizeof(exePath[0]));
    if (n == 0 || n >= sizeof(exePath) / sizeof(exePath[0])) return {};
    return fs::path(exePath).parent_path() / "script.last.txt";
}

// console.set persists the draft to script.last.txt next to the exe. Restore
// the file's existence and exact bytes on exit: calling console.set("") when
// no draft file existed would leave a 0-byte residue behind.
class ScopedLuaDraftFile {
public:
    ScopedLuaDraftFile(HostRegistry &registry, const std::string &text)
        : m_registry(registry), m_path(luaDraftFilePath()), m_text(text) {
        if (m_path.empty()) return;
        std::error_code ec;
        m_existed = fs::exists(m_path, ec);
        if (m_existed) {
            std::ifstream in(m_path, std::ios::binary);
            if (in) {
                m_bytes.assign((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
            }
        }
    }
    ~ScopedLuaDraftFile() {
        std::error_code ec;
        if (m_existed) {
            std::map<std::string, OpValue> args;
            args["code"] = OpValue::makeStr(m_text);
            m_registry.dispatch("console.set", args);
            std::ofstream out(m_path, std::ios::binary | std::ios::trunc);
            if (out) out.write(m_bytes.data(), (std::streamsize)m_bytes.size());
        } else {
            fs::remove(m_path, ec);
        }
    }

private:
    HostRegistry &m_registry;
    fs::path m_path;
    std::string m_text;
    std::string m_bytes;
    bool m_existed = false;
};

class SmokeMainWindow : public MainWindow {
public:
    SmokeMainWindow(int w, int h, const char *title, fs::path draftRoot = {})
        : MainWindow(w, h, title,
                     draftRoot.empty() ? g_smokeRoot / "pecia-drafts" : std::move(draftRoot),
                     g_smokeRoot, g_smokeRoot / "temp",
                     (g_smokeRoot / "ai_chat.txt").wstring()) {}
};

struct MainWindowSmokeAccess {
    static Editor *activeEditor(MainWindow &w) {
        MainWindow::Tab *tab = w.activeTab();
        return tab ? tab->editor : nullptr;
    }
    static void applyShortcuts(MainWindow &w) { w.applyShortcuts(); }
    static std::vector<ShortcutDialogRow> shortcutRows(MainWindow &w) {
        return w.buildShortcutRows();
    }
    static void syncPreviewMenu(MainWindow &w) { w.syncPreviewMenu(); }
    static void runScrollSync(MainWindow &w) { MainWindow::scrollSyncCb(&w); }
    static const std::string &previewDir(MainWindow &w) { return w.m_previewDir; }
    static Fl_Menu_Item *menuItem(MainWindow &w, const char *key) {
        for (const MainWindow::MenuKeyEntry &entry : w.m_menuKeys)
            if (entry.key && std::strcmp(entry.key, key) == 0) return entry.item;
        return nullptr;
    }
    static int buildContextMenu(MainWindow &w, Fl_Menu_Item *out, int cap,
                                bool readOnly,
                                std::vector<const Fl_Menu_Item *> *sources) {
        return w.buildContextMenu(out, cap, readOnly, sources);
    }
    static void selectContextMenuItem(MainWindow &w, const Fl_Menu_Item *hit,
                                      const Fl_Menu_Item *source) {
        w.dispatchContextMenuSelection(hit, source);
    }
    static void syncAutoRefreshMenu(MainWindow &w) { w.syncAutoRefreshMenu(); }
    static void restoreScrollSync(MainWindow &w, bool on) {
        w.m_scrollSyncEnabled = on;
        if (on) w.startScrollSync();
        else w.stopScrollSync();
        w.m_cfg->setPreviewScrollSync(on);
    }
    static void applyShortcutChanges(MainWindow &w) { w.applyShortcutChanges(); }
    static int tabCount(MainWindow &w) { return (int)w.m_tabsList.size(); }
    static int addTab(MainWindow &w, Document *doc, const char *label) {
        return w.addTab(doc, label);
    }
    static void switchToTab(MainWindow &w, int index) { w.switchToTab(index); }
    static MainWindow::LuaDocumentGuard luaGuard(MainWindow &w) {
        return w.captureLuaDocumentGuard(*w.activeTab());
    }
    static bool validLuaGuard(MainWindow &w,
                              const MainWindow::LuaDocumentGuard &g,
                              std::string *why = nullptr) {
        return w.validateLuaDocumentGuard(g, why);
    }
    static bool detachExtraTabs(MainWindow &w) {
        return w.detachExtraTabsToNewWindows();
    }
    static void windowClose(MainWindow &w) { MainWindow::cbWindowClose(nullptr, &w); }
    static void quoteToAiChat(MainWindow &w, const std::string &text) {
        w.quoteToAiChat(text);
    }
};

// Pump the event loop briefly so the 0-second startup timers (firstFrameFixCb /
// fixTaskbarCb, which finish the frame + shadow hand-off) actually run. Using
// Fl::wait with a small timeout keeps the test headless-ish: no user input.
static void settle(double seconds = 0.05) { Fl::wait(seconds); }

static void settleElapsed(double seconds)
{
    // Fl::wait(timeout) pumps once on Windows rather than waiting for the timeout.
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < deadline)
        Fl::wait(0.05);
}

static void test_mainwindow_runtime_paths_are_isolated()
{
    const fs::path scratch = fs::temp_directory_path() /
        ("pecia-smoke-paths-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    std::error_code ec;
    fs::create_directories(scratch, ec);
    CHECK(!ec);

    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    const fs::path realSettings = fs::path(exe).parent_path() / "settings.ini";
    const bool realSettingsExists = fs::exists(realSettings, ec);
    CHECK(!ec);
    fs::file_time_type realSettingsTime{};
    std::string realSettingsContent;
    if (realSettingsExists) {
        realSettingsTime = fs::last_write_time(realSettings, ec);
        CHECK(!ec);
        std::ifstream in(realSettings, std::ios::binary);
        realSettingsContent.assign((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
        CHECK(in);
    }

    {
        MainWindow w(800, 600, "smoke-runtime-paths", scratch / "pecia-drafts", scratch,
                     scratch / "temp", (scratch / "ai_chat.txt").wstring());
        w.show();
        w.newFile();
        CHECK(w.insertAiText("# Isolated runtime paths\n\nBody.\n"));
        MainWindow::cbTogglePreviewOnly(&w, &w);
        MainWindow::cbAIChat(&w, &w);
        settle(0.2);

        CHECK(fs::exists(scratch / "settings.ini", ec));
        CHECK(!ec);
        CHECK(w.m_aiChat != nullptr);
        if (w.m_aiChat)
            CHECK(w.m_aiChat->logPath() == (scratch / "ai_chat.txt").wstring());
        CHECK(w.sendToAiChat("isolated chat send", nullptr));
        CHECK(fs::exists(scratch / "ai_chat.txt", ec));
        CHECK(!ec);
        CHECK(!fs::exists(g_smokeRoot / "wrong-ai-chat.txt", ec));
        CHECK(!ec);
        const std::string &previewDir = MainWindowSmokeAccess::previewDir(w);
        CHECK(previewDir.rfind((scratch / "temp").string(), 0) == 0);
        if (realSettingsExists) {
            CHECK(fs::last_write_time(realSettings, ec) == realSettingsTime);
            CHECK(!ec);
            std::ifstream after(realSettings, std::ios::binary);
            const std::string afterContent((std::istreambuf_iterator<char>(after)),
                                             std::istreambuf_iterator<char>());
            CHECK(after);
            CHECK(afterContent == realSettingsContent);
        } else {
            CHECK(!fs::exists(realSettings, ec));
            CHECK(!ec);
        }
        w.hide();
    }
    fs::remove_all(scratch, ec);
}

// ---------------------------------------------------------------------------
// m025 gate: a window that dies with its preview OPEN must take the panel
// down with it. PreviewPanel owns its view as a CHILD OF THE WINDOW and arms a
// 30 ms pump timer pointing at itself; if only the window is destroyed, FLTK
// frees the widget, the panel survives with the timer armed, and the next tick
// runs pump() -> Fl_Widget::damage() on freed memory. That fault surfaces in
// whichever event loop happens to run next - it is how this gate died several
// windows after the preview tests (2026-11-26, backtraced with a VEH + map).
// ---------------------------------------------------------------------------
static void test_preview_panel_dies_with_window()
{
    std::fprintf(stderr, "[gate] preview_teardown\n");
    {
        SmokeMainWindow w(800, 600, "smoke-preview-teardown");
        w.show();
        settle();
        CHECK(w.insertAiText("# Teardown sample\n\nBody text.\n"));
        MainWindow::cbTogglePreviewOnly(&w, &w);   // 仅预览打开，且刻意不退出
        settle(0.2);                               // 渲染发生、pump 定时器挂起
    }
    // 面板若还活着，它的 30ms 泵就落在这几次事件循环里。
    for (int i = 0; i < 6; ++i) Fl::wait(0.1);
    SmokeMainWindow after(640, 480, "smoke-after-teardown");
    after.show();
    settle(0.2);
    CHECK(after.visible());
}

// ---------------------------------------------------------------------------
// m039 gate: the preview column and the AI column are INDEPENDENT.
//
// The user asked for "one more column, like the Markdown preview". An earlier
// attempt made the two share one slot behind a switcher tab, which is a
// different product: opening the preview threw away the conversation. This
// gate is the shape the correction has to keep:
//   - both flags can be true at once, and neither entry point clears the
//     other (that is exactly what the red proofs below pin);
//   - three rects side by side, in order, without overlap, with the chat
//     never narrower than its own button row;
//   - the pane's children stay inside the pane - it is a CHILD of the window,
//     so its coordinates are absolute (the first version painted the
//     conversation over the editor and every outer rect check stayed green);
//   - the wheel belongs to whichever column is under the pointer.
// ---------------------------------------------------------------------------
// The status bar's text, read through the window's own accessor. The old
// version hunted the widget tree for the English word "Size"; the bar is
// localized, so a content-sniffing lookup only ever worked in one language.
static std::string statusLine(MainWindow *w)
{
    return w ? w->statusBarText() : std::string();
}

static void test_columns_independent()
{
    std::fprintf(stderr, "[gate] columns\n");
    std::string md = "# Column sample\n\n";
    for (int i = 1; i <= 60; ++i)
        md += "## Section " + std::to_string(i) + "\n\nBody text.\n\n";
    SmokeMainWindow w(1200, 700, "smoke-columns");
    w.show();
    settle();
    CHECK(w.insertAiText(md));
    settle(0.2);

    std::fprintf(stderr, "c.1\n");
    // 1. Nothing open: neither the pane nor the second bar was paid for.
    CHECK(!w.m_aiChat);
    CHECK(!w.m_aiDivider);
    CHECK(!w.m_aiChatDocked);

    std::fprintf(stderr, "c.2\n");
    // 2. View > AI Chat alone: a pane inside this window, not a second HWND.
    MainWindow::cbAIChat(&w, &w);
    settle();
    CHECK(w.m_aiChatDocked);
    CHECK(!w.previewColumnOn());
    CHECK(w.m_aiChat && w.m_aiChat->visible());
    CHECK(w.m_aiChat->window() == static_cast<Fl_Window *>(&w));
    CHECK(w.m_aiChat->x() > 0);
    CHECK(w.m_aiChat->w() >= w.m_aiChat->minRowWidth());
    CHECK(w.m_aiChat->h() > 100);
    // no seam without a preview beside it
    CHECK(!w.m_aiDivider->visible());

    // 2b. m040: the button row is exactly two buttons - no attach checkbox,
    //     no API entry, no To-Document entry - and they do not run into each
    //     other. The column floor is derived from this row, so a silent third
    //     button here would be clipped by the column instead of noticed.
    {
        std::vector<Fl_Widget *> btns;
        int checkboxes = 0;
        for (int i = 0; i < w.m_aiChat->children(); ++i) {
            Fl_Widget *kid = w.m_aiChat->child(i);
            if (!kid) continue;
            if (dynamic_cast<Fl_Check_Button *>(kid)) ++checkboxes;
            else if (dynamic_cast<Fl_Button *>(kid)) btns.push_back(kid);
        }
        int overlap = 0;
        for (size_t a = 0; a < btns.size(); ++a)
            for (size_t b = a + 1; b < btns.size(); ++b)
                if (btns[a]->x() < btns[b]->x() + btns[b]->w()
                    && btns[b]->x() < btns[a]->x() + btns[a]->w()) ++overlap;
        CHECK(checkboxes == 0);
        CHECK((int)btns.size() == 2);
        CHECK(overlap == 0);
        std::fprintf(stderr, "chat row: buttons=%d minRow=%d colW=%d\n",
                     (int)btns.size(), w.m_aiChat->minRowWidth(), w.m_aiChat->w());
    }
    // the pane owns its own rectangle (absolute coordinates, see above)
    {
        int outside = 0;
        for (int i = 0; i < w.m_aiChat->children(); ++i) {
            Fl_Widget *kid = w.m_aiChat->child(i);
            if (!kid) continue;
            if (kid->x() < w.m_aiChat->x() || kid->y() < w.m_aiChat->y()
                || kid->x() + kid->w() > w.m_aiChat->x() + w.m_aiChat->w()
                || kid->y() + kid->h() > w.m_aiChat->y() + w.m_aiChat->h()) ++outside;
        }
        CHECK(outside == 0);
    }
    const int aiAloneW = w.m_aiChat->w();

    std::fprintf(stderr, "c.3\n");
    // 3. View > Markdown Preview joins - it must NOT displace the chat.
    MainWindow::cbTogglePreview(&w, &w);
    settle(0.3);
    CHECK(w.previewColumnOn());
    CHECK(w.m_aiChatDocked);
    CHECK(w.m_aiChat->visible());
    PreviewPanel *panel = w.previewPanel();
    CHECK(panel && panel->view() && panel->view()->visible());

    std::fprintf(stderr, "c.4\n");
    // 4. Three rects, in order, no overlap, chat keeps its button row.
    Fl_Tabs *tabs = nullptr;
    for (int i = 0; i < w.children(); ++i)
        if ((tabs = dynamic_cast<Fl_Tabs *>(w.child(i)))) break;
    CHECK(tabs != nullptr);
    const int edRight  = tabs ? tabs->x() + tabs->w() : 0;
    const int prevLeft = panel->view()->x();
    const int prevRight = prevLeft + panel->view()->w();
    const int aiLeft   = w.m_aiChat->x();
    CHECK(tabs && tabs->visible());
    CHECK(edRight <= prevLeft);
    CHECK(prevRight <= aiLeft);
    CHECK(w.m_aiChat->x() + w.m_aiChat->w() <= w.w());
    CHECK(w.m_aiChat->w() >= w.m_aiChat->minRowWidth());
    CHECK(w.m_aiChat->w() < aiAloneW);          // the preview took its share
    CHECK(w.m_aiDivider->visible());            // the seam between them
    CHECK(w.m_aiDivider->x() + kDividerW == aiLeft);

    std::fprintf(stderr, "c.5\n");
    // 5. Closing the preview leaves the conversation up (the core of m039).
    MainWindow::cbTogglePreview(&w, &w);
    settle(0.3);
    CHECK(!w.previewColumnOn());
    CHECK(w.m_aiChatDocked);
    CHECK(w.m_aiChat->visible());
    CHECK(w.m_aiChat->w() == aiAloneW);
    CHECK(!w.m_aiDivider->visible());
    // The panel dies with the column (deferred tick): the pointer above is
    // dangling from here on, so every reopen re-reads it from the window.
    panel = w.previewPanel();

    std::fprintf(stderr, "c.6\n");
    // 6. And the other way: closing the chat must leave the preview alone.
    MainWindow::cbAIChat(&w, &w);                 // chat off
    MainWindow::cbTogglePreview(&w, &w);          // preview on
    settle(0.3);
    CHECK(!w.m_aiChatDocked);
    CHECK(w.previewColumnOn());
    panel = w.previewPanel();
    CHECK(panel && panel->view()->visible());
    CHECK(!w.m_aiChat->visible());
    MainWindow::cbAIChat(&w, &w);                 // chat back, both up
    settle();
    CHECK(w.m_aiChatDocked && w.previewColumnOn());
    CHECK(panel && panel->view()->visible());

    std::fprintf(stderr, "c.7\n");
    // 7. ai.send is an idempotent open, never the menu's toggle.
    w.showAIChat();
    settle();
    w.showAIChat();
    settle();
    CHECK(w.m_aiChatDocked);
    CHECK(w.m_aiChat->visible());

    std::fprintf(stderr, "c.8\n");
    // 8. The second bar drags the preview|AI seam, not the editor.
    {
        const int aiBefore = w.m_aiChat->w();
        const int prevBefore = panel->view()->w();
        w.m_aiDivider->onDrag(0.90f);             // AI column wider
        settle();
        CHECK(w.m_aiChat->w() > aiBefore);
        CHECK(panel->view()->w() < prevBefore);
        w.m_aiDivider->onDrag(0.20f);             // and back
        settle();
        CHECK(w.m_aiChat->w() < aiBefore + 4);
    }

    std::fprintf(stderr, "c.9\n");
    // 9. The wheel scrolls the column under the pointer, not the other one.
    {
        // c.6 deliberately toggles preview off and on; the off branch may
        // destroy and recreate the panel via a deferred timeout. Always use
        // the CURRENT panel here instead of the pointer cached before that
        // sequence (an old pointer can report content=0 after destruction).
        settle(0.1);
        panel = w.previewPanel();
        CHECK(panel != nullptr);
        if (!panel || !panel->view()) { w.hide(); return; }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while ((!panel->hasContent() || panel->view()->content_height() <= panel->view()->h())
               && std::chrono::steady_clock::now() < deadline)
            Fl::wait(0.02);
        const bool scrollable = panel->hasContent()
                             && panel->view()->content_height() > panel->view()->h();
        CHECK(scrollable);
        std::fprintf(stderr, "wheel ready: content=%d height=%d viewport=%d\n",
                     panel->hasContent() ? 1 : 0,
                     panel->view()->content_height(), panel->view()->h());
        if (scrollable) {
            const int beforePrev = panel->view()->scroll_y();
            const int aiMid = w.m_aiChat->x() + w.m_aiChat->w() / 2;
            const int prevMid = panel->view()->x() + panel->view()->w() / 2;
            Fl::e_dy = 3;
            Fl::e_x = aiMid;
            Fl::e_y = w.m_aiChat->y() + 40;
            Fl::e_state = 0;
            static_cast<Fl_Widget *>(&w)->handle(FL_MOUSEWHEEL);
            settle();
            const int afterChat = panel->view()->scroll_y();
            CHECK(afterChat == beforePrev);                  // chat, not preview

            Fl::e_x = prevMid;                               // over the preview
            static_cast<Fl_Widget *>(&w)->handle(FL_MOUSEWHEEL);
            settle();
            const int afterPrev = panel->view()->scroll_y();
            CHECK(afterPrev > beforePrev);
            std::fprintf(stderr, "wheel band: prev=%d chatX=%d prevX=%d afterChat=%d afterPrev=%d\n",
                         beforePrev, aiMid, prevMid, afterChat, afterPrev);
            Fl::e_dy = 0;
        }
    }

    std::fprintf(stderr, "c.10\n");
    // 10. The request timer reads in the status line (the strip is gone).
    {
        // The elapsed seconds go through the language file, so the gate
        // asks for the LOCALIZED rendering instead of a hardcoded "AI 7s".
        const std::string aiSeg = I18n::format("status.ai_elapsed", 7LL);
        w.m_aiChatElapsed = 7;
        w.updateStatusBar();
        CHECK(statusLine(&w).find(aiSeg) != std::string::npos);
        w.m_aiChatElapsed = -1;
        w.updateStatusBar();
        CHECK(statusLine(&w).find(aiSeg) == std::string::npos);
    }

    std::fprintf(stderr, "c.11\n");
    // 11. A narrow window keeps the floors instead of overlapping.
    w.size(760, 700);
    settle();
    CHECK(w.m_aiChat->w() >= w.m_aiChat->minRowWidth());
    CHECK(panel->view()->w() >= 160);
    CHECK(tabs->w() >= (int)((w.w() - tabs->x()) * 0.20f) - 2);
    CHECK(w.m_aiChat->x() + w.m_aiChat->w() <= w.w());
    CHECK(panel->view()->x() + panel->view()->w() <= w.m_aiChat->x());

    // 12. Squeezed to the limit, the chat column still fits its own row:
    //     the floor is measured, so the editor yields before a button is
    //     pushed out of the pane (red proof K: aiMin = 1 makes this red).
    w.size(420, 700);
    settle();
    {
        int outside = 0;
        for (int k = 0; k < w.m_aiChat->children(); ++k) {
            Fl_Widget *kid = w.m_aiChat->child(k);
            if (!kid) continue;
            if (kid->x() < w.m_aiChat->x() || kid->x() + kid->w() > w.m_aiChat->x() + w.m_aiChat->w())
                ++outside;
        }
        CHECK(outside == 0);
        CHECK(w.m_aiChat->w() >= w.m_aiChat->minRowWidth());
        std::fprintf(stderr, "squeeze: w=%d colW=%d minRow=%d tabs=%d,%d prev=%d,%d chat=%d,%d\n",
                     w.w(), w.m_aiChat->w(), w.m_aiChat->minRowWidth(),
                     tabs->x(), tabs->w(), panel->view()->x(), panel->view()->w(),
                     w.m_aiChat->x(), w.m_aiChat->w());
    }

    w.hide();
    settle(0.2);
}

// ---------------------------------------------------------------------------
// A5 gate: editing a big document must not blank the preview.
//
// Symptom (found 2026-10-23, docs/STRESS_TEST_PLAN.md A5): open a 5 MB
// Markdown file, turn on the preview, scroll the preview to the middle, then
// type ONE character in the editor. The preview panel goes BLANK -- pure
// white, no text, no "Rendering..." hint -- and stays blank for many
// seconds. Scrolling or another edit brings it back.
//
// It is a SILENT failure: no crash, no exception, no error message. The user
// sees an empty white box and cannot tell whether the program froze or the
// document is broken.
//
// What is asserted (the chain's contract, not internals):
//   1. after re-rendering an edited big document the preview still has
//      content and a usable height;
//   2. the scroll position survived the refresh (typing one character must
//      not throw the user back to the top);
//   3. the panel ACTUALLY PAINTS. "has_content() is true" was not enough on
//      its own: the block table can be active while every visible block
//      failed to lay out, and then draw() paints the white background and
//      nothing else -- exactly the blank panel the user saw.
//
// The document only has to exceed the chunk threshold (the virtualized
// path, where the bug lives); its exact size is irrelevant to the failure.
// ---------------------------------------------------------------------------
static void test_preview_edit_refresh()
{
    // Build a document whose HTML comfortably exceeds the chunk threshold
    // (256 KB of HTML -> the virtualized path, where the bug lives). The
    // structure mirrors the real stress sample: headings, paragraphs, a
    // table, a code fence, a list and a long unbreakable token.
    std::string md;
    md.reserve(1400 * 900);
    md += "# Preview edit-refresh sample\r\n\r\n";
    for (int i = 1; i <= 1400; ++i) {
        md += "## Section " + std::to_string(i) + "\r\n\r\n";
        md += "Paragraph with mixed content: **bold**, *italic*, `code`.\r\n\r\n";
        md += "- list item A\r\n- list item B\r\n\r\n";
        md += "> a quote line\r\n\r\n";
        md += "| col A | col B |\r\n|---|---|\r\n| 1 | 2 |\r\n\r\n";
        md += "```cpp\r\nint main() { return 0; }\r\n```\r\n\r\n";
        md += "https://example.com/path/a-very-long-token-without-any-spaces\r\n\r\n";
    }

    // Drive the FULL production path: renderAsync -> worker thread ->
    // pump() -> applyResult(). The blank panel was observed AFTER
    // applyResult, so testing load_and_render() directly would miss it
    // (and would also miss the scroll-position restore that applyResult
    // performs).
    PreviewPanel panel;
    panel.view()->resize(0, 0, 800, 600);   // resize syncs the container viewport

    // Paint the panel into an offscreen surface and COUNT the non-white
    // pixels. A blank panel is all white -- so the count is what matters,
    // not "is there any ink at all" (a scrollbar or a stray border pixel
    // would satisfy that, and the blank panel slipped through a boolean
    // check once already).
    auto paint = [&panel]() -> int {
        Fl_Image_Surface surface(800, 600);
        Fl_Surface_Device::push_current(&surface);
        panel.view()->draw();
        Fl_RGB_Image *img = surface.image();
        Fl_Surface_Device::pop_current();
        int painted = 0;
        if (img && img->array) {
            const unsigned char *buf = img->array;
            const int w = img->w(), h = img->h(), d = img->d();
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const unsigned char *px = buf + (y * w + x) * d;
                    if (px[0] != 0xFF || px[1] != 0xFF || px[2] != 0xFF)
                        ++painted;
                }
            }
        }
        return painted;
    };

    auto waitForRender = [&panel]() {
        for (int i = 0; i < 400; ++i) {
            Fl::wait(0.05);
            if (panel.hasContent() && panel.view()->has_content()) {
                // Give the layout a moment to settle before checking.
                Fl::wait(0.2);
                return true;
            }
        }
        return false;
    };

    panel.renderAsync(md, "", "");
    CHECK(waitForRender());
    CHECK(panel.view()->has_content());
    CHECK(panel.view()->block_mode());   // must be on the virtualized path

    // Paint once BEFORE the edit. This is what the user does (they look at
    // the preview), and it is also what makes the bug reproducible: the
    // draw instantiates the blocks near the viewport, which MEASURES their
    // real heights and calibrates the px-per-KB density factor. Without
    // that calibration the block heights are estimates, and the estimate
    // can be off by 2-3x -- which is exactly what made the viewport fall
    // into a "hole" between blocks after the edit re-split the document.
    const int paintedBefore = paint();
    CHECK(paintedBefore > 1000);

    // Scroll to the middle, like a user reading the document.
    const int height1 = panel.view()->content_height();
    CHECK(height1 > 0);
    panel.view()->scroll_to(height1 / 2);
    const int scrollBefore = panel.view()->scroll_y();
    CHECK(scrollBefore > 0);
    paint();   // paint at the new position: more blocks get measured

    // The edit: one character changes the whole document, so the preview
    // re-renders from scratch (clear_images + clear_text_width_cache +
    // split + re-layout of the visible blocks).
    std::string md2 = md;
    const size_t at = md2.find("Paragraph with mixed content");
    if (at != std::string::npos) md2.insert(at, "K");

    panel.renderAsync(md2, "", "");
    // Wait for the SECOND render: the panel still reports content from the
    // first one, so we must give the worker time to finish and the pump
    // time to apply it.
    for (int i = 0; i < 400; ++i) {
        Fl::wait(0.05);
        if (panel.view()->current_html().find("KParagraph") != std::string::npos) break;
    }
    Fl::wait(0.3);

    CHECK(panel.view()->has_content());
    CHECK(panel.view()->content_height() > 0);
    // The scroll position must survive the refresh: typing one character
    // must not throw the user back to the top of a long document.
    CHECK(panel.view()->scroll_y() > 0);

    // And the panel must still PAINT. This is the actual bug: after the
    // edit the block table was re-split with estimated heights, the
    // viewport ended up inside a "hole" between two blocks, and the panel
    // painted the white background with nothing on it.
    const int painted = paint();
    std::fprintf(stderr,
                 "preview edit-refresh: painted=%d (was %d) scroll=%d (was %d) height=%d\n",
                 painted, paintedBefore, panel.view()->scroll_y(), scrollBefore,
                 panel.view()->content_height());
    // The panel must still show its content.
    //
    // The threshold is RELATIVE, not absolute: adding one character must
    // not shrink the visible content. In the broken build the viewport
    // ended up inside a "hole" between two blocks and the panel painted
    // 6000 non-white pixels instead of 71538 -- a 12x loss, but not zero,
    // so a "is it blank?" check would have missed it. The quarter-of-before
    // bound leaves room for the scroll position being restored slightly
    // differently while still catching the real regression.
    CHECK(painted > paintedBefore / 4);
}

// ---------------------------------------------------------------------------
// D2 regression: tab switching must not leak GDI objects. NOTE: the
// originally reported symptom ("preview toggle leaks") turned out to be
// misattributed - those early measurements were polluted by clicks landing
// on the tab close buttons. The PreviewPanel create/render/destroy
// lifecycle itself measures clean (delta 0 over 40 cycles, checked by
// test_preview_toggle_gdi below); the real leak is in the tab-switch path.
// ---------------------------------------------------------------------------

static int gdiObjectCount() {
    return (int)GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
}


// Wait until the panel reports rendered content (same protocol as the
// edit-refresh test above).
static bool waitPreviewContent(PreviewPanel &p) {
    for (int i = 0; i < 600; ++i) {
        Fl::wait(0.03);
        if (p.hasContent()) {
            Fl::wait(0.15);
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// 仅预览没有编辑器可用，键盘翻页（PageUp/PageDown/Home/End）是预览唯一的
// 滚动方式。直接调用 ViewWidget::handle()：Fl::e_keysym 是 FLTK 公开的按键
// 状态，设置后走的是与真实按键同一条分发路径。
// ---------------------------------------------------------------------------
static void test_preview_keyboard_scroll()
{
    std::string md;
    for (int i = 1; i <= 120; ++i) {
        md += "## Section " + std::to_string(i) + "\n\n";
        md += "Paragraph used only to make the preview tall enough to scroll.\n\n";
    }
    PreviewPanel panel;
    panel.view()->resize(0, 0, 800, 600);
    panel.renderAsync(md, "", "");
    CHECK(waitPreviewContent(panel));
    CHECK(panel.view()->has_content());

    const int total = panel.view()->content_height();
    CHECK(total > panel.view()->h());
    CHECK(panel.view()->scroll_y() == 0);

    Fl::e_keysym = FL_Page_Down;
    CHECK(panel.view()->handle(FL_KEYBOARD) == 1);
    const int afterPage = panel.view()->scroll_y();
    CHECK(afterPage > 0);

    Fl::e_keysym = FL_End;
    CHECK(panel.view()->handle(FL_KEYBOARD) == 1);
    CHECK(panel.view()->scroll_y() > afterPage);

    Fl::e_keysym = FL_Home;
    CHECK(panel.view()->handle(FL_KEYBOARD) == 1);
    CHECK(panel.view()->scroll_y() == 0);

    // 已经在顶部，PageUp 必须停在 0（scroll_to 负责夹紧）
    Fl::e_keysym = FL_Page_Up;
    CHECK(panel.view()->handle(FL_KEYBOARD) == 1);
    CHECK(panel.view()->scroll_y() == 0);
    Fl::e_keysym = 0;

    std::fprintf(stderr, "preview keyboard scroll: total=%d afterPage=%d\n",
                 total, afterPage);
}

// ---------------------------------------------------------------------------
// 右键分派：预览只读，右键菜单由 MainWindow 组装，ViewWidget 只负责在
// FL_PUSH 时把窗口内坐标交出去（并不进入拖拽/滚动条逻辑）。这里用自定义
// 回调断言"右键 → 回调 + 坐标原样 + 返回 1"，因为真实的 popup() 会阻塞。
// ---------------------------------------------------------------------------
static void test_preview_right_click_dispatch()
{
    std::fprintf(stderr, "[gate] right_click\n");
    std::string md;
    for (int i = 1; i <= 40; ++i)
        md += "## Section " + std::to_string(i) + "\n\nText.\n\n";

    PreviewPanel panel;
    panel.view()->resize(0, 0, 800, 600);
    panel.renderAsync(md, "", "");
    CHECK(waitPreviewContent(panel));

    int gotX = -1, gotY = -1, calls = 0;
    panel.view()->set_context_callback([&](int x, int y) {
        gotX = x;
        gotY = y;
        ++calls;
    });

    const int scrollBefore = panel.view()->scroll_y();
    Fl::e_x = 120;
    Fl::e_y = 240;
    Fl::e_keysym = FL_Button + FL_RIGHT_MOUSE;   // event_button() == 右键
    CHECK(panel.view()->handle(FL_PUSH) == 1);
    Fl::e_keysym = 0;

    CHECK(calls == 1);
    CHECK(gotX == 120);
    CHECK(gotY == 240);
    // 右键不能开始拖拽/滚动：滚动位置必须原地不动
    CHECK(panel.view()->scroll_y() == scrollBefore);
}

// ---------------------------------------------------------------------------
// 预览链接点击（ViewWidget::dispatch_link_click + MyContainer::on_anchor_click）：
// 用真实 litehtml 布局做端到端命中测试 —— 从 DOM 里取 <a> 的 placement 算点击
// 坐标，合成 PUSH/RELEASE，断言 URL 原样交给上层、纯 #锚点不外传。
// 坐标换算（窗口坐标 → 文档坐标 → 分块内坐标）出错时这里会直接失败。
// ---------------------------------------------------------------------------
static litehtml::element::ptr findAnchorElement(const litehtml::element::ptr &el)
{
    if (!el) return nullptr;
    const char *href = el->get_attr("href");
    if (href && *href) return el;
    for (auto &child : el->children()) {
        litehtml::element::ptr found = findAnchorElement(child);
        if (found) return found;
    }
    return nullptr;
}

static void test_preview_link_click_dispatch()
{
    std::fprintf(stderr, "[gate] link_click\n");
    MyContainer holder;
    ViewWidget view(0, 0, 640, 480, &holder);
    view.load_and_render(
        "<html><body><p><a href=\"https://example.com/doc\">example link</a> "
        "<a href=\"#nowhere\">nav</a></p></body></html>");

    CHECK(holder.document() != nullptr);
    litehtml::element::ptr anchor = findAnchorElement(holder.document()->root());
    CHECK(anchor != nullptr);

    std::vector<std::string> opened;
    holder.set_link_callback([&](const std::string &u) { opened.push_back(u); });

    if (anchor) {
        const litehtml::position pos = anchor->get_placement();
        const int px = (int)pos.x + (int)pos.width / 2;
        const int py = (int)pos.y + (int)pos.height / 2;

        Fl::e_x = px;
        Fl::e_y = py;
        Fl::e_keysym = FL_Button + FL_LEFT_MOUSE;   // event_button() == 左键
        CHECK(view.handle(FL_PUSH) == 1);
        CHECK(view.handle(FL_RELEASE) == 1);
        Fl::e_keysym = 0;

        CHECK(opened.size() == 1);
        if (!opened.empty()) CHECK(opened[0] == "https://example.com/doc");
    }

    // 同一个链接"按下后拖动超过 3px"是滚动，不是点击：不能打开。
    if (anchor) {
        const litehtml::position pos = anchor->get_placement();
        Fl::e_x = (int)pos.x + 2;
        Fl::e_y = (int)pos.y + (int)pos.height / 2;
        Fl::e_keysym = FL_Button + FL_LEFT_MOUSE;
        CHECK(view.handle(FL_PUSH) == 1);
        Fl::e_x += 20;   // 拖动
        CHECK(view.handle(FL_DRAG) == 1);
        CHECK(view.handle(FL_RELEASE) == 1);
        Fl::e_keysym = 0;
        CHECK(opened.size() == 1);   // 没有新增
    }
}

// 更新页「更新说明」框（2026-12-15 回归）：ViewWidget 的 draw() 自绘白底和
// 内容，必须按 box()==FL_BORDER_BOX 补画 1px 主题边框（1.3.1 换成 ViewWidget
// 后边框消失）；预览区默认 FL_FLAT_BOX 不应出现边框。离屏渲染读四角像素验证。
static void test_viewwidget_border_box()
{
    std::fprintf(stderr, "[gate] view_border\n");
    const Fl_Color savedBorder = g_borderColour;
    g_borderColour = fl_rgb_color(255, 0, 0);   // 与白底/文字/滚动条都区分的纯红

    auto capture = [](ViewWidget &view, Fl_Image_Surface &surf) -> Fl_RGB_Image * {
        Fl_Surface_Device::push_current(&surf);
        view.draw();
        Fl_Surface_Device::pop_current();
        return surf.image();
    };
    auto isRed = [](Fl_RGB_Image *img, int x, int y) -> bool {
        if (!img || !img->array || !img->w() || !img->h()) return false;
        // ld()==0 means the default stride W*D (not "all rows overlap")。
        const size_t stride = img->ld() > 0 ? (size_t)img->ld()
                                            : (size_t)img->w() * (size_t)img->d();
        const uchar *p = img->array + (size_t)y * stride
                         + (size_t)x * (size_t)img->d();
        return p[0] > 200 && p[1] < 60 && p[2] < 60;
    };

    {
        MyContainer holder;
        ViewWidget view(0, 0, 120, 80, &holder);
        view.box(FL_BORDER_BOX);
        Fl_Image_Surface surf(120, 80);
        Fl_RGB_Image *img = capture(view, surf);
        CHECK(img != nullptr);
        if (img) {
            CHECK(isRed(img, 0, 0));
            CHECK(isRed(img, 119, 0));
            CHECK(isRed(img, 0, 79));
            CHECK(isRed(img, 119, 79));
            CHECK(!isRed(img, 60, 40));   // 内部仍是白底/提示文字，不是边框色
        }
        delete img;
    }
    {
        MyContainer holder;
        ViewWidget view(0, 0, 120, 80, &holder);   // 默认 FL_FLAT_BOX（预览区）
        Fl_Image_Surface surf(120, 80);
        Fl_RGB_Image *img = capture(view, surf);
        CHECK(img != nullptr);
        if (img) {
            CHECK(!isRed(img, 0, 0));
            CHECK(!isRed(img, 119, 79));
        }
        delete img;
    }
    g_borderColour = savedBorder;
}

static void test_preview_toggle_gdi() {
    // ~220 sections: comfortably past the 256 KB chunk threshold, so the
    // render exercises the block path (the path real users hit).
    std::string md;
    md.reserve(220 * 900);
    md += "# GDI toggle sample\r\n\r\n";
    for (int i = 1; i <= 220; ++i) {
        md += "## Section " + std::to_string(i) + "\r\n\r\n";
        md += "Paragraph with **bold**, *italic* and `code`.\r\n\r\n";
        md += "- item A\r\n- item B\r\n\r\n";
    }
    // The preview needs a writable asset dir (md_to_html writes index.html
    // and copies local images next to it). Use a scratch dir under %TEMP%,
    // NOT the exe directory: this binary lives in build/, i.e. the OUTPUT
    // dir, so writing there dropped a stray index.html beside Pecia.exe -
    // which then ends up in the release package.
    std::error_code ec;
    const fs::path previewScratch = fs::temp_directory_path() /
        ("pecia_smoke_preview-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    const std::string buildDir = previewScratch.string();
    fs::create_directories(buildDir, ec);
    CHECK(!ec);

    // Warm-up: the first cycle populates one-time process caches (fonts,
    // theme), which must not count against the toggle loop.
    {
        PreviewPanel p;
        p.renderAsync(md, buildDir, "");
        CHECK(waitPreviewContent(p));
    }
    Fl::wait(0.3);
    const int base = gdiObjectCount();

    const int kRounds = 40;
    for (int r = 0; r < kRounds; ++r) {
        PreviewPanel p;
        p.renderAsync(md, buildDir, "");
        CHECK(waitPreviewContent(p));
    }
    Fl::wait(0.5);
    const int after = gdiObjectCount();
    std::fprintf(stderr, "preview toggle GDI: base=%d after=%d delta=%d over %d toggles\n",
                 base, after, after - base, kRounds);
    // The leak was linear (+5 per 10 toggles => +20 over 40). A healthy
    // build stays flat. The bound is loose enough for driver-level jitter
    // but far below the leak rate.
    CHECK(after - base <= 8);
    fs::remove_all(previewScratch, ec);
    if (ec) CHECK(false);
}

// ---------------------------------------------------------------------------
// 仅预览下的"菜单 / 状态栏一致性"（2026-11-01 用户定）：
//   · 编辑区被隐藏 = 那些动作点不动 → 菜单栏「编辑」除"复制/全选/查找三项"
//     外全部置灰，判定与预览右键菜单**同一条**（isReadOnlyAllowed）；
//   · 状态栏的 line:col 只是上一个光标的陈旧值 → 整段隐藏。
// 用一个**独立窗口**跑这条契约：往主窗口的文档里写内容会让它变脏，后面的
// "关闭标签"就会弹保存确认框（模态），而这里没人会保存它。
// ---------------------------------------------------------------------------
static void test_preview_only_menu_and_status()
{
    std::fprintf(stderr, "[gate] preview_only_menu\n");
    SmokeMainWindow w(800, 600, "smoke-preview-only");
    w.show();
    settle();

    CHECK(w.insertAiText("# Preview only sample\n\nBody text.\n"));
    settle();
    MainWindow::cbTogglePreviewOnly(&w, &w);   // 没预览 → 以仅预览打开
    settle();

    auto sameLabel = [](const Fl_Menu_Item &it, const char *i18nKey,
                        const char *english) {
        const char *t = I18n::get(i18nKey);
        return it.text && ((t && *t && std::strcmp(it.text, t) == 0) ||
                           std::strcmp(it.text, english) == 0);
    };

    // 按 i18n 文案找「编辑」头（窗口会按持久化语言重写菜单标签，英文路径
    // "Edit" 只在 en 下成立）。
    Fl_Menu_Item *edit = nullptr;
    if (Fl_Menu_Bar *bar = w.menuBar()) {
        for (const Fl_Menu_Item *it = bar->menu(); it && it->text; it = it->next(1)) {
            if (sameLabel(*it, "menu.edit", "Edit") && (it->flags & FL_SUBMENU)) {
                edit = const_cast<Fl_Menu_Item *>(it);
                break;
            }
        }
    }
    CHECK(edit != nullptr);

    int rows = 0, inactive = 0, active = 0, mismatch = 0;
    if (edit) {
        for (const Fl_Menu_Item *it = edit + 1; it->text; ++it) {
            ++rows;
            const bool allowed =
                sameLabel(*it, "menu.edit.copy", "Copy") ||
                sameLabel(*it, "menu.edit.selectall", "Select All") ||
                sameLabel(*it, "menu.edit.find", "Find...") ||
                sameLabel(*it, "menu.edit.findnext", "Find Next") ||
                sameLabel(*it, "menu.edit.findprev", "Find Previous");
            const bool gray = (it->flags & FL_MENU_INACTIVE) != 0;
            if (gray) ++inactive; else ++active;
            if (gray != !allowed) ++mismatch;   // 该灰的灰、该亮的亮
        }
    }
    CHECK(rows == 15);       // Undo..Send to AI（菜单栏是完整一组，不是右键白名单）
    CHECK(inactive == 10);   // 只留 Copy / Select All / Find / Find Next / Find Prev
    CHECK(active == 5);
    CHECK(mismatch == 0);

    // 菜单栏整组置灰不能"传染"给右键菜单：预览右键仍要保留复制/全选可用
    // （buildContextMenu 从菜单项复制 flags，必须先清掉再按 readOnly 重算）。
    {
        Fl_Menu_Item pm[128];
        std::memset(pm, 0, sizeof(pm));
        CHECK(w.buildContextMenu(pm, 128, true) > 0);
        int gray = 0, bright = 0;
        for (const Fl_Menu_Item *it = pm; it->text; it = it->next(1)) {
            if (it->flags & (FL_SUBMENU | FL_SUBMENU_POINTER)) continue;
            if (it->flags & FL_MENU_INACTIVE) ++gray; else ++bright;
        }
        CHECK(gray == 7);
        CHECK(bright == 2);
    }

    // 样本是 34 个 ASCII 字节；大小标签已删除，状态栏必须以裸字节数段结尾。
    // 旧实现会在分隔空格与数值之间插入 Size/大小，因此这条断言会红。
    auto checkBareSizeAtEnd = [&w]() {
        const std::string bar = w.statusBarText();
        const std::string suffix = "     34 B";
        CHECK(bar.size() >= suffix.size());
        CHECK(bar.compare(bar.size() - suffix.size(), suffix.size(), suffix) == 0);
    };

    // 状态栏：编码与字节数里都没有冒号，所以"整串不含 ':'"就是没有 line:col
    // （经窗口自己的取文本接口读，不在控件树里按本地化文案查找）
    w.tick();
    checkBareSizeAtEnd();
    {
        const std::string bar = w.statusBarText();
        CHECK(!bar.empty());
        CHECK(std::strchr(bar.c_str(), ':') == nullptr);
    }

    // 退出仅预览：菜单栏全部恢复可用，状态栏回到 line:col
    MainWindow::cbTogglePreviewOnly(&w, &w);
    settle(0.2);   // 让预览面板的延迟销毁（0.1s）落地
    int stillGray = 0;
    if (edit)
        for (const Fl_Menu_Item *it = edit + 1; it->text; ++it)
            if (it->flags & FL_MENU_INACTIVE) ++stillGray;
    CHECK(stillGray == 0);
    w.tick();
    checkBareSizeAtEnd();
    {
        const std::string bar = w.statusBarText();
        CHECK(!bar.empty());
        CHECK(std::strchr(bar.c_str(), ':') != nullptr);
    }

    w.hide();
    settle();
}

// ---------------------------------------------------------------------------
// 仅预览 = 编辑能力锁（2026-11-01 用户定）：
//   · 文档进入 isEditLocked，一切写 buffer 的入口失效 —— 包括不经过光标的
//     键盘、Lua 脚本、AI/管道插入、整篇 APPLY；
//   · 查找保留、替换置灰（查找是刚需，替换不该可用）；
//   · 保存/另存为仍针对原文（只看 isReadOnly，不受编辑锁影响）；
//   · 退出仅预览后同一入口恢复可用。
// 用独立窗口：写内容会让文档变脏，避免污染主窗口的后续断言。
// ---------------------------------------------------------------------------
// 从控件树里定位编辑区（不碰 MainWindow::Tab 私有结构）。
static Editor *findEditor(Fl_Group *g)
{
    for (int i = 0; i < g->children(); ++i) {
        Fl_Widget *c = g->child(i);
        if (Editor *ed = dynamic_cast<Editor *>(c)) return ed;
        if (Fl_Group *sub = dynamic_cast<Fl_Group *>(c))
            if (Editor *ed = findEditor(sub)) return ed;
    }
    return nullptr;
}

static void test_preview_only_edit_lock()
{
    std::fprintf(stderr, "[gate] preview_only_lock\n");
    SmokeMainWindow w(800, 600, "smoke-preview-only-lock");
    w.show();
    settle();
    CHECK(w.insertAiText("# Locked sample\n\nBody text.\n"));
    MainWindow::cbTogglePreviewOnly(&w, &w);   // 没预览 → 以仅预览打开
    settle();

    // Tab 是 MainWindow 的私有结构，测试不留后门：从控件树里找编辑器，
    // 文档状态走 Editor::doc()（公开）。handle() 借 Fl_Text_Editor 的公开
    // 入口调用（Editor 的同名覆盖是 protected，但虚派发仍落到它）。
    Editor *ed = findEditor(&w);
    CHECK(ed != nullptr && ed->doc() != nullptr);
    if (!ed || !ed->doc()) { w.hide(); settle(); return; }
    Document *doc = ed->doc();

    CHECK(doc->isEditLocked());
    CHECK(!doc->isEditable());
    const int len = doc->buffer()->length();

    // 三条不走光标的写入路径：能力锁必须在数据面就失效。
    std::string err, out;
    CHECK(!w.insertAiText("must not land\n", &err));
    CHECK(!w.applyDocumentSnapshot("# replaced\n", &err));
    CHECK(!w.executeLuaScript("# no-op\n", &out, &err));
    CHECK(doc->buffer()->length() == len);

    // 键盘：即使把按键直接投给（隐藏的）编辑器，也不能落字。
    Fl::e_keysym = 'x';
    Fl::e_text = const_cast<char *>("x");
    Fl::e_length = 1;
    static_cast<Fl_Text_Editor *>(ed)->handle(FL_KEYBOARD);
    CHECK(doc->buffer()->length() == len);
    Fl::e_keysym = 0;
    Fl::e_text = nullptr;
    Fl::e_length = 0;

    // 退出仅预览：锁解除，同一入口恢复可用（保存路径只看 isReadOnly）。
    MainWindow::cbTogglePreviewOnly(&w, &w);
    settle(0.2);
    CHECK(!doc->isEditLocked());
    CHECK(doc->isEditable());
    CHECK(w.insertAiText("now it lands\n", &err));

    w.hide();
    settle();
}

// ---------------------------------------------------------------------------
// m025: the Lua execution ops as the MCP client sees them (real registry,
// real MainWindow, real handlers - not a re-implementation of the shape).
//
// Nails:
//   - lua.validate compiles without executing (document untouched), and a
//     script that WOULD write still writes nothing under validate;
//   - lua.run pass path applies and reports applied/verdict;
//   - lua.run error path leaves the document byte-identical;
//   - a runaway loop is cut off by the instruction budget (no hang);
//   - headless captures win:message into output instead of showing a box;
//   - console.set -> console.get round-trips the drafting buffer;
//   - script.run on an unknown name fails with not_found;
//   - every Exec op respects the edit lock (perm_denied, no side effect).
// ---------------------------------------------------------------------------
static void test_host_lua_ops()
{
    HostRegistry &reg = HostRegistry::instance();
    // A CHECK abort skips scope guards and can leave a 0-byte script.last.txt
    // next to the test exe. Clear that residue before snapshotting so a clean
    // run does not persist an empty draft when the user had none.
    const fs::path draftPath = luaDraftFilePath();
    {
        std::error_code ec;
        const auto size = fs::file_size(draftPath, ec);
        if (!ec && size == 0) {
            fs::remove(draftPath, ec);
            CHECK(!ec);
        }
    }
    auto call = [&reg](const char *name, std::map<std::string, OpValue> args) {
        return reg.dispatch(name, args);
    };
    auto textOf = [](const OpOutcome &o, const char *key) -> std::string {
        if (o.value.kind() != OpValue::Kind::Map) return std::string();
        const OpValue *v = o.value.find(key);
        return v ? v->getString() : std::string();
    };
    auto intOf = [&](const OpOutcome &o, const char *key) -> long long {
        if (o.value.kind() != OpValue::Kind::Map) return 0LL;
        const OpValue *v = o.value.find(key);
        return v ? v->getInt() : 0LL;
    };
    auto boolOf = [&](const OpOutcome &o, const char *key) -> bool {
        if (o.value.kind() != OpValue::Kind::Map) return false;
        const OpValue *v = o.value.find(key);
        return v && v->getBool();
    };
    auto docText = [&]() {
        OpOutcome o = call("doc.get_text", {});
        return o.ok ? o.value.getString() : std::string("<ERR>");
    };

    SmokeMainWindow w(900, 650, "smoke-lua-ops");
    w.show();
    settle();
    CHECK(w.insertAiText("# Ops sample\n\nBody text.\n", nullptr));
    settle();

    // every op the round promised is registered (tools/list projects this
    // same registry, so this also proves the MCP surface)
    for (const char *op : { "lua.validate", "lua.run", "script.run",
                            "console.get", "console.set", "script.save",
                            "ai.send", "ai.get" }) {
        CHECK(reg.find(op) != nullptr);
    }

    // ---- validate: compiles, executes nothing -----------------------------
    {
        const std::string before = docText();
        std::map<std::string, OpValue> a;
        a["code"] = OpValue::makeStr("local x = ");
        OpOutcome o = call("lua.validate", a);
        CHECK(o.ok);
        CHECK(!boolOf(o, "ok"));
        CHECK(!textOf(o, "error").empty());
        CHECK(intOf(o, "line") >= 1);
        CHECK(docText() == before);            // zero side effect
    }
    {
        // a script that would rewrite the document under run()
        std::map<std::string, OpValue> a;
        a["code"] = OpValue::makeStr("return 'HACKED'");
        OpOutcome o = call("lua.validate", a);
        CHECK(o.ok);
        CHECK(boolOf(o, "ok"));
        CHECK(docText() == "# Ops sample\n\nBody text.\n");   // validate ran nothing
    }

    // ---- run: pass path applies once, reports verdict ---------------------
    {
        std::map<std::string, OpValue> a;
        a["code"] = OpValue::makeStr("return 'APPLIED'");
        OpOutcome o = call("lua.run", a);
        CHECK(o.ok);
        CHECK(boolOf(o, "applied"));
        CHECK(textOf(o, "verdict") == "pass");
        CHECK(docText() == "APPLIED");

        // A host write performed BY this Lua run is not a concurrent edit.
        // It must survive final reconciliation instead of being rejected or
        // overwritten by the scratch snapshot taken before the op.
        a["code"] = OpValue::makeStr("local v, err = pecia.doc_apply_edit({ old_text = 'APPLIED', new_text = 'HOST-WRITE', start = 0 }); if not v then error(err or 'apply failed') end");
        OpOutcome hostWrite = call("lua.run", a);
        CHECK(hostWrite.ok);
        CHECK(textOf(hostWrite, "verdict") == "pass");
        CHECK(boolOf(hostWrite, "applied"));
        CHECK(docText() == "HOST-WRITE");
        Editor *hostEd = MainWindowSmokeAccess::activeEditor(w);
        CHECK(hostEd != nullptr);
        if (hostEd)
            CHECK(hostEd->insert_position() ==
                  static_cast<int>(std::string("HOST-WRITE").size()));
        int hostSelStart = 0, hostSelEnd = 0;
        CHECK(!w.activeTab()->doc->buffer()->selection_position(
            &hostSelStart, &hostSelEnd));

        // restore the seed document for the sections below
        CHECK(w.insertAiText("# Ops sample\n\nBody text.\n", nullptr));
        settle();
    }

    // ---- run: runtime error leaves the document untouched -----------------
    {
        const std::string before = docText();
        std::map<std::string, OpValue> a;
        a["code"] = OpValue::makeStr("error('boom')");
        OpOutcome o = call("lua.run", a);
        CHECK(o.ok);                                   // protocol-level ok
        CHECK(textOf(o, "verdict") == "error");       // semantic failure
        CHECK(textOf(o, "error").find("boom") != std::string::npos);
        CHECK(!boolOf(o, "applied"));
        CHECK(docText() == before);
    }

    // ---- run: runaway loop is cut off (bounded, no hang) ------------------
    {
        const std::string before = docText();
        std::map<std::string, OpValue> a;
        a["code"] = OpValue::makeStr("local i = 0 while true do i = i + 1 end");
        a["timeout_ms"] = OpValue::makeInt(200);
        const ULONGLONG t0 = GetTickCount64();
        OpOutcome o = call("lua.run", a);
        const ULONGLONG dt = GetTickCount64() - t0;
        CHECK(o.ok);
        CHECK(textOf(o, "verdict") == "error");
        CHECK(textOf(o, "error").find("timeout") != std::string::npos);
        CHECK(docText() == before);
        CHECK(dt < 5000);                     // the hook fired, not a hang
    }

    // ---- headless: win:message captured into output, no modal -------------
    {
        std::map<std::string, OpValue> a;
        a["code"] = OpValue::makeStr("win:message('captured') local q = win:question('go?') return q and 'yes' or 'no'");
        a["answer"] = OpValue::makeBool(true);
        OpOutcome o = call("lua.run", a);
        CHECK(o.ok);
        CHECK(textOf(o, "output").find("[win:message] captured") != std::string::npos);
        CHECK(textOf(o, "result") == "yes");
    }

    // ---- output cap: oversized print truncates with the flag set ---------
    {
        std::map<std::string, OpValue> a;
        a["code"] = OpValue::makeStr("for i=1,500 do print('0123456789') end return ''");
        a["out_cap"] = OpValue::makeInt(1000);
        OpOutcome o = call("lua.run", a);
        CHECK(o.ok);
        CHECK(boolOf(o, "truncated"));
        CHECK((int)textOf(o, "output").size() == 1000);
    }

    // ---- explicit selection: agents have no mouse ------------------------
    {
        CHECK(w.insertAiText("one two three\n", nullptr));
        settle();
        std::map<std::string, OpValue> a;
        a["code"] = OpValue::makeStr("return string.upper(input)");
        a["sel_start"] = OpValue::makeInt(4);
        a["sel_end"] = OpValue::makeInt(7);
        OpOutcome o = call("lua.run", a);
        CHECK(o.ok);
        CHECK(boolOf(o, "applied"));
        CHECK(docText() == "one TWO three\n");   // line end survives the read
        // out-of-bounds ranges are refused, not clamped silently
        a["sel_end"] = OpValue::makeInt(9999);
        OpOutcome bad = call("lua.run", a);
        CHECK(!bad.ok);
        CHECK(bad.err.find("bad_arg:") == 0);
    }

    // ---- console.set / console.get / console.show (m037: no window) ------
    // The draft is persisted in script.last.txt next to the exe, so the test
    // must hand back whatever the user had there.
    {
        ScopedLuaDraftFile restore{reg, ""};
        std::string savedDraft;
        OpOutcome pre = call("console.get", {});
        if (pre.ok) savedDraft = pre.value.getString();

        std::map<std::string, OpValue> a;
        a["code"] = OpValue::makeStr("-- drafted by the agent\nreturn 1");
        OpOutcome s = call("console.set", a);
        CHECK(s.ok);
        OpOutcome g = call("console.get", {});
        CHECK(g.ok);
        CHECK(g.value.getString() == "-- drafted by the agent\nreturn 1");

        // console.show must put the draft on screen WITHOUT a new window:
        // it opens an ordinary editor tab, so tab.list grows by one and the
        // active document is the draft text.
        int tabsBefore = 0;
        OpOutcome tl = call("tab.list", {});
        if (tl.ok) tabsBefore = (int)tl.value.list().size();
        OpOutcome sh = call("console.show", {});
        CHECK(sh.ok);
        settle();
        OpOutcome tl2 = call("tab.list", {});
        CHECK(tl2.ok && (int)tl2.value.list().size() == tabsBefore + 1);
        CHECK(docText() == "-- drafted by the agent\nreturn 1");

        // an empty draft is refused with a reason, not silently ignored
        std::map<std::string, OpValue> cl;
        cl["code"] = OpValue::makeStr("");
        call("console.set", cl);
        OpOutcome empty = call("console.show", {});
        CHECK(!empty.ok);
        CHECK(!empty.err.empty());
    }

    // ---- script.save: real anchored write + explicit overwrite -----------
    {
        // This block changes the persistent Lua draft. Snapshot the file's
        // existence and exact bytes on entry and give them back on EVERY exit
        // path; g_smokeRoot cleanup does not cover script.last.txt.
        std::string originalDraft;
        if (OpOutcome pre = call("console.get", {}); pre.ok)
            originalDraft = pre.value.getString();
        ScopedLuaDraftFile restore{reg, originalDraft};

        const std::string name = "r3_save_" +
            std::to_string(GetCurrentProcessId()) + "_" +
            std::to_string(GetTickCount64());
        std::map<std::string, OpValue> draft;
        draft["code"] = OpValue::makeStr("-- round3 save\nreturn 42\n");
        CHECK(call("console.set", draft).ok);

        std::map<std::string, OpValue> args;
        args["name"] = OpValue::makeStr(name);
        OpOutcome saved = call("script.save", args);
        CHECK(saved.ok);
        fs::path scriptPath;
        if (saved.ok) {
            scriptPath = fs::path(saved.value.getString());
            std::ifstream in(scriptPath, std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
            CHECK(bytes.size() >= 3);
            CHECK(bytes.compare(0, 3, "\xEF\xBB\xBF") == 0);
            CHECK(bytes.find("-- round3 save") != std::string::npos);
        }

        OpOutcome duplicate = call("script.save", args);
        CHECK(!duplicate.ok);
        CHECK(duplicate.err.find("exists") != std::string::npos);

        draft["code"] = OpValue::makeStr("-- round3 overwrite\nreturn 43\n");
        CHECK(call("console.set", draft).ok);
        args["overwrite"] = OpValue::makeBool(true);
        CHECK(call("script.save", args).ok);
        if (!scriptPath.empty()) {
            std::ifstream in(scriptPath, std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
            CHECK(bytes.find("-- round3 overwrite") != std::string::npos);
            CHECK(bytes.find("-- round3 save") == std::string::npos);
            in.close();
            std::error_code ec;
            fs::remove(scriptPath, ec);
            CHECK(!ec);
        }

        std::map<std::string, OpValue> bad;
        bad["name"] = OpValue::makeStr("../escape");
        CHECK(!call("script.save", bad).ok);

        // Leave the registry draft restored before checking the persisted
        // file; the scope guard then repeats the same restore defensively.
        std::map<std::string, OpValue> restoreArgs;
        restoreArgs["code"] = OpValue::makeStr(originalDraft);
        CHECK(call("console.set", restoreArgs).ok);
        if (!draftPath.empty()) {
            std::ifstream in(draftPath, std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
            CHECK(bytes.find("-- round3 save") == std::string::npos);
            CHECK(bytes.find("-- round3 overwrite") == std::string::npos);
            if (!originalDraft.empty())
                CHECK(bytes.find(originalDraft) != std::string::npos);
        }
    }

    // ---- script-run result is visible to a human (m037) ------------------
    {
        // The status bar is read through the accessor, not by sniffing the
        // widget tree for the word "Size": the bar's content is localized,
        // so a content-sniffing lookup would only work in one language.
        w.reportScriptOutcome(true, "a\nb\nc\n", "");
        w.tick();
        CHECK(w.statusBarText().find(I18n::get("lua.ok_short")) != std::string::npos);

        // the result belongs to the document it ran on: switching tabs drops it
        w.switchToTab(0);
        w.tick();
        CHECK(w.statusBarText().find(I18n::get("lua.ok_short")) == std::string::npos);

        // an agent-triggered run must leave the same trace, without an info
        // window (the notice is empty right now, so only the op can set it)
        {
            std::map<std::string, OpValue> a;
            a["code"] = OpValue::makeStr("error 'boom'");
            OpOutcome o = call("lua.run", a);
            CHECK(o.ok);                                  // transport fine
            CHECK(textOf(o, "verdict") == "error");       // the script failed
            w.tick();
            CHECK(w.statusBarText().find(I18n::get("lua.fail_short")) != std::string::npos);
        }

        w.reportScriptOutcome(false, "", "Lua error: bad script");
        w.tick();
        CHECK(w.statusBarText().find(I18n::get("lua.fail_short")) != std::string::npos);

        // ---- the number is the run's COST, not the output's line count ----
        // The status line used to read "Script done 3" / "脚本完成 0": a
        // counter that said nothing about the run (and whose meaning was
        // nobody's guess). It now carries the wall-clock cost.
        w.reportScriptOutcome(true, "a\nb\nc\n", "", true, 42);
        w.tick();
        {
            const std::string timed = I18n::format("lua.ok_time", 42LL);
            CHECK(w.statusBarText().find(timed) != std::string::npos);
            // the old meaning is gone: the three newlines of the output must
            // not show up as the number
            char oldForm[128];
            snprintf(oldForm, sizeof(oldForm), "%s %d", I18n::get("lua.ok_short"), 3);
            CHECK(w.statusBarText().find(oldForm) == std::string::npos);
        }

        // ---- the notice follows the UI language ----------------------------
        // It is stored as an i18n KEY, so switching the language re-renders
        // it; a pre-rendered string would keep the old wording on screen
        // (the complaint the change answers).
        {
            std::string enTimed = I18n::format("lua.ok_time", 42LL);
            const std::string enShort = I18n::get("lua.ok_short");
            const std::string saved = I18n::currentCode();

            CHECK(I18n::load("zh-CN"));
            w.tick();
            const std::string zhTimed = I18n::format("lua.ok_time", 42LL);
            CHECK(w.statusBarText().find(zhTimed) != std::string::npos);
            // the English wording is gone: the notice was really re-rendered
            CHECK(w.statusBarText().find(enTimed) == std::string::npos);
            CHECK(w.statusBarText().find(enShort) == std::string::npos);

            CHECK(I18n::load(saved.c_str()));
            w.tick();
            CHECK(w.statusBarText().find(enTimed) != std::string::npos);
        }
    }

    // ---- menu structure: Tools dissolved (r042); AI Chat lives in View ----
    {
        // The Tools menu must be gone entirely...
        CHECK(w.menuBar()->find_index("Tools") < 0);
        // ...and View must carry exactly one AI Chat entry (the pane toggle).
        // Note: buildMenuKeys rewrote the labels to the UI language, so the
        // lookup path must be assembled from the i18n key, not the static
        // English table label.
        std::string path = std::string(I18n::get("menu.view")) + "/" + I18n::get("menu.view.aichat");
        int idx = w.menuBar()->find_index(path.c_str());
        CHECK(idx >= 0);
        if (idx >= 0) {
            const Fl_Menu_Item *it = w.menuBar()->menu() + idx;
            CHECK(it->callback_ == (Fl_Callback *)MainWindow::cbAIChat);
            CHECK(it->flags & FL_MENU_TOGGLE);            // it is a pane toggle
            CHECK(it->flags & FL_MENU_DIVIDER);           // line before Font group
        }
    }

    // ---- script.run: unknown name fails with not_found -------------------
    {
        std::map<std::string, OpValue> a;
        a["name"] = OpValue::makeStr("no-such-script-xyz");
        OpOutcome o = call("script.run", a);
        CHECK(!o.ok);
        CHECK(o.err.find("not_found:") == 0);
    }

    // ---- script.run: a file outside the installed catalog cannot run -----
    {
        ScriptCatalog cat = scriptManagerScan();
        CHECK(!cat.rootPath.empty());
        if (!cat.rootPath.empty()) {
            fs::path parent = fs::path(cat.rootPath).parent_path();
            if (parent.empty()) parent = ".";
            wchar_t tempPath[MAX_PATH] = {};
            const BOOL made = GetTempFileNameW(parent.wstring().c_str(), L"psr", 0, tempPath);
            CHECK(made != 0);
            if (made) {
                fs::path reserved(tempPath);
                fs::path scriptPath = reserved;
                scriptPath += ".lua";
                std::error_code ec;
                fs::rename(reserved, scriptPath, ec);
                CHECK(!ec);
                if (!ec) {
                    struct Cleanup {
                        fs::path path;
                        ~Cleanup() { std::error_code ignored; fs::remove(path, ignored); }
                    } cleanup{scriptPath};
                    bool wrote = false;
                    {
                        std::ofstream out(scriptPath, std::ios::binary | std::ios::trunc);
                        out << "return 'ESCAPED'";
                        wrote = out.good();
                    }
                    CHECK(wrote);
                    if (wrote) {
                        const std::string before = docText();
                        std::map<std::string, OpValue> a;
                        a["name"] = OpValue::makeStr("../" + scriptPath.stem().string());
                        OpOutcome o = call("script.run", a);
                        CHECK(!o.ok);
                        CHECK(o.err.find("not_found:") == 0);
                        CHECK(docText() == before);
                    }
                } else {
                    fs::remove(reserved, ec);
                }
            }
        }
    }

    // ---- script.list: discovery includes level-2 group scripts ------------
    // The catalog nests Row/Insert under subGroups; the flat `all` list must
    // expose every runnable script so an agent cannot miss them.
    {
        OpOutcome o = call("script.list", {});
        CHECK(o.ok);
        const OpValue *all = o.value.find("all");
        CHECK(all != nullptr && all->isList());
        bool foundNested = false;
        if (all) {
            for (const OpValue &v : all->list()) {
                if (v.getString() == "04.Row/01.Insert/01.prefix") foundNested = true;
            }
        }
        CHECK(foundNested);

        // Every `all` entry must be runnable (at least resolvable): a bogus
        // name fails not_found, which is distinct from a param error below.
    }

    // ---- script.run: params are strictly validated ------------------------
    {
        const std::string scriptName = "04.Row/01.Insert/01.prefix";
        // Unknown key used to be silently ignored; now it is rejected.
        std::map<std::string, OpValue> a;
        a["name"] = OpValue::makeStr(scriptName);
        OpValue bogus = OpValue::makeMap();
        bogus.set("typo_param", OpValue::makeStr("x"));
        a["params"] = bogus;
        OpOutcome unknown = call("script.run", a);
        CHECK(!unknown.ok);
        CHECK(unknown.err.find("bad_arg: unknown param") == 0);

        // Non-string value used to become an empty string; now rejected.
        OpValue wrongType = OpValue::makeMap();
        wrongType.set("text", OpValue::makeInt(123));
        a["params"] = wrongType;
        OpOutcome badType = call("script.run", a);
        CHECK(!badType.ok);
        CHECK(badType.err.find("bad_arg: param must be a string") == 0);

        // Positive case: a valid, declared string param must still run. The
        // strict checks above must not break legacy scripts that pass their
        // declared --!param values normally.
        OpValue good = OpValue::makeMap();
        good.set("text", OpValue::makeStr("> "));
        a["params"] = good;
        OpOutcome ran = call("script.run", a);
        CHECK(ran.ok);
    }

    // ---- doc.api: the loop's very first step ------------------------------
    // The instructions tell every agent to read lua_api.txt before writing a
    // script. It ships as script/lua_api.txt (RELEASE_CHECKLIST §三), not next
    // to the exe, so a handler that only looked in the exe directory answered
    // not_found for every request.
    {
        std::map<std::string, OpValue> a;
        a["name"] = OpValue::makeStr("lua_api.txt");
        OpOutcome o = call("doc.api", a);
        CHECK(o.ok);
        CHECK(o.value.getString().find("pecia.doc_get_text") != std::string::npos);

        // traversal is refused before any file is opened
        a["name"] = OpValue::makeStr("..\\settings.ini");
        OpOutcome esc = call("doc.api", a);
        CHECK(!esc.ok);
        CHECK(esc.err.find("bad_arg:") == 0);

        a["name"] = OpValue::makeStr("definitely-not-shipped.txt");
        OpOutcome miss = call("doc.api", a);
        CHECK(!miss.ok);
        CHECK(miss.err.find("not_found:") == 0);

        // Runtime state files must not be readable even though they carry an
        // allowed suffix or sit next to the exe. This is the documented
        // "MCP exposes no settings reader" boundary.
        for (const char *secret : {"ai_chat.txt", "ai_chat.log.txt",
                                   "script.last.txt",
                                   // Case variants: Windows opens these case-
                                   // insensitively, so the blacklist must too.
                                   "AI_CHAT.TXT", "Ai_Chat.log.TXT",
                                   "Script.Last.txt", "SCRIPT.LAST.TXT"}) {
            a["name"] = OpValue::makeStr(secret);
            OpOutcome denied = call("doc.api", a);
            CHECK(!denied.ok);
            CHECK(denied.err.find("bad_arg:") == 0);
        }
        // Uppercase suffix must be accepted as documentation too (whitelist
        // is now case-insensitive), proving the lowercase copy is used for
        // both checks and not just the blacklist.
        a["name"] = OpValue::makeStr("LUA_API.TXT");
        OpOutcome upperDoc = call("doc.api", a);
        CHECK(upperDoc.ok);
        a["name"] = OpValue::makeStr("settings.ini");
        OpOutcome ini = call("doc.api", a);
        CHECK(!ini.ok);
        CHECK(ini.err.find("bad_arg:") == 0);

        // Only shipped-doc directories are searched: a real .md sitting in
        // the exe root (THIRD-PARTY-NOTICES.md ships next to the exe) must
        // NOT be reachable by bare name. Previously the root was searched,
        // so any todo.md/notes.md beside the exe leaked to MCP clients.
        a["name"] = OpValue::makeStr("THIRD-PARTY-NOTICES.md");
        OpOutcome rootDoc = call("doc.api", a);
        CHECK(!rootDoc.ok);
        CHECK(rootDoc.err.find("not_found:") == 0);
    }

    // ---- selection -> AI quote (1.3.1 headline change) -------------------
    // Selecting text and choosing "Send to AI" must QUOTE into the input box,
    // not fire a request: no empty user turn is appended, the editor selection
    // is left intact, and the quoted text is visible for the user to annotate.
    {
        CHECK(w.insertAiText("alpha beta gamma\n", nullptr));
        settle();
        Fl_Text_Buffer *buf = w.activeTab()->editor->buffer();
        CHECK(buf != nullptr);
        buf->select(6, 10);                         // "beta"
        int s1 = 0, e1 = 0;
        CHECK(buf->selection_position(&s1, &e1));
        CHECK(s1 == 6 && e1 == 10);

        const std::wstring log = (g_smokeRoot / "ai_chat.txt").wstring();
        DeleteFileW(log.c_str());                   // clean slate

        MainWindowSmokeAccess::quoteToAiChat(w, "beta");
        settle();

        // Quoted into the input box, nothing sent.
        CHECK(w.m_aiChat != nullptr);
        if (w.m_aiChat)
            CHECK(w.m_aiChat->currentInputText() == "beta");
        // No user turn was appended: the chat log file was never created.
        std::error_code ec;
        CHECK(!fs::exists(log, ec));
        CHECK(!ec);
        // Original selection survives (caller does not clear it).
        int s2 = 0, e2 = 0;
        CHECK(buf->selection_position(&s2, &e2));
        CHECK(s2 == 6 && e2 == 10);
        // Repeated quotes accumulate on new lines rather than overwriting.
        MainWindowSmokeAccess::quoteToAiChat(w, "gamma");
        if (w.m_aiChat)
            CHECK(w.m_aiChat->currentInputText() == "beta\ngamma");
        CHECK(!fs::exists(log, ec));
    }

    // ---- ai.send / ai.get(after): wait for THIS question's reply ----------
    {
        const std::wstring log = (g_smokeRoot / "ai_chat.txt").wstring();
        DeleteFileW(log.c_str());   // clean slate in the isolated smoke log

        std::map<std::string, OpValue> aiSendArgs;
        aiSendArgs["text"] = OpValue::makeStr("first question");
        OpOutcome sent = call("ai.send", aiSendArgs);
        CHECK(sent.ok);
        CHECK(sent.value.kind() == OpValue::Kind::Int);
        const long long sentOffset = sent.value.getInt();
        CHECK(sentOffset >= 0);

        // No assistant reply yet -> after=offset returns empty; plain get too.
        std::map<std::string, OpValue> aiGetArgs;
        aiGetArgs["after"] = OpValue::makeInt(sentOffset);
        OpOutcome pending = call("ai.get", aiGetArgs);
        CHECK(pending.ok);
        CHECK(pending.value.getString().empty());
        OpOutcome noneYet = call("ai.get", {});
        CHECK(noneYet.ok);
        CHECK(noneYet.value.getString().empty());

        // Simulate the AI panel committing a reply for that question.
        const std::string reply = ai_chat_log::serializeTurn("assistant", nullptr, "answer one");
        CHECK(ai_chat_log::appendBlockChecked(log, reply));

        OpOutcome got = call("ai.get", aiGetArgs);
        CHECK(got.ok);
        CHECK_EQ(got.value.getString(), std::string("answer one"));
        OpOutcome gotLast = call("ai.get", {});
        CHECK(gotLast.ok);
        CHECK_EQ(gotLast.value.getString(), std::string("answer one"));

        // A second question: after its offset, the OLD answer must not leak.
        std::map<std::string, OpValue> aiSendArgs2;
        aiSendArgs2["text"] = OpValue::makeStr("second question");
        OpOutcome sent2 = call("ai.send", aiSendArgs2);
        CHECK(sent2.ok);
        const long long offset2 = sent2.value.getInt();
        CHECK(offset2 > sentOffset);
        std::map<std::string, OpValue> aiGetArgs2;
        aiGetArgs2["after"] = OpValue::makeInt(offset2);
        OpOutcome pending2 = call("ai.get", aiGetArgs2);
        CHECK(pending2.ok);
        CHECK(pending2.value.getString().empty());  // not the stale "answer one"
    }

    // ---- edit lock: see test_host_lua_ops_locked() (fresh window) ---------
    w.hide();
    settle();
}

// The lock half of the m025 gate runs on its own window: the preview-only
// mode is per-window state, and reusing the ops window (which has already
// been through run/console/script calls) does not reproduce the product's
// entry conditions.
static void test_host_lua_ops_locked()
{
    HostRegistry &reg = HostRegistry::instance();
    auto call = [&reg](const char *name, std::map<std::string, OpValue> args) {
        return reg.dispatch(name, args);
    };
    auto docText = [&]() {
        OpOutcome o = call("doc.get_text", {});
        return o.ok ? o.value.getString() : std::string("<ERR>");
    };

    const fs::path savedFile = fs::temp_directory_path() /
        ("pecia-smoke-locked-save-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()) + ".md");
    {
        std::ofstream out(savedFile, std::ios::binary | std::ios::trunc);
        out << "initial\n";
    }
    SmokeMainWindow w(800, 600, "smoke-lua-ops-lock");
    w.show();
    settle();
    CHECK(w.activeTab() && w.activeTab()->doc);
    if (w.activeTab() && w.activeTab()->doc)
        CHECK(w.activeTab()->doc->loadFile(savedFile.string().c_str()));
    CHECK(w.insertAiText("# Locked ops sample\n\nBody text.\n", nullptr));
    settle();
    const std::string before = docText();

    // console.set below writes script.last.txt next to the exe even while the
    // edit lock is on. Restore the user's Lua draft on every exit path so the
    // shared build/ directory is never left with the test sentinel string.
    std::string originalDraft;
    if (OpOutcome pre = call("console.get", {}); pre.ok)
        originalDraft = pre.value.getString();
    ScopedLuaDraftFile restore{reg, originalDraft};

    MainWindow::cbTogglePreviewOnly(&w, &w);   // 与 test_preview_only_edit_lock 同法
    settle();
    Editor *ed = findEditor(&w);
    CHECK(ed && ed->doc() && ed->doc()->isEditLocked());

    std::map<std::string, OpValue> a;
    a["code"] = OpValue::makeStr("return 'x'");
    // lua.run may modify the buffer and remains gated. lua.validate only
    // compiles, and script.run's availability is governed by its own handler;
    // preview lock must not disable non-document operations.
    {
        OpOutcome o = call("lua.run", a);
        CHECK(!o.ok);
        CHECK(o.err.find("perm_denied:") == 0);
    }
    {
        OpOutcome o = call("lua.validate", a);
        CHECK(o.ok);
        const OpValue *valid = o.value.find("ok");
        CHECK(valid && valid->getBool());
    }
    {
        std::map<std::string, OpValue> sa;
        sa["name"] = OpValue::makeStr("no-such-script-xyz");
        OpOutcome o = call("script.run", sa);
        CHECK(!o.ok);
        CHECK(o.err.find("perm_denied:") == 0);
    }
    CHECK(docText() == before);
    a["code"] = OpValue::makeStr("overwritten while locked");
    OpOutcome s = call("console.set", a);
    CHECK(s.ok);
    CHECK(docText() == before);
    CHECK(call("tab.list", {}).ok);

    OpOutcome saved = call("doc.save", {});
    CHECK(saved.ok);
    if (saved.ok) {
        const OpValue *savedFlag = saved.value.find("saved");
        CHECK(savedFlag && savedFlag->getBool());
        CHECK(w.activeTab() && !w.activeTab()->doc->isDirty());
        std::ifstream in(savedFile, std::ios::binary);
        const std::string disk((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        CHECK(disk == before);
    }
    if (w.activeTab() && w.activeTab()->doc)
        w.activeTab()->doc->setReadOnly(true);
    OpOutcome readOnlySave = call("doc.save", {});
    CHECK(!readOnlySave.ok);
    CHECK(readOnlySave.err.find("perm_denied:") == 0);
    if (w.activeTab() && w.activeTab()->doc)
        w.activeTab()->doc->setReadOnly(false);

    w.hide();
    settle();
    std::error_code ec;
    fs::remove(savedFile, ec);
}

static void test_lua_wait_guard_rejects_concurrent_edit()
{
    std::fprintf(stderr, "[gate] lua_wait_guard_content_rev\n");
    SmokeMainWindow w(900, 650, "smoke-lua-guard-rev");
    Editor *ed = MainWindowSmokeAccess::activeEditor(w);
    CHECK(ed != nullptr);
    if (!ed || !ed->doc()) return;

    ed->buffer()->text("script snapshot\n");
    auto guard = MainWindowSmokeAccess::luaGuard(w);
    std::string why;
    CHECK(MainWindowSmokeAccess::validLuaGuard(w, guard, &why));

    // Restyle/cursor movement is not a content edit and must not invalidate
    // a suspended script.
    ed->buffer()->tab_distance(4);
    CHECK(MainWindowSmokeAccess::validLuaGuard(w, guard, &why));

    ed->buffer()->insert(ed->buffer()->length(), "USER-EDIT");
    CHECK(!MainWindowSmokeAccess::validLuaGuard(w, guard, &why));
    CHECK(why == "document_edited_during_wait");
    CHECK(w.activeDocumentText() == "script snapshot\nUSER-EDIT");
    w.hide();
}

static void test_active_document_text_is_length_faithful()
{
    std::fprintf(stderr, "[gate] active_document_text_length\n");
    SmokeMainWindow w(900, 650, "smoke-active-text-nul");
    Editor *ed = MainWindowSmokeAccess::activeEditor(w);
    CHECK(ed != nullptr);
    if (!ed) return;

    // FLTK insert() rejects a string whose FIRST byte is NUL, so use inputs
    // that can actually be established through the public buffer API.
    const std::string cases[] = {
        std::string("before\0after", 12),
        std::string("after\0", 6),
    };
    for (const std::string& expected : cases) {
        Fl_Text_Buffer *buf = ed->buffer();
        buf->remove(0, buf->length());
        buf->insert(0, expected.data(), static_cast<int>(expected.size()));
        // Preview, outline and standalone export share this accessor. A
        // C-string construction silently drops every byte after NUL.
        CHECK(w.activeDocumentText() == expected);
        CHECK(w.hasPreviewContent());
    }

    HostRegistry &reg = HostRegistry::instance();
    auto call = [&reg](const char *name, std::map<std::string, OpValue> args) {
        return reg.dispatch(name, args);
    };
    const std::string original = std::string("alpha\0KEEP-TAIL", 15);
    Fl_Text_Buffer *buf = ed->buffer();
    buf->remove(0, buf->length());
    buf->insert(0, original.data(), static_cast<int>(original.size()));
    OpOutcome found = call("find.all", {{"needle", OpValue::makeStr("KEEP-TAIL")}});
    CHECK(found.ok);
    OpOutcome replaced = call("doc.replace_all", {
        {"search", OpValue::makeStr("alpha")},
        {"replace", OpValue::makeStr("BETA")},
    });
    CHECK(!replaced.ok);
    CHECK(replaced.err.rfind("bad_arg:", 0) == 0);
    OpOutcome edited = call("doc.apply_edit", {
        {"start", OpValue::makeInt(5)},
        {"old_text", OpValue::makeStr("KEEP")},
        {"new_text", OpValue::makeStr("STAY")},
    });
    CHECK(!edited.ok);
    CHECK(edited.err.rfind("bad_arg:", 0) == 0);
    CHECK(w.activeDocumentText() == original);
    w.hide();
}

// ---------------------------------------------------------------------------
// doc.get_text must hand back the buffer byte-for-byte. The MCP loop is
// read -> build an anchor from what you read -> doc.apply_edit, so any
// rewriting of line ends on the read side silently breaks the write side.
// The LF case alone does not prove the fix: the bug that lived here dropped
// '\n' and kept '\r', so only a CRLF document shows the two behaviours
// differing.
// ---------------------------------------------------------------------------
static void test_doc_get_text_is_byte_faithful()
{
    const fs::path crlfPath = fs::temp_directory_path() /
        ("pecia_smoke_gettext_crlf_" + std::to_string(GetCurrentProcessId()) +
         "_" + std::to_string(GetTickCount64()) + ".md");
    HostRegistry &reg = HostRegistry::instance();
    auto call = [&reg](const char *name, std::map<std::string, OpValue> args) {
        return reg.dispatch(name, args);
    };

    // The registry is a PROCESS singleton: the most recently constructed
    // MainWindow owns its entries (a window's teardown removes them). So
    // each part below uses its own window and the parts run one after the
    // other, never nested.
    {
        // LF document written through the host itself
        SmokeMainWindow w(900, 650, "smoke-get-text-lf");
        w.show();
        settle();

        CHECK(w.insertAiText("# One\n\nTwo\n", nullptr));
        settle();
        {
            OpOutcome o = call("doc.get_text", {});
            CHECK(o.ok);
            CHECK(o.value.getString() == "# One\n\nTwo\n");
        }

        // Unsafe Windows paths must be rejected before the dirty-document
        // guard; otherwise the caller cannot tell a bad path from a save conflict.
        const char *unsafePaths[] = {
            R"(C:\work\CON\file.txt)",
            R"(C:\work\a.txt:stream)",
            R"(C:\work\a.txt.)"
        };
        for (const char *unsafePath : unsafePaths) {
            std::map<std::string, OpValue> badArgs;
            badArgs["path"] = OpValue::makeStr(unsafePath);
            const OpOutcome bad = call("doc.open", badArgs);
            CHECK(!bad.ok);
            CHECK(bad.err.rfind("bad_arg:", 0) == 0);
        }

        // doc.open must REFUSE while the active document has unsaved
        // changes: it may neither discard them silently, nor hand the file
        // to a SECOND Pecia process (which would leave the agent editing the
        // old document while another window shows the new one - and, for a
        // non-product exe like this test, would spawn a copy of the test
        // itself, which spawned another copy...).
        const fs::path& p = crlfPath;
        {
            std::ofstream o(p, std::ios::binary | std::ios::trunc);
            o << "# Line one\r\n\r\nSecond body\r\n";
        }
        std::map<std::string, OpValue> a;
        a["path"] = OpValue::makeStr(p.string());
        OpOutcome refused = call("doc.open", a);
        CHECK(!refused.ok);
        CHECK(refused.err.find("unsaved_changes") != std::string::npos);
        {
            // ... and the document is untouched.
            OpOutcome o = call("doc.get_text", {});
            CHECK(o.ok);
            CHECK(o.value.getString() == "# One\n\nTwo\n");
        }
        std::error_code ec;
        fs::remove(p, ec);
        w.hide();
        settle();
    }

    {
        // CRLF document loaded from disk: line ends must come back intact.
        // A FRESH window, so the document is clean and doc.open may replace
        // it in place.
        SmokeMainWindow w(900, 650, "smoke-get-text-crlf");
        w.show();
        settle();

        const fs::path& p = crlfPath;
        {
            std::ofstream o(p, std::ios::binary | std::ios::trunc);
            o << "# Line one\r\n\r\nSecond body\r\n";
        }
        std::map<std::string, OpValue> a;
        a["path"] = OpValue::makeStr(p.string());
        OpOutcome opened = call("doc.open", a);
        CHECK(opened.ok);
        settle();

        OpOutcome o = call("doc.get_text", {});
        CHECK(o.ok);
        const std::string got = o.value.getString();
        CHECK(got == "# Line one\r\n\r\nSecond body\r\n");

        // the read/edit loop on the exact bytes just read: apply_edit locates
        // the edit AT the anchor, so the anchor starts where old_text starts
        std::map<std::string, OpValue> e;
        e["old_text"] = OpValue::makeStr("Second body");
        e["new_text"] = OpValue::makeStr("Second BODY");
        e["anchor"] = OpValue::makeStr("Second body\r\n");
        OpOutcome ed = call("doc.apply_edit", e);
        CHECK(ed.ok);
        OpOutcome again = call("doc.get_text", {});
        CHECK(again.value.getString() == "# Line one\r\n\r\nSecond BODY\r\n");

        // a byte window must not invent or drop anything either
        std::map<std::string, OpValue> win;
        win["start"] = OpValue::makeInt(2);
        win["length"] = OpValue::makeInt(9);
        OpOutcome part = call("doc.get_text", win);
        CHECK(part.ok);
        CHECK(part.value.getString() == "Line one\r");

        std::error_code ec;
        fs::remove(p, ec);
        w.hide();
        settle();
    }
}

// ---------------------------------------------------------------------------
// m026 gate: the script run that the menu defers by one event-loop tick must
// stop when the window that armed it is gone. ~MainWindow cannot revoke that
// timeout (its data is a heap struct, not `this`), so the liveness token is
// the only guard. Half A proves the plumbing really fires - without it half B
// would pass vacuously if someone made the callback always skip.
// ---------------------------------------------------------------------------
static void test_deferred_script_run_stops_with_window()
{
    static char rel[] = "01.No/01_number_dot";   // a shipped root-group script
    auto bufferOf = [](MainWindow *w) -> Fl_Text_Buffer * {
        Editor *ed = findEditor(w);
        return (ed && ed->doc()) ? ed->doc()->buffer() : nullptr;
    };
    auto textOf = [](Fl_Text_Buffer *b) {
        return b ? std::string(b->text_range(0, b->length())) : std::string();
    };

    // ---- A: live window, the deferred run lands on the next tick ---------
    {
        SmokeMainWindow w(800, 600, "smoke-defer-alive");
        w.show();
        settle();
        w.user_data(&w);
        CHECK(w.insertAiText("abc\ndef\n", nullptr));
        settle();
        Fl_Text_Buffer *buf = bufferOf(&w);
        CHECK(buf != nullptr);
        if (buf) buf->select(0, buf->length());
        MainWindow::cbRunScript(&w, rel);        // arms add_timeout(0.0, ...)
        settle(0.2);
        const std::string after = textOf(buf);
        // The numbering script really ran: both lines gained their index.
        CHECK(after == "1. abc\n2. def\n");
        w.hide();
        settle();
    }

    // ---- B: window dies before the tick; the token must stop it ----------
    {
        MainWindow *w = new SmokeMainWindow(800, 600, "smoke-defer-dead");
        w->show();
        settle();
        w->user_data(w);
        CHECK(w->insertAiText("abc\ndef\n", nullptr));
        settle();
        MainWindow::cbRunScript(w, rel);
        delete w;                                // freed before the deferred tick
        // Take the window's heap block back and fill it: a late tick that
        // ignores the token must then read loud garbage instead of intact
        // stale members (measured: without this, the crash rate is 1/10).
        const std::vector<char> scrub(1u << 20, '\x41');
        settle(0.2);
        Fl::wait(0.2);
        CHECK(!scrub.empty());
    }

    // The event loop and a fresh window must still be sound afterwards.
    SmokeMainWindow after(700, 500, "smoke-defer-after");
    after.show();
    settle();
    CHECK(after.visible());
    after.hide();
    settle();
}

// ---------------------------------------------------------------------------
// m025 M5: the dialogs a script opens must be MEASURABLE and DRIVABLE from
// the host registry - that is the whole reason Pecia hosts them instead of
// letting Lua pop a Win32 box.
// ---------------------------------------------------------------------------
static void test_script_dialog_measurement()
{
    HostRegistry &reg = HostRegistry::instance();
    auto call = [&reg](const char *name, std::map<std::string, OpValue> args) {
        return reg.dispatch(name, args);
    };

    SmokeMainWindow w(800, 600, "smoke-ui-measure");
    w.show();
    settle();

    PromptDialog dlg("Prompt", "Give a name", "abc",
                     w.themePtr(), w.uiFontSizeForDialogs());
    dlg.show();
    settle();

    // ---- ui.windows sees it ------------------------------------------------
    OpOutcome ws = call("ui.windows", {});
    CHECK(ws.ok);
    int dlgId = -1;
    for (const OpValue &e : ws.value.list()) {
        const OpValue *kind = e.find("kind");
        const OpValue *id = e.find("id");
        if (kind && kind->getString() == "input" && id) dlgId = (int)id->getInt();
    }
    CHECK(dlgId >= 0);
    if (dlgId < 0) { dlg.hide(); settle(); return; }

    // ---- ui.inspect returns the real tree with usable paths ----------------
    std::map<std::string, OpValue> ia;
    ia["id"] = OpValue::makeInt(dlgId);
    OpOutcome ins = call("ui.inspect", ia);
    CHECK(ins.ok);
    int inputPathDepth = -1, okButtons = 0;
    std::vector<OpValue> inputPath;
    for (const OpValue &node : ins.value.list()) {
        const OpValue *cls = node.find("class");
        const OpValue *pth = node.find("path");
        const OpValue *lab = node.find("label");
        const OpValue *val = node.find("value");
        if (!cls || !pth) continue;
        if (cls->getString() == "Fl_Input" ||
            cls->getString() == "ThemedInput") {
            inputPathDepth = (int)pth->list().size();
            inputPath = pth->list();
            if (val) CHECK(val->getString() == "abc");
        }
        if (lab && lab->getString() == "OK") ++okButtons;
    }
    CHECK(inputPathDepth == 1);          // one path level under the window
    CHECK(okButtons >= 1);               // the OK button is addressable

    // ---- ui.send type writes into the input, visible on re-inspect ---------
    if (!inputPath.empty()) {
        std::map<std::string, OpValue> sa;
        OpValue p = OpValue::makeList();
        for (const OpValue &v : inputPath) p.push(v);
        sa["id"] = OpValue::makeInt(dlgId);
        sa["path"] = std::move(p);
        sa["event"] = OpValue::makeStr("type");
        sa["text"] = OpValue::makeStr("XYZ");
        OpOutcome s = call("ui.send", sa);
        CHECK(s.ok);
        OpOutcome ins2 = call("ui.inspect", ia);
        bool seen = false;
        for (const OpValue &node : ins2.value.list()) {
            const OpValue *cls = node.find("class");
            const OpValue *val = node.find("value");
            if (cls && (cls->getString() == "Fl_Input" ||
                        cls->getString() == "ThemedInput") && val &&
                val->getString() == "abcXYZ") seen = true;
        }
        CHECK(seen);
    }

    // ---- ui.pixel reads the dialog off-screen (no foreground needed) ------
    {
        std::map<std::string, OpValue> pa;
        pa["id"] = OpValue::makeInt(dlgId);
        pa["x"] = OpValue::makeInt(4);
        pa["y"] = OpValue::makeInt(4);
        OpOutcome px = call("ui.pixel", pa);
        CHECK(px.ok);
        const std::string hex = px.value.getString();
        CHECK(hex.size() == 7 && hex[0] == '#');
    }

    // ---- ui.wait: present now, gone after hide ----------------------------
    {
        std::map<std::string, OpValue> wa;
        wa["title"] = OpValue::makeStr("Prompt");
        wa["timeout_ms"] = OpValue::makeInt(200);
        OpOutcome t1 = call("ui.wait", wa);
        CHECK(t1.ok && t1.value.find("seen") && t1.value.find("seen")->getBool());

        dlg.hide();
        settle();
        std::map<std::string, OpValue> wb;
        wb["id"] = OpValue::makeInt(dlgId);
        wb["timeout_ms"] = OpValue::makeInt(200);
        OpOutcome t2 = call("ui.wait", wb);
        CHECK(t2.ok && t2.value.find("seen") && t2.value.find("seen")->getBool());
    }

    // ---- hidden but alive: the id still reads, visible=false --------------
    // (unregistration is the destructor's job - a hidden dialog is a real
    // widget tree an agent may still want to inspect.)
    {
        std::map<std::string, OpValue> ia2;
        ia2["id"] = OpValue::makeInt(dlgId);
        OpOutcome again = call("ui.inspect", ia2);
        CHECK(again.ok);
        bool anyVisible = false;
        for (const OpValue &node : again.value.list()) {
            const OpValue *v = node.find("visible");
            if (v && v->getBool()) anyVisible = true;
        }
        CHECK(!anyVisible);
    }

    w.hide();
    settle();
}

static std::string readSmallFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

static bool writeSmallFile(const fs::path &path, const std::string &bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(bytes.data(), (std::streamsize)bytes.size());
    return out.good();
}

class TwoResponseImageServer {
public:
    TwoResponseImageServer()
    {
        m_wsaOk = WSAStartup(MAKEWORD(2, 2), &m_wsa) == 0;
        if (!m_wsaOk) return;
        m_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_listen == INVALID_SOCKET) return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(m_listen, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
            listen(m_listen, 2) != 0)
            return;
        int len = sizeof(addr);
        if (getsockname(m_listen, reinterpret_cast<sockaddr *>(&addr), &len) != 0)
            return;
        m_port = ntohs(addr.sin_port);
        m_thread = std::thread([this] { run(); });
    }

    ~TwoResponseImageServer()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_releaseFirst = true;
        }
        m_cv.notify_all();
        if (m_listen != INVALID_SOCKET) closesocket(m_listen);
        if (m_thread.joinable()) m_thread.join();
        if (m_wsaOk) WSACleanup();
    }

    bool started() const { return m_port != 0; }
    std::string url(const std::string &name) const
    {
        return "http://127.0.0.1:" + std::to_string(m_port) + "/" + name;
    }
    bool waitForFirst(DWORD timeoutMs = 5000)
    {
        return waitFlag(m_firstSeen, timeoutMs);
    }
    bool waitForSecond(DWORD timeoutMs = 5000)
    {
        return waitFlag(m_secondSeen, timeoutMs);
    }
    bool waitForFirstDone(DWORD timeoutMs = 5000)
    {
        return waitFlag(m_firstDone, timeoutMs);
    }
    void releaseFirst()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_releaseFirst = true;
        }
        m_cv.notify_all();
    }

private:
    static void readRequest(SOCKET s)
    {
        char buf[4096];
        size_t used = 0;
        while (used + 1 < sizeof(buf)) {
            const int got = recv(s, buf + used, (int)(sizeof(buf) - used - 1), 0);
            if (got <= 0) return;
            used += (size_t)got;
            buf[used] = '\0';
            if (std::strstr(buf, "\r\n\r\n")) return;
        }
    }

    static bool sendAll(SOCKET s, const std::string &data)
    {
        size_t sent = 0;
        while (sent < data.size()) {
            const int n = send(s, data.data() + sent,
                               (int)(data.size() - sent), 0);
            if (n <= 0) return false;
            sent += (size_t)n;
        }
        return true;
    }

    static void sendResponse(SOCKET s, const std::string &body)
    {
        const std::string header =
            "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
        sendAll(s, header + body);
        shutdown(s, SD_SEND);
    }

    void signal(bool &flag)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            flag = true;
        }
        m_cv.notify_all();
    }

    bool waitFlag(bool &flag, DWORD timeoutMs)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        return m_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                             [&flag] { return flag; });
    }

    void run()
    {
        SOCKET first = accept(m_listen, nullptr, nullptr);
        if (first == INVALID_SOCKET) return;
        readRequest(first);
        signal(m_firstSeen);

        SOCKET second = accept(m_listen, nullptr, nullptr);
        if (second == INVALID_SOCKET) {
            closesocket(first);
            signal(m_firstDone);
            return;
        }
        readRequest(second);
        sendResponse(second, "NEW");
        signal(m_secondSeen);
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait_for(lock, std::chrono::seconds(5), [this] {
                return m_releaseFirst;
            });
        }
        sendResponse(first, "OLD");
        closesocket(first);
        closesocket(second);
        signal(m_firstDone);
    }

    WSADATA m_wsa{};
    bool m_wsaOk = false;
    SOCKET m_listen = INVALID_SOCKET;
    unsigned short m_port = 0;
    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_firstSeen = false;
    bool m_secondSeen = false;
    bool m_firstDone = false;
    bool m_releaseFirst = false;
};

static void test_remote_image_url_identity()
{
    std::fprintf(stderr, "[gate] remote_image_url_identity\n");
    const std::string tag = std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(GetTickCount64());
    const std::string a = "https://remote-name-test.invalid/a/logo.png?t=" + tag;
    const std::string b = "https://remote-name-test.invalid/b/logo.png?t=" + tag;
    const fs::path cacheA(remote_image_cache_file(a));
    const fs::path cacheB(remote_image_cache_file(b));
    const fs::path dir = g_smokeRoot / "temp" / ("remote-image-names-" + tag);
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    ensure_remote_image_cache_dir();
    CHECK(writeSmallFile(cacheA, "OLD"));
    CHECK(writeSmallFile(cacheB, "NEW"));

    auto container = std::make_shared<MyContainer>();
    container->set_asset_dir(dir.string());
    container->load_image(a.c_str(), nullptr, false);
    container->load_image(b.c_str(), nullptr, false);

    CHECK(fs::exists(dir / "logo.png"));
    CHECK(fs::exists(dir / "logo_2.png"));
    CHECK(readSmallFile(dir / "logo.png") == "OLD");
    CHECK(readSmallFile(dir / "logo_2.png") == "NEW");
    CHECK(container->image_open_target(a) == (dir / "logo.png").string());
    CHECK(container->image_open_target(b) == (dir / "logo_2.png").string());

    fs::remove(cacheA, ec);
    fs::remove(cacheB, ec);
    fs::remove_all(dir, ec);
}

static void test_remote_image_generation_gate()
{
    std::fprintf(stderr, "[gate] remote_image_generation\n");
    TwoResponseImageServer server;
    CHECK(server.started());
    if (!server.started()) return;

    const std::string tag = std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(GetTickCount64());
    const std::string url = server.url("logo.png?t=" + tag);
    const fs::path cache(remote_image_cache_file(url));
    const fs::path dir = g_smokeRoot / "temp" / ("remote-image-generation-" + tag);
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir);
    fs::remove(cache, ec);

    auto container = std::make_shared<MyContainer>();
    container->set_asset_dir(dir.string());
    container->load_image(url.c_str(), nullptr, false);
    const bool firstSeen = server.waitForFirst();
    CHECK(firstSeen);
    if (firstSeen) {
        container->clear_images();
        container->load_image(url.c_str(), nullptr, false);
        const bool secondSeen = server.waitForSecond();
        CHECK(secondSeen);
        if (secondSeen) {
            bool newArrived = false;
            for (int i = 0; i < 500 && !newArrived; ++i) {
                Fl::wait(0.01);
                newArrived = readSmallFile(dir / "logo.png") == "NEW";
            }
            CHECK(newArrived);
            server.releaseFirst();
            CHECK(server.waitForFirstDone());
            Fl::wait(0.5);
            CHECK(readSmallFile(dir / "logo.png") == "NEW");
            CHECK(readSmallFile(cache) == "NEW");
        }
    }

    fs::remove(cache, ec);
    fs::remove_all(dir, ec);
}

static void test_outline_selection_refresh()
{
    Fl_Window host(300, 500);
    SidePanel panel(0, 0, 300, 500);
    host.add(&panel);
    host.show();
    panel.setTab(SidePanel::Outline);

    const std::vector<std::string> labels{"Alpha", "Beta", "Gamma"};
    const std::vector<int> levels{1, 1, 1};
    const std::vector<std::string> ids{"toc-0", "toc-1", "toc-2"};
    panel.setOutline(labels, levels, ids, {});
    panel.rowClicked(1, 1000);
    const std::string selected = panel.selectedHeadingKey();
    CHECK(!selected.empty());

    const std::vector<std::string> inserted{"New", "Alpha", "Beta", "Gamma"};
    const std::vector<std::string> insertedIds{"toc-0", "toc-1", "toc-2", "toc-3"};
    panel.setOutline(inserted, levels, insertedIds, {});
    CHECK(panel.selectedHeadingKey() == selected);

    panel.setOutline({"Other"}, {1}, {"toc-0"}, {});
    CHECK(panel.selectedHeadingKey().empty());

    panel.setOutline(labels, levels, ids, {});
    panel.rowClicked(1, 1000);
    CHECK(!panel.selectedHeadingKey().empty());
    panel.setCurrentPath("C:\\changed-document.md");
    CHECK(panel.selectedHeadingKey().empty());
    host.hide();
}

static void test_preview_scroll_anchor()
{
    PreviewPanel panel;
    panel.view()->resize(0, 0, 800, 600);
    int applied = 0;
    panel.setHeadingsCallback(
        [&](const std::vector<PreviewHeading> &) { ++applied; });
    auto scrollRange = [&]() {
        const int range = panel.view()->content_height() - panel.view()->h();
        return range > 0 ? range : 1;
    };
    auto scrollRatio = [&]() {
        return (float)panel.view()->scroll_y() / (float)scrollRange();
    };
    auto waitForApplied = [&](int count) {
        for (int i = 0; i < 500 && applied < count; ++i) settle(0.01);
        return applied >= count;
    };
    auto permilleDelta = [](float a, float b) {
        int d = (int)(a * 1000.0f) - (int)(b * 1000.0f);
        return d < 0 ? -d : d;
    };

    std::string md;
    for (int i = 0; i < 60; ++i)
        md += "Paragraph " + std::to_string(i) + " has enough text to wrap across several lines.\n\n";
    panel.renderAsync(md, "", "", false);
    CHECK(waitForApplied(1));
    CHECK(panel.view()->content_height() > panel.view()->h() * 2);
    panel.view()->scroll_to((int)(0.25f * scrollRange()));
    const float before = scrollRatio();
    CHECK(before > 0.20f && before < 0.30f);

    std::string refreshedMd;
    for (int i = 0; i < 120; ++i)
        refreshedMd += "Refreshed paragraph " + std::to_string(i) +
                       " changes the total and scrollable heights.\n\n";
    panel.renderAsync(refreshedMd, "", "", false);
    CHECK(waitForApplied(2));
    const float afterRefresh = scrollRatio();
    std::fprintf(stderr, "preview refresh anchor: %.4f->%.4f\n", before, afterRefresh);
    CHECK(permilleDelta(afterRefresh, before) <= 20);

    panel.setFontScale(panel.fontScale() + 0.5f);
    const float afterScale = scrollRatio();
    std::fprintf(stderr, "preview scale anchor: %.4f->%.4f\n", afterRefresh, afterScale);
    CHECK(permilleDelta(afterScale, before) <= 20);
}

static void test_scroll_sync_reaches_preview_bottom()
{
    std::fprintf(stderr, "[gate] scroll_sync_range\n");
    SmokeMainWindow w(1000, 700, "smoke-scroll-sync-range");
    w.show();
    settle();
    w.newFile();
    std::string md = "# Sync bottom\n\n";
    for (int i = 0; i < 300; ++i) md += "Paragraph " + std::to_string(i) + "\n\n";
    CHECK(w.insertAiText(md));
    if (!w.previewPanel()) MainWindow::cbTogglePreview(&w, &w);
    settle(0.2);
    for (int i = 0; i < 500; ++i) {
        if (w.previewPanel() && w.previewPanel()->hasContent() &&
            w.previewPanel()->scrollRange() > 0)
            break;
        settle(0.01);
    }
    auto *panel = w.previewPanel();
    CHECK(panel && panel->view());
    if (!panel || !panel->view()) return;
    for (int stable = 0; stable < 20; ++stable) {
        const int first = panel->scrollRange();
        settle(0.05);
        if (first > 0 && first == panel->scrollRange()) break;
    }

    auto *editor = MainWindowSmokeAccess::activeEditor(w);
    CHECK(editor != nullptr);
    if (editor) editor->setVerticalScrollRatio(0.8f);
    for (int stable = 0; stable < 20 && editor &&
         (editor->verticalScrollRatio() < 0.79f ||
          editor->verticalScrollRatio() > 0.81f); ++stable)
        settle(0.05);

    MainWindowSmokeAccess::restoreScrollSync(w, true);
    MainWindowSmokeAccess::runScrollSync(w);
    settle(0.1);
    const int range = panel->scrollRange();
    const int actual = panel->view()->scroll_y();
    const float editorRatio = editor ? editor->verticalScrollRatio() : 0.0f;
    const float ratio = range > 0 ? (float)actual / (float)range : 0.0f;
    std::fprintf(stderr, "scroll sync: range=%d actual=%d editor=%.4f ratio=%.4f\n",
                 range, actual, editorRatio, ratio);
    CHECK(ratio > 0.78f && ratio < 0.82f);
    MainWindowSmokeAccess::restoreScrollSync(w, false);
    w.hide();
    settle(0.1);
}

static void test_zoom_anchor(ScopedConfigBackup &cfgBackup)
{
    cfgBackup.forceSetting("preview_scroll_sync", "0");
    cfgBackup.forceSetting("multi_tab", "0");
    cfgBackup.forceSetting("ui_font_size", "13");
    cfgBackup.forceSetting("editor_zoom_size", "0");
    SmokeMainWindow w(1000, 700, "smoke-zoom-anchor");
    w.show();
    w.newFile();
    std::string md;
    for (int i = 0; i < 160; ++i) {
        md += "## Section " + std::to_string(i) + "\n\n";
        md += "A long paragraph with enough words to wrap differently when the editor "
              "and preview font sizes change.\n\n";
    }
    CHECK(w.insertAiText(md, nullptr));
    if (!w.previewPanel()) MainWindow::cbTogglePreview(&w, &w);
    settle(0.2);
    for (int i = 0; i < 500; ++i) {
        if (w.previewPanel() && w.previewPanel()->hasContent() &&
            w.previewPanel()->view()->content_height() > w.previewPanel()->view()->h())
            break;
        settle(0.01);
    }
    CHECK(w.previewPanel() != nullptr);
    CHECK(w.activeTab() != nullptr);
    if (!w.previewPanel() || !w.activeTab()) return;

    MainWindow::cbToggleScrollSync(&w, &w);
    Editor *editor = w.activeTab()->editor;
    editor->scroll(400, 0);
    for (int i = 0; i < 100; ++i) {
        settle(0.02);
        if (w.previewPanel()->view()->scroll_y() > 0) break;
    }
    const float editorBefore = editor->verticalScrollRatio();
    CHECK(editorBefore > 0.05f && editorBefore < 0.95f);

    auto previewScrollRange = [](ViewWidget *view) {
        const int range = view->content_height() - view->h();
        return range > 0 ? range : 1;
    };
    auto previewScrollRatio = [&]() {
        return (float)w.previewPanel()->view()->scroll_y() /
               (float)previewScrollRange(w.previewPanel()->view());
    };
    w.previewPanel()->view()->scroll_to((int)(0.25f * previewScrollRange(w.previewPanel()->view())));
    const float previewBefore = previewScrollRatio();
    CHECK(previewBefore > 0.20f && previewBefore < 0.30f);

    const int oldSize = w.fontSize();
    const int newSize = oldSize >= 48 ? 43 : oldSize + 5;
    w.setFontSize(newSize);
    CHECK(w.fontSize() == newSize);
    settle(0.4);
    const float editorAfter = editor->verticalScrollRatio();
    const float previewAfter = previewScrollRatio();
    auto permilleDelta = [](float a, float b) {
        int d = (int)(a * 1000.0f) - (int)(b * 1000.0f);
        return d < 0 ? -d : d;
    };
    std::fprintf(stderr,
                 "zoom anchor: editor %.4f->%.4f preview %.4f->%.4f size %d->%d\n",
                 editorBefore, editorAfter, previewBefore, previewAfter,
                 oldSize, newSize);
    CHECK(permilleDelta(editorAfter, editorBefore) <= 20);
    CHECK(permilleDelta(previewAfter, editorBefore) <= 20);
    w.hide();
}

// 第五轮复核 P2#5：滚动同步关闭时，缩放必须用预览自身的可滚动比例，
// 不能被陈旧的编辑区比例拽走。旧实现 setFontSize 无条件把编辑区
// verticalScrollRatio 传给 syncPreviewFontScale，仅预览/同步关闭时编辑区
// 隐藏或比例陈旧，缩放后预览被拉回编辑区位置。
static void test_zoom_anchor_sync_off(ScopedConfigBackup &cfgBackup)
{
    cfgBackup.forceSetting("preview_scroll_sync", "0");
    cfgBackup.forceSetting("multi_tab", "0");
    cfgBackup.forceSetting("ui_font_size", "13");
    cfgBackup.forceSetting("editor_zoom_size", "0");
    SmokeMainWindow w(1000, 700, "smoke-zoom-anchor-sync-off");
    w.show();
    w.newFile();
    std::string md;
    for (int i = 0; i < 160; ++i) {
        md += "## Section " + std::to_string(i) + "\n\n";
        md += "A long paragraph with enough words to wrap differently when the editor "
              "and preview font sizes change.\n\n";
    }
    CHECK(w.insertAiText(md, nullptr));
    if (!w.previewPanel()) MainWindow::cbTogglePreview(&w, &w);
    settle(0.2);
    for (int i = 0; i < 500; ++i) {
        if (w.previewPanel() && w.previewPanel()->hasContent() &&
            w.previewPanel()->view()->content_height() > w.previewPanel()->view()->h())
            break;
        settle(0.01);
    }
    CHECK(w.previewPanel() != nullptr);
    CHECK(w.activeTab() != nullptr);
    if (!w.previewPanel() || !w.activeTab()) { w.hide(); return; }

    // 明确保持滚动同步关闭（不开 cbToggleScrollSync）。
    MainWindowSmokeAccess::restoreScrollSync(w, false);

    auto previewScrollRange = [](ViewWidget *view) {
        const int range = view->content_height() - view->h();
        return range > 0 ? range : 1;
    };
    auto previewScrollRatio = [&]() {
        return (float)w.previewPanel()->view()->scroll_y() /
               (float)previewScrollRange(w.previewPanel()->view());
    };

    // 预览定在 0.25，编辑器滚到明显不同的位置（0.75）。
    w.previewPanel()->view()->scroll_to((int)(0.25f * previewScrollRange(w.previewPanel()->view())));
    Editor *editor = w.activeTab()->editor;
    editor->setVerticalScrollRatio(0.75f);
    settle(0.1);
    const float previewBefore = previewScrollRatio();
    const float editorBefore = editor->verticalScrollRatio();
    CHECK(previewBefore > 0.20f && previewBefore < 0.30f);
    CHECK(editorBefore > 0.70f && editorBefore < 0.80f);

    const int oldSize = w.fontSize();
    const int newSize = oldSize >= 48 ? 43 : oldSize + 5;
    w.setFontSize(newSize);
    settle(0.4);
    const float previewAfter = previewScrollRatio();
    auto permilleDelta = [](float a, float b) {
        int d = (int)(a * 1000.0f) - (int)(b * 1000.0f);
        return d < 0 ? -d : d;
    };
    std::fprintf(stderr,
                 "zoom anchor sync-off: editor %.4f preview %.4f->%.4f size %d->%d\n",
                 editorBefore, previewBefore, previewAfter, oldSize, newSize);
    CHECK(permilleDelta(previewAfter, previewBefore) <= 20);
    w.hide();
}

static void test_unnamed_draft_lifecycle()
{
    const std::string tag = std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(GetTickCount64());
    const fs::path scratch = fs::temp_directory_path() / ("pecia-smoke-drafts-" + tag);
    const fs::path draftRoot = scratch / "drafts";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    pecia::DraftStore drafts(draftRoot);

    {
        SmokeMainWindow w(800, 600, "smoke-drafts", draftRoot);
        w.show();
        CHECK(w.insertAiText("only an unnamed document", nullptr));
        settleElapsed(0.3);
        CHECK(drafts.scan().empty());
        CHECK(w.activeTab() != nullptr && w.activeTab()->draftSavePending);
        CHECK(w.activeTab() != nullptr && w.activeTab()->draftId.empty());
        settleElapsed(1.9);
        CHECK(w.activeTab() != nullptr);
        CHECK(w.activeTab() != nullptr && w.activeTab()->doc->isDirty());
        CHECK(w.activeTab() != nullptr && !w.activeTab()->draftId.empty());
        const auto saved = drafts.scan();
        CHECK(saved.size() == 1);
        if (saved.size() == 1) {
            pecia::DraftRecord restored;
            CHECK(drafts.load(saved[0], restored));
            CHECK(restored.text == "only an unnamed document");
        }

        ui::g_smokeConfirmResult = 2;
        CHECK(!w.checkSaveBeforeClose(0));
        CHECK(drafts.scan().size() == 1);
        HANDLE lockedDraft = CreateFileW(saved[0].wstring().c_str(),
                                         GENERIC_READ, FILE_SHARE_READ,
                                         nullptr, OPEN_EXISTING,
                                         FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(lockedDraft != INVALID_HANDLE_VALUE);
        ui::g_smokeConfirmResult = 1;
        CHECK(!w.checkSaveBeforeClose(0));
        CHECK(drafts.scan().size() == 1);
        CHECK(w.activeTab() != nullptr);
        CHECK(w.activeDocumentText() == "only an unnamed document");
        if (lockedDraft != INVALID_HANDLE_VALUE) CloseHandle(lockedDraft);
        CHECK(w.checkSaveBeforeClose(0));
        CHECK(drafts.scan().empty());
        settleElapsed(2.2);
        CHECK(drafts.scan().empty());
        CHECK(w.activeTab() != nullptr && w.activeTab()->draftId.empty());
        ui::g_smokeConfirmResult = -1;
        w.hide();
    }

    {
        SmokeMainWindow w(800, 600, "smoke-draft-clean", draftRoot);
        w.show();
        settleElapsed(2.2);
        CHECK(drafts.scan().empty());
        w.hide();
    }

    {
        SmokeMainWindow w(800, 600, "smoke-draft-replace", draftRoot);
        w.show();
        CHECK(w.insertAiText("recover before replacement", nullptr));
        settleElapsed(2.2);
        CHECK(drafts.scan().size() == 1);
        ui::g_smokeConfirmResult = 0;
        CHECK(!w.replaceActiveTabWithFile((scratch / "missing.txt").u8string().c_str()));
        ui::g_smokeConfirmResult = -1;
        CHECK(drafts.scan().size() == 1);

        const fs::path target = scratch / "existing.txt";
        {
            std::ofstream out(target, std::ios::binary | std::ios::trunc);
            out << "saved on disk\n";
        }
        CHECK(w.replaceActiveTabWithFile(target.u8string().c_str()));
        CHECK(drafts.scan().empty());
        w.hide();
    }

    {
        SmokeMainWindow w(800, 600, "smoke-draft-multiple", draftRoot);
        w.show();
        CHECK(w.insertAiText("first pending", nullptr));
        settleElapsed(0.3);
        const int first = w.activeTabIndex();
        CHECK(first >= 0);
        w.addTab(new Document(), "second");
        CHECK(w.insertAiText("second pending", nullptr));
        settleElapsed(0.3);
        CHECK(first >= 0 && first < (int)w.m_tabsList.size());
        CHECK(first >= 0 && first < (int)w.m_tabsList.size() &&
              w.m_tabsList[first].draftSavePending);
        settleElapsed(1.9);
        CHECK(drafts.scan().size() == 2);
        w.hide();
    }

    {
        const fs::path switchRoot = scratch / "switch-drafts";
        Document *dirty = new Document();
        dirty->buffer()->text("dirty before tab");
        SmokeMainWindow w(800, 600, "smoke-draft-switch", switchRoot);
        w.show();
        const int dirtyIndex = w.addTab(dirty, "dirty");
        w.addTab(new Document(), "idle");
        w.switchToTab(dirtyIndex);
        settleElapsed(2.2);
        CHECK_EQ(pecia::DraftStore(switchRoot).scan().size(), 1u);
        w.hide();
    }

    {
        const fs::path closeRoot = scratch / "close-drafts";
        SmokeMainWindow w(800, 600, "smoke-draft-close-pending", closeRoot);
        w.show();
        CHECK(w.insertAiText("keep first pending", nullptr));
        settleElapsed(0.3);
        w.addTab(new Document(), "second");
        CHECK(w.insertAiText("discard second", nullptr));
        settleElapsed(0.3);
        ui::g_smokeConfirmResult = 1;
        CHECK(w.checkSaveBeforeClose(w.activeTabIndex()));
        settleElapsed(2.2);
        pecia::DraftStore closeDrafts(closeRoot);
        const auto saved = closeDrafts.scan();
        CHECK_EQ(saved.size(), 1u);
        if (saved.size() == 1) {
            pecia::DraftRecord restored;
            CHECK(closeDrafts.load(saved[0], restored));
            CHECK(restored.text == "keep first pending");
        }
        ui::g_smokeConfirmResult = -1;
        w.hide();
    }

    {
        const fs::path namedRoot = scratch / "named-drafts";
        const fs::path named = scratch / "named.txt";
        {
            std::ofstream out(named, std::ios::binary | std::ios::trunc);
            out << "named on disk\n";
        }
        SmokeMainWindow w(800, 600, "smoke-draft-named", namedRoot);
        w.show();
        CHECK(w.replaceActiveTabWithFile(named.u8string().c_str()));
        CHECK(w.insertAiText("named dirty", nullptr));
        settleElapsed(2.2);
        CHECK(pecia::DraftStore(namedRoot).scan().empty());
        w.hide();
    }

    fs::remove_all(scratch, ec);
}

// 关窗流程：草稿回收必须推迟到"退出已确认"之后。第一个标签选"不保存"、
// 后面的标签选"取消"时退出中止，窗口与脏文档都还在，草稿一个都不能少；
// 全部确认后（都选不保存）才统一回收。
static void test_window_close_defers_draft_retire()
{
    const std::string tag = std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(GetTickCount64());
    const fs::path scratch = fs::temp_directory_path() / ("pecia-smoke-close-" + tag);
    const fs::path draftRoot = scratch / "drafts";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);

    {
        SmokeMainWindow w(800, 600, "smoke-close-hold", draftRoot);
        w.show();
        CHECK(w.insertAiText("first unsaved", nullptr));
        settleElapsed(2.2);
        w.addTab(new Document(), "second");
        CHECK(w.insertAiText("second unsaved", nullptr));
        settleElapsed(2.2);
        CHECK(pecia::DraftStore(draftRoot).scan().size() == 2);

        // 标签 0 选"不保存"，标签 1 选"取消"：退出必须中止，草稿必须都在。
        ui::g_smokeConfirmSequence.push_back(1);
        ui::g_smokeConfirmSequence.push_back(2);
        MainWindowSmokeAccess::windowClose(w);
        ui::g_smokeConfirmSequence.clear();
        CHECK(pecia::DraftStore(draftRoot).scan().size() == 2);
        CHECK(w.activeTab() != nullptr && !w.activeTab()->draftId.empty());

        // 再次关窗并全部"不保存"：退出提交，草稿统一回收。
        ui::g_smokeConfirmSequence.push_back(1);
        ui::g_smokeConfirmSequence.push_back(1);
        MainWindowSmokeAccess::windowClose(w);
        ui::g_smokeConfirmSequence.clear();
        CHECK(pecia::DraftStore(draftRoot).scan().empty());
        w.hide();
    }
    fs::remove_all(scratch, ec);
}

// 防抖必须有陈旧上限：连续输入不断顺延 2 秒定时器，若没有上限，草稿在
// 整段输入期间一直停在旧版本。每 1 秒补一次输入，4 秒上限内的强制落盘
// 必须发生。
static void test_draft_debounce_has_stale_cap()
{
    const std::string tag = std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(GetTickCount64());
    const fs::path scratch = fs::temp_directory_path() / ("pecia-smoke-debounce-" + tag);
    const fs::path draftRoot = scratch / "drafts";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);

    {
        SmokeMainWindow w(800, 600, "smoke-debounce-cap", draftRoot);
        w.show();
        CHECK(w.insertAiText("typing start", nullptr));
        for (int i = 0; i < 6; ++i) {
            settleElapsed(1.0);
            CHECK(w.insertAiText(" more", nullptr));
        }
        settleElapsed(1.0);
        CHECK(pecia::DraftStore(draftRoot).scan().size() == 1);
        w.hide();
    }
    fs::remove_all(scratch, ec);
}

// 第五轮复核 P2#4：31ms 间隔连续输入（模拟按住键）不得饿死 4 秒陈旧上限。
// 旧实现每次按键都 remove+add 0.2s 定时器，31ms 间隔下永远到不了期——
// 整段持续输入期间草稿零落盘。陈旧上限一旦进入强制收尾，后续输入不得顺延。
static void test_draft_debounce_stale_cap_not_starved()
{
    const std::string tag = std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(GetTickCount64());
    const fs::path scratch = fs::temp_directory_path() / ("pecia-smoke-stale-cap-" + tag);
    const fs::path draftRoot = scratch / "drafts";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);

    {
        SmokeMainWindow w(800, 600, "smoke-stale-cap-rapid", draftRoot);
        w.show();
        CHECK(w.insertAiText("typing start", nullptr));
        // 100 次 × ~50ms ≈ 5 秒 > 4 秒上限；输入间隔 50ms < 200ms 强制定时器，
        // 旧实现会被持续饿死。用 settleElapsed 按墙上时钟等待（Fl::wait 单次
        // pump 不保证真的等满 timeout）。
        for (int i = 0; i < 100; ++i) {
            settleElapsed(0.05);
            CHECK(w.insertAiText("x", nullptr));
        }
        // 仍在输入节奏里，尚未停手 2 秒：强制收尾应已落盘至少一份草稿。
        CHECK(pecia::DraftStore(draftRoot).scan().size() == 1);
        w.hide();
    }
    fs::remove_all(scratch, ec);
}

static void test_crash_draft_recovery()
{
    const std::string tag = std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(GetTickCount64());
    const fs::path scratch = fs::temp_directory_path() / ("pecia-smoke-recovery-" + tag);
    const fs::path draftRoot = scratch / "drafts";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    pecia::DraftStore drafts(draftRoot);
    auto seed = [&](const char *id, const char *text, std::uint64_t pid,
                    std::uint64_t created) {
        pecia::DraftRecord record{id, text, Encoding::UTF8_BOM, EOL::LF, pid, created};
        CHECK(drafts.save(record));
    };
    seed("a", "first", 0xFFFFFFFFu, 0);
    seed("b", "second", 0xFFFFFFFFu, 0);
    seed("alive", "another process", GetCurrentProcessId(),
         pecia::DraftStore::currentProcessCreationTime());
    {
        std::ofstream broken(draftRoot / "broken.draft", std::ios::binary | std::ios::trunc);
        broken << "not a draft";
    }

    {
        SmokeMainWindow w(800, 600, "smoke-recovery-cancel", draftRoot);
        w.show();
        ui::g_smokeConfirmResult = 2;
        CHECK(!w.restoreCrashDrafts());
        CHECK(drafts.scan().size() == 4);
        CHECK(w.activeDocumentText().empty());
        ui::g_smokeConfirmResult = -1;
        w.hide();
    }

    {
        SmokeMainWindow w(800, 600, "smoke-recovery-discard", draftRoot);
        w.show();
        ui::g_smokeConfirmResult = 1;
        CHECK(!w.restoreCrashDrafts());
        CHECK(!fs::exists(draftRoot / "a.draft", ec));
        CHECK(!fs::exists(draftRoot / "b.draft", ec));
        CHECK(fs::exists(draftRoot / "alive.draft", ec));
        CHECK(fs::exists(draftRoot / "broken.draft", ec));
        seed("a", "first", 0xFFFFFFFFu, 0);
        seed("b", "second", 0xFFFFFFFFu, 0);
        ui::g_smokeConfirmResult = -1;
        w.hide();
    }

    {
        SmokeMainWindow w(800, 600, "smoke-recovery-restore", draftRoot);
        w.show();
        ui::g_smokeConfirmResult = 0;
        CHECK(w.restoreCrashDrafts());
        CHECK(w.activeDocumentText() == "second");
        pecia::DraftRecord claimed;
        CHECK(drafts.load(draftRoot / "b.draft", claimed));
        CHECK(claimed.ownerPid == GetCurrentProcessId());
        CHECK(claimed.ownerCreatedTime == pecia::DraftStore::currentProcessCreationTime());
        CHECK(w.activeTab() != nullptr);
        if (w.activeTab()) {
            CHECK(w.activeTab()->doc->encoding() == Encoding::UTF8_BOM);
            CHECK(w.activeTab()->doc->eol() == EOL::LF);
        }
        CHECK(fs::exists(draftRoot / "a.draft", ec));
        CHECK(fs::exists(draftRoot / "b.draft", ec));
        ui::g_smokeConfirmResult = 1;
        CHECK(w.checkSaveBeforeClose(w.activeTabIndex()));
        CHECK(!fs::exists(draftRoot / "b.draft", ec));
        CHECK(fs::exists(draftRoot / "a.draft", ec));
        settleElapsed(2.2);
        CHECK(!fs::exists(draftRoot / "b.draft", ec));
        ui::g_smokeConfirmResult = -1;
        w.hide();
    }

    fs::remove_all(scratch, ec);
}

static void test_restore_dedupes_identical_drafts()
{
    // Crashes of the same unnamed document leave one byte-identical draft
    // file per session. Restoring each copy opened the same number of
    // identical tabs, and closing the window then asked the same "save
    // changes?" question once per duplicate - to the user it never went
    // away. Restore must collapse identical content to a single draft and
    // delete the redundant files.
    ScopedConfigBackup localBackup;
    localBackup.forceSetting("multi_tab", "1");
    const std::string tag = std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(GetTickCount64());
    const fs::path scratch = fs::temp_directory_path() / ("pecia-smoke-dedupe-" + tag);
    const fs::path draftRoot = scratch / "drafts";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    pecia::DraftStore drafts(draftRoot);
    auto seed = [&](const char *id, const char *text) {
        pecia::DraftRecord record{id, text, Encoding::UTF8, EOL::LF, 0xFFFFFFFFu, 0};
        CHECK(drafts.save(record));
    };
    seed("aaa", "same body");
    seed("bbb", "same body");
    seed("ccc", "same body");
    seed("ddd", "unique body");
    {
        SmokeMainWindow w(800, 600, "smoke-restore-dedupe", draftRoot);
        w.show();
        ui::g_smokeConfirmResult = 0;
        CHECK(w.restoreCrashDrafts());
        ui::g_smokeConfirmResult = -1;
        CHECK(MainWindowSmokeAccess::tabCount(w) == 2);
        CHECK(w.activeDocumentText() == "unique body");
        CHECK(fs::exists(draftRoot / "aaa.draft", ec));
        CHECK(!fs::exists(draftRoot / "bbb.draft", ec));
        CHECK(!fs::exists(draftRoot / "ccc.draft", ec));
        CHECK(fs::exists(draftRoot / "ddd.draft", ec));
        w.hide();
    }
    fs::remove_all(scratch, ec);
}

static void test_restore_single_tab_newest_only()
{
    // multi_tab=0 hides the tab strip; restoring several DISTINCT drafts as
    // stacked pages would leave every page but the active one unreachable.
    // Single-tab mode restores the newest draft and keeps the others on
    // disk for a later launch.
    ScopedConfigBackup localBackup;
    localBackup.forceSetting("multi_tab", "0");
    const std::string tag = std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(GetTickCount64());
    const fs::path scratch = fs::temp_directory_path() / ("pecia-smoke-single-" + tag);
    const fs::path draftRoot = scratch / "drafts";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    pecia::DraftStore drafts(draftRoot);
    auto seed = [&](const char *id, const char *text) {
        pecia::DraftRecord record{id, text, Encoding::UTF8, EOL::LF, 0xFFFFFFFFu, 0};
        CHECK(drafts.save(record));
    };
    seed("old", "older body");
    seed("new", "newer body");
    const auto now = fs::file_time_type::clock::now();
    fs::last_write_time(draftRoot / "old.draft", now - std::chrono::hours(2), ec);
    CHECK(!ec);
    fs::last_write_time(draftRoot / "new.draft", now, ec);
    CHECK(!ec);
    {
        SmokeMainWindow w(800, 600, "smoke-restore-single", draftRoot);
        w.show();
        ui::g_smokeConfirmResult = 0;
        CHECK(w.restoreCrashDrafts());
        ui::g_smokeConfirmResult = -1;
        CHECK(MainWindowSmokeAccess::tabCount(w) == 1);
        CHECK(w.activeDocumentText() == "newer body");
        CHECK(fs::exists(draftRoot / "old.draft", ec));
        CHECK(fs::exists(draftRoot / "new.draft", ec));
        w.hide();
    }
    fs::remove_all(scratch, ec);
}

static void test_crash_drafts_survive_temp_cleanup(ScopedConfigBackup &cfgBackup)
{
    const fs::path scratch = fs::temp_directory_path() /
        ("pecia-smoke-cleanup-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    const fs::path tempRoot = scratch / "temp";
    const fs::path draftRoot = tempRoot / "pecia-drafts";
    const fs::path keep = draftRoot / "keep.draft";
    const fs::path oldDir = tempRoot / "old-dir";
    const fs::path oldFile = tempRoot / "old.log";
    const fs::path recentFile = tempRoot / "recent.log";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(draftRoot, ec);
    fs::create_directories(oldDir, ec);
    CHECK(!ec);
    for (const fs::path &path : {keep, oldDir / "child.txt", oldFile, recentFile}) {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << "sample";
    }

    SYSTEMTIME oldSystem{};
    oldSystem.wYear = 2000;
    oldSystem.wMonth = 1;
    oldSystem.wDay = 1;
    FILETIME old{};
    CHECK(SystemTimeToFileTime(&oldSystem, &old));
    auto setOld = [&](const fs::path &path, bool directory) {
        HANDLE handle = CreateFileW(path.wstring().c_str(), FILE_WRITE_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING,
                                    directory ? FILE_FLAG_BACKUP_SEMANTICS
                                              : FILE_ATTRIBUTE_NORMAL,
                                    nullptr);
        CHECK(handle != INVALID_HANDLE_VALUE);
        if (handle != INVALID_HANDLE_VALUE) {
            CHECK(SetFileTime(handle, nullptr, nullptr, &old));
            CloseHandle(handle);
        }
    };
    setOld(keep, false);
    setOld(oldDir, true);
    setOld(oldFile, false);

    cfgBackup.forceSetting("cleanup_temp_old", "1");
    {
        SmokeMainWindow w(800, 600, "smoke-draft-cleanup");
        w.show();
        w.cleanupOldTempDirs(tempRoot.string());
        CHECK(fs::exists(keep, ec));
        CHECK(!fs::exists(oldDir, ec));
        CHECK(!fs::exists(oldFile, ec));
        CHECK(fs::exists(recentFile, ec));
        w.m_cfg->setCleanupTempOld(false);
        w.hide();
    }

    fs::remove_all(scratch, ec);
}

static void test_detach_preserves_tabs_on_save_or_launch_failure()
{
    std::fprintf(stderr, "[gate] detach_failure_preserves_tabs\n");
    ui::g_smokeConfirmResult = 0;
    const std::string tag = std::to_string(GetCurrentProcessId()) + "-" +
                            std::to_string(GetTickCount64());
    const fs::path scratch = fs::temp_directory_path() /
        ("pecia-smoke-detach-" + tag);
    std::error_code ec;
    fs::create_directories(scratch, ec);
    const fs::path lockedFile = scratch / "locked.md";
    {
        std::ofstream out(lockedFile, std::ios::binary | std::ios::trunc);
        out << "original\n";
    }
    SetFileAttributesW(lockedFile.wstring().c_str(), FILE_ATTRIBUTE_READONLY);
    {
        SmokeMainWindow w(800, 600, "smoke-detach-save-failure");
        w.show();
        Document *doc = new Document();
        CHECK(doc->loadFile(lockedFile.u8string().c_str()));
        doc->buffer()->text("unsaved changes\n");
        CHECK(MainWindowSmokeAccess::addTab(w, doc, "locked.md") >= 0);
        MainWindowSmokeAccess::switchToTab(w, 0);
        CHECK(!MainWindowSmokeAccess::detachExtraTabs(w));
        CHECK(MainWindowSmokeAccess::tabCount(w) == 2);
        CHECK(w.activeDocumentText().empty());
        bool found = false;
        for (const auto &tab : w.m_tabsList) {
            if (tab.doc && tab.doc->filePath()[0] &&
                fs::path(tab.doc->filePath()) == lockedFile) {
                found = true;
                CHECK(tab.doc->buffer()->text() == std::string("unsaved changes\n"));
            }
        }
        CHECK(found);
        w.hide();
    }
    SetFileAttributesW(lockedFile.wstring().c_str(), FILE_ATTRIBUTE_NORMAL);

    const fs::path cleanFile = scratch / "clean.md";
    {
        std::ofstream out(cleanFile, std::ios::binary | std::ios::trunc);
        out << "clean\n";
    }
    {
        SmokeMainWindow w(800, 600, "smoke-detach-launch-failure");
        w.show();
        Document *doc = new Document();
        CHECK(doc->loadFile(cleanFile.u8string().c_str()));
        CHECK(MainWindowSmokeAccess::addTab(w, doc, "clean.md") >= 0);
        MainWindowSmokeAccess::switchToTab(w, 0);
        CHECK(!MainWindowSmokeAccess::detachExtraTabs(w));
        CHECK(MainWindowSmokeAccess::tabCount(w) == 2);
        w.hide();
    }
    fs::remove_all(scratch, ec);
    ui::g_smokeConfirmResult = -1;
}

static void test_export_reports_rejected_work()
{
    std::fprintf(stderr, "[gate] export_rejected_callback\n");
    const fs::path out = fs::temp_directory_path() /
        ("pecia-smoke-export-rejected-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    std::error_code ec;
    fs::create_directories(out, ec);
    CHECK(!ec);
    struct Result { bool called = false; bool ok = true; int remaining = -1; };
    Result result;
    {
        SmokeMainWindow w(800, 600, "smoke-export-rejected");
        w.show();
        settle();
        auto done = [&result](bool ok, int left) {
            result.called = true;
            result.ok = ok;
            result.remaining = left;
        };
        result.called = false;
        CHECK(!w.exportHtmlToDirectory(std::string(), done));
        CHECK(result.called);
        CHECK(!result.ok);
        CHECK_EQ(result.remaining, 0);

        result.called = false;
        if (w.activeTab() && w.activeTab()->doc && w.activeTab()->doc->buffer())
            w.activeTab()->doc->buffer()->text("");
        CHECK(!w.exportHtmlToDirectory(out.string(), done));
        CHECK(result.called);
        CHECK(!result.ok);
        w.hide();
    }
    fs::remove_all(out, ec);
}

static void test_export_html_to_directory_async()
{
    std::fprintf(stderr, "[gate] export_async\n");
    ScopedConfigBackup cfgBackup;
    cfgBackup.forceSetting("multi_tab", "0");
    const fs::path out = fs::temp_directory_path() /
        ("pecia-smoke-export-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    struct Result { bool completed = false; bool ok = false; int remaining = -1; };
    auto result = std::make_shared<Result>();
    {
        SmokeMainWindow w(800, 600, "smoke-export-async");
        w.show();
        settle();
        CHECK(w.activeTab() != nullptr);
        if (w.activeTab() && w.activeTab()->doc && w.activeTab()->doc->buffer())
            w.activeTab()->doc->buffer()->text(
                "# Async export\n\n"
                "Body text.\n\n"
                "<script>window.__peciaExportProbe = 1;</script>\n\n"
                "[click](JavaScript:alert(1))\n\n"
                "<img src=\"data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///ywAAAAAAQABAAACAUwAOw==\" "
                "onerror=\"window.__peciaExportProbe = 2\">\n");
        auto done = [result](bool success, int left) {
            result->ok = success;
            result->remaining = left;
            result->completed = true;
        };
        CHECK(w.exportHtmlToDirectory(out.string(), done));
        CHECK(!result->completed);
        for (int i = 0; i < 300 && !result->completed; ++i) Fl::wait(0.02);
        CHECK(result->completed);
        CHECK(result->ok);
        CHECK_EQ(result->remaining, 0);
        if (result->completed) {
            const fs::path index = out / "index.html";
            CHECK(fs::exists(index, ec));
            if (fs::exists(index, ec)) {
                std::ifstream in(index, std::ios::binary);
                const std::string html((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
                CHECK(html.find("Async export") != std::string::npos);
                CHECK(html.find("Body text.") != std::string::npos);
                CHECK(html.find("<script") == std::string::npos);
                CHECK(html.find("onerror=") == std::string::npos);
                CHECK(html.find("JavaScript:") == std::string::npos);
                CHECK(html.find("about:blank") != std::string::npos);
            }
        }
        w.hide();
    }
    if (result->completed) fs::remove_all(out, ec);
}

static void test_export_cancels_with_window()
{
    std::fprintf(stderr, "[gate] export_cancel\n");
    ScopedConfigBackup cfgBackup;
    cfgBackup.forceSetting("multi_tab", "0");
    const fs::path out = fs::temp_directory_path() /
        ("pecia-smoke-export-cancel-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    std::error_code ec;
    fs::remove_all(out, ec);
    fs::create_directories(out, ec);
    {
        std::ofstream oldIndex(out / "index.html", std::ios::binary);
        oldIndex << "OLD";
    }
    struct Result {
        std::atomic<bool> finished{false};
        bool ok = true;
        int remaining = -1;
    };
    auto result = std::make_shared<Result>();
    {
        SmokeMainWindow w(800, 600, "smoke-export-cancel");
        w.show();
        settle();
        if (w.activeTab() && w.activeTab()->doc && w.activeTab()->doc->buffer())
            w.activeTab()->doc->buffer()->text(
                "![remote](http://127.0.0.1:1/cancel.png)\n");
        CHECK(w.exportHtmlToDirectory(out.string(),
            [result](bool ok, int left) {
                result->ok = ok;
                result->remaining = left;
                result->finished.store(true);
            }));
        CHECK(!w.exportHtmlToDirectory(out.string()));
        w.hide();
    }
    for (int i = 0; i < 500 && !result->finished.load(); ++i) Fl::wait(0.01);
    CHECK(result->finished.load());
    if (!result->finished.load()) return;
    CHECK(!result->ok);
    CHECK_EQ(result->remaining, 0);
    CHECK(fs::exists(out / "index.html", ec));
    if (fs::exists(out / "index.html", ec)) {
        std::ifstream in(out / "index.html", std::ios::binary);
        const std::string html((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        CHECK(html == "OLD");
    }
    fs::remove_all(out, ec);
}

static void test_shortcut_action_identity_coverage()
{
    std::fprintf(stderr, "[gate] shortcut_action_coverage\n");
    SmokeMainWindow w(800, 600, "smoke-shortcut-action-coverage");
    auto rows = MainWindowSmokeAccess::shortcutRows(w);
    std::map<std::string, int> counts;
    for (const ShortcutDialogRow &row : rows) {
        CHECK(!row.id.empty());
        ++counts[row.id];
    }
    for (const auto &kv : counts) CHECK(kv.second == 1);
    CHECK(counts.count("menu.edit.copy") == 1);
    CHECK(counts.count("menu.markdown.scrollsync") == 1);
    CHECK(counts.count("win.button.ok") == 1);
    CHECK(counts.count("menu.help.about") == 0);
    CHECK(counts.count("menu.view.multitab") == 0);

    ShortcutDialog dlg(520, 560, "smoke-shortcut-default-conflicts",
                       w.m_cfg, &w.m_theme, w.m_cfg->getUiFontSize());
    dlg.setRows(rows);
    const std::size_t conflicts = dlg.conflictCount();
    if (conflicts) {
        for (size_t i = 0; i < rows.size(); ++i)
            std::fprintf(stderr, "shortcut row %zu: %s\n", i, rows[i].id.c_str());
    }
    CHECK(conflicts == 0);
}

static int smokeNativeKeyHits = 0;

static int smokeNativeKey(int, Fl_Text_Editor *) {
    ++smokeNativeKeyHits;
    return 1;
}

static void test_native_editor_shortcuts_follow_registry()
{
    std::fprintf(stderr, "[gate] native_editor_shortcuts\n");
    SmokeMainWindow w(800, 600, "smoke-native-editor-keys");
    Editor *ed = MainWindowSmokeAccess::activeEditor(w);
    CHECK(ed != nullptr);
    if (!ed) return;
    Fl_Text_Editor *native = static_cast<Fl_Text_Editor *>(ed);
    native->add_key_binding('a', FL_CTRL, smokeNativeKey);
    native->add_key_binding('z', FL_CTRL, smokeNativeKey);
    native->add_key_binding('y', FL_CTRL, smokeNativeKey);

    auto sendKey = [](Editor *editor, int key, unsigned state) {
        Fl::e_keysym = key;
        Fl::e_state = (int)state;
        const int handled = static_cast<Fl_Text_Editor *>(editor)->handle(FL_KEYBOARD);
        Fl::e_keysym = 0;
        Fl::e_state = 0;
        return handled;
    };

    smokeNativeKeyHits = 0;
    w.m_cfg->setShortcut("menu.edit.selectall", "");
    MainWindowSmokeAccess::applyShortcuts(w);
    CHECK(sendKey(ed, 'a', FL_CTRL) == 1);
    CHECK(smokeNativeKeyHits == 0);

    w.m_cfg->setShortcut("menu.edit.selectall", "Ctrl+A");
    MainWindowSmokeAccess::applyShortcuts(w);
    CHECK(sendKey(ed, 'a', FL_CTRL) == 1);
    CHECK(smokeNativeKeyHits == 1);

    smokeNativeKeyHits = 0;
    w.m_cfg->setShortcut("menu.edit.undo", "");
    MainWindowSmokeAccess::applyShortcuts(w);
    CHECK(sendKey(ed, 'z', FL_CTRL) == 1);
    CHECK(smokeNativeKeyHits == 0);

    w.m_cfg->setShortcut("menu.edit.undo", "Ctrl+Z");
    MainWindowSmokeAccess::applyShortcuts(w);
    CHECK(sendKey(ed, 'z', FL_CTRL) == 1);
    CHECK(smokeNativeKeyHits == 1);

    smokeNativeKeyHits = 0;
    w.m_cfg->setShortcut("menu.edit.redo", "");
    MainWindowSmokeAccess::applyShortcuts(w);
    CHECK(sendKey(ed, 'y', FL_CTRL) == 1);
    CHECK(smokeNativeKeyHits == 0);

    w.m_cfg->setShortcut("menu.edit.redo", "Ctrl+Y");
    MainWindowSmokeAccess::applyShortcuts(w);
    CHECK(sendKey(ed, 'y', FL_CTRL) == 1);
    CHECK(smokeNativeKeyHits == 1);

    smokeNativeKeyHits = 0;
    w.m_cfg->setShortcut("menu.edit.redo", "Ctrl+U");
    w.m_cfg->setShortcut("menu.edit.selectall", "Ctrl+Y");
    MainWindowSmokeAccess::applyShortcuts(w);
    CHECK(sendKey(ed, 'y', FL_CTRL) == 0);
    CHECK(smokeNativeKeyHits == 0);

    Fl_Text_Buffer *buf = ed->buffer();
    buf->text("abc");
    buf->select(0, 0);
    Fl::focus(ed);
    Fl::e_keysym = 'y';
    Fl::e_state = FL_CTRL;
    CHECK(Fl::handle(FL_KEYBOARD, static_cast<Fl_Window *>(&w)) == 1);
    Fl::e_keysym = 0;
    Fl::e_state = 0;
    int selStart = 0, selEnd = 0;
    CHECK(buf->selection_position(&selStart, &selEnd));
    CHECK(selStart == 0 && selEnd == 3);
    CHECK(smokeNativeKeyHits == 0);

    w.m_cfg->setShortcut("menu.edit.selectall", "Ctrl+A");
    w.m_cfg->setShortcut("menu.edit.redo", "Ctrl+Y");
    MainWindowSmokeAccess::applyShortcuts(w);
}

static void test_context_menu_uses_action_identity_and_document_state()
{
    std::fprintf(stderr, "[gate] context_menu_identity\n");
    SmokeMainWindow w(800, 600, "smoke-context-menu-identity");
    Fl_Menu_Item *copy = MainWindowSmokeAccess::menuItem(w, "menu.edit.copy");
    CHECK(copy != nullptr);
    if (!copy) return;
    const int originalShortcut = copy->shortcut();
    copy->shortcut(0);

    Fl_Menu_Item pm[128];
    std::memset(pm, 0, sizeof(pm));
    CHECK(w.buildContextMenu(pm, 128, true) > 0);
    const Fl_Menu_Item *popupCopy = nullptr;
    for (const Fl_Menu_Item *it = pm; it->text; it = it->next(1)) {
        if (!(it->flags & (FL_SUBMENU | FL_SUBMENU_POINTER)) &&
            std::strcmp(it->text, copy->text) == 0) {
            popupCopy = it;
            break;
        }
    }
    CHECK(popupCopy != nullptr);
    if (popupCopy) CHECK((popupCopy->flags & FL_MENU_INACTIVE) == 0);
    copy->shortcut(originalShortcut);

    Editor *ed = MainWindowSmokeAccess::activeEditor(w);
    CHECK(ed != nullptr);
    if (!ed || !ed->doc()) return;
    Fl_Menu_Item *undo = MainWindowSmokeAccess::menuItem(w, "menu.edit.undo");
    CHECK(undo != nullptr);
    ed->doc()->setReadOnly(true);
    MainWindowSmokeAccess::syncPreviewMenu(w);
    if (undo) CHECK((undo->flags & FL_MENU_INACTIVE) != 0);
    CHECK((copy->flags & FL_MENU_INACTIVE) == 0);

    ed->doc()->setReadOnly(false);
    MainWindowSmokeAccess::syncPreviewMenu(w);
    if (undo) CHECK((undo->flags & FL_MENU_INACTIVE) == 0);
}

static void test_lua_host_write_revalidates_original_tab()
{
    std::fprintf(stderr, "[gate] lua_host_write_original_tab\n");
    ScopedConfigBackup cfgBackup;
    cfgBackup.forceSetting("multi_tab", "1");
    SmokeMainWindow w(900, 650, "smoke-lua-host-write-tab");
    w.show();
    settle();
    CHECK(w.insertAiText("A"));
    Document *docB = new Document();
    docB->buffer()->text("B");
    CHECK(MainWindowSmokeAccess::addTab(w, docB, "B") >= 0);
    MainWindowSmokeAccess::switchToTab(w, 0);

    HostRegistry &reg = HostRegistry::instance();
    auto call = [&reg](const char *name, std::map<std::string, OpValue> args) {
        return reg.dispatch(name, args);
    };
    auto textOf = [](const OpOutcome &o, const char *key) {
        const OpValue *v = o.value.kind() == OpValue::Kind::Map
            ? o.value.find(key) : nullptr;
        return v ? v->getString() : std::string();
    };
    auto boolOf = [](const OpOutcome &o, const char *key) {
        const OpValue *v = o.value.kind() == OpValue::Kind::Map
            ? o.value.find(key) : nullptr;
        return v && v->getBool();
    };

    const std::string code =
        "pecia.tab_switch(1) "
        "local v, e = pecia.doc_apply_edit({start=0,old_text='A',new_text='PWN'}) "
        "if v then error('write was unexpectedly dispatched') end";
    OpOutcome run = call("lua.run", {{"code", OpValue::makeStr(code)}});
    CHECK(run.ok);
    CHECK(textOf(run, "verdict") == "error");
    CHECK(w.activeDocumentText() == "B");
    MainWindowSmokeAccess::switchToTab(w, 0);
    CHECK(w.activeDocumentText() == "A");

    OpOutcome zero = call("lua.run", {{
        "code", OpValue::makeStr(
            "local n = pecia.doc_replace_all({search='NO-SUCH-TEXT',replace='X'}) "
            "if n ~= 0 then error('bad count') end")
    }});
    CHECK(zero.ok);
    CHECK(textOf(zero, "verdict") == "pass");
    CHECK(!boolOf(zero, "applied"));
    CHECK(w.activeDocumentText() == "A");
    w.hide();
}

static void test_titlebar_right_click_does_not_run_left_actions()
{
    std::fprintf(stderr, "[gate] titlebar_right_click\n");
    Fl_Window win(500, TITLE_H);
    TitleBar *bar = new TitleBar(0, 0, 500, TITLE_H);
    win.add(bar);
    win.end();
    bar->setMultiTab(true);
    bar->setTabData({{"A"}, {"B"}}, 0);

    int switched = 0, contexts = 0, closed = 0;
    bar->setOnSwitchToTab([&](int) { ++switched; });
    bar->setOnTabContextMenu([&](int, int, int) { ++contexts; });
    bar->setOnCloseWindow([&]() { ++closed; });
    win.show();
    Fl::flush();

    Fl::e_x = 40;
    Fl::e_y = TITLE_H / 2;
    Fl::e_keysym = FL_Button + FL_RIGHT_MOUSE;
    bar->handle(FL_PUSH);
    bar->handle(FL_RELEASE);
    CHECK(contexts == 1);
    CHECK(switched == 0);

    Fl::e_x = 484;
    Fl::e_keysym = FL_Button + FL_RIGHT_MOUSE;
    bar->handle(FL_PUSH);
    bar->handle(FL_RELEASE);
    CHECK(closed == 0);

    Fl::e_x = 40;
    Fl::e_keysym = FL_Button + FL_LEFT_MOUSE;
    bar->handle(FL_PUSH);
    bar->handle(FL_RELEASE);
    CHECK(switched == 1);

    Fl::e_x = 160;   // the '+' cell after two 60px tabs
    Fl::e_keysym = FL_Button + FL_RIGHT_MOUSE;
    bar->handle(FL_PUSH);
    bar->handle(FL_RELEASE);
    CHECK(contexts == 1);
    CHECK(switched == 1);
    CHECK(closed == 0);
    Fl::e_keysym = 0;
    win.hide();
}

static void test_context_menu_sources_match_after_capacity_failure()
{
    std::fprintf(stderr, "[gate] context_menu_source_capacity\n");
    SmokeMainWindow w(800, 600, "smoke-context-menu-capacity");
    std::vector<const Fl_Menu_Item *> sources;
    Fl_Menu_Item pm[128];
    std::memset(pm, 0, sizeof(pm));
    const int n = MainWindowSmokeAccess::buildContextMenu(w, pm, 14, false, &sources);
    CHECK(n > 0);
    CHECK((int)sources.size() == n);
    if (n <= 0 || (int)sources.size() != n) return;
    for (int i = 0; i < n; ++i) {
        if (!pm[i].text) {
            CHECK(sources[i] == nullptr);
            continue;
        }
        if (pm[i].flags & FL_SUBMENU) {
            CHECK(sources[i] != nullptr);
            CHECK(std::strcmp(pm[i].text, sources[i]->text) == 0);
        } else if (sources[i]) {
            CHECK(std::strcmp(pm[i].text, sources[i]->text) == 0);
        }
    }
}

static void test_context_menu_selection_syncs_main_menu()
{
    std::fprintf(stderr, "[gate] context_menu_state\n");
    SmokeMainWindow w(800, 600, "smoke-context-menu-state");
    std::vector<const Fl_Menu_Item *> sources;
    Fl_Menu_Item pm[128];
    std::memset(pm, 0, sizeof(pm));
    const int n = MainWindowSmokeAccess::buildContextMenu(w, pm, 128, false, &sources);
    CHECK(n > 0);
    CHECK((int)sources.size() == n);
    if (n <= 0) return;

    Fl_Menu_Item *mainScroll = MainWindowSmokeAccess::menuItem(w, "menu.markdown.scrollsync");
    CHECK(mainScroll != nullptr);
    const bool scrollBefore = w.m_cfg->getPreviewScrollSync();
    bool selectedScroll = false;
    const Fl_Menu_Item *scrollSource = nullptr;
    for (int i = 0; i < n; ++i) {
        if (!pm[i].text || (pm[i].flags & (FL_SUBMENU | FL_SUBMENU_POINTER))) continue;
        if (mainScroll && std::strcmp(pm[i].text, mainScroll->text) == 0) {
            scrollSource = sources[i];
            MainWindowSmokeAccess::selectContextMenuItem(w, pm + i, scrollSource);
            selectedScroll = true;
            break;
        }
    }
    CHECK(selectedScroll);
    CHECK(w.menuBar()->mvalue() == scrollSource);
    CHECK(w.m_cfg->getPreviewScrollSync() == !scrollBefore);
    if (mainScroll)
        CHECK(((mainScroll->flags & FL_MENU_VALUE) != 0) == !scrollBefore);

    const int autoBefore = w.m_cfg->getPreviewAutoRefreshMs();
    const char *targetLabel = autoBefore == 5000 ? "10s" : "5s";
    const int targetMs = autoBefore == 5000 ? 10000 : 5000;
    bool selectedAuto = false;
    for (int i = 0; i < n; ++i) {
        if (!pm[i].text || (pm[i].flags & (FL_SUBMENU | FL_SUBMENU_POINTER))) continue;
        if (std::strcmp(pm[i].text, targetLabel) == 0) {
            MainWindowSmokeAccess::selectContextMenuItem(w, pm + i, sources[i]);
            selectedAuto = true;
            break;
        }
    }
    CHECK(selectedAuto);
    CHECK(w.m_cfg->getPreviewAutoRefreshMs() == targetMs);
    MainWindowSmokeAccess::syncAutoRefreshMenu(w);
    int checkedAuto = 0;
    for (const char *label : {"Off", "1s", "5s", "10s", "30s"}) {
        for (int i = 0; i < n; ++i) {
            if (pm[i].text && std::strcmp(pm[i].text, label) == 0 &&
                sources[i] && (sources[i]->flags & FL_MENU_VALUE))
                ++checkedAuto;
        }
    }
    CHECK(checkedAuto == 1);

    MainWindowSmokeAccess::restoreScrollSync(w, scrollBefore);
    w.m_cfg->setPreviewAutoRefreshMs(autoBefore);
    MainWindowSmokeAccess::syncAutoRefreshMenu(w);
}

static void test_language_refresh_and_dialog_ok_cache()
{
    std::fprintf(stderr, "[gate] language_refresh_ok_cache\n");
    SmokeMainWindow w(800, 600, "smoke-language-refresh");
    char originalLang[32] = "en";
    w.m_cfg->getLang(originalLang, sizeof(originalLang));

    w.m_cfg->setLang("en");
    w.refreshAll();
    Fl_Menu_Item *file = MainWindowSmokeAccess::menuItem(w, "menu.file");
    CHECK(file != nullptr);
    w.m_cfg->setLang("zh-CN");
    MainWindow::cbRefreshAll(&w, &w);
    if (file) CHECK(std::strcmp(file->text, "File") == 0);
    settle();
    if (file) {
        CHECK(std::strcmp(file->text, I18n::get("menu.file")) == 0);
        CHECK(std::strcmp(file->text, "File") != 0);
    }
    w.m_cfg->setLang(originalLang);
    w.refreshAll();

    const std::string originalOk = w.m_cfg->getShortcut("win.button.ok");
    shortcutCore_resetDialogOkCache();
    w.m_cfg->setShortcut("win.button.ok", "Ctrl+Enter");
    CHECK(dialogOkShortcutMatches(FL_Enter, FL_CTRL));
    w.m_cfg->setShortcut("win.button.ok", "Ctrl+Alt+O");
    MainWindowSmokeAccess::applyShortcutChanges(w);
    CHECK(dialogOkShortcutMatches('o', FL_CTRL | FL_ALT));
    CHECK(!dialogOkShortcutMatches(FL_Enter, FL_CTRL));

    w.m_cfg->setShortcut("win.button.ok",
                         originalOk.empty() ? "Ctrl+Enter" : originalOk.c_str());
    MainWindowSmokeAccess::applyShortcutChanges(w);
    shortcutCore_resetDialogOkCache();
}

int main() {
    // A crash must not swallow the checkpoint that was running: stderr is
    // unit-buffered here, so the last line printed IS the last line reached.
    setvbuf(stderr, nullptr, _IONBF, 0);
    // Never let the OS put up the Windows Error Reporting "Unknown Hard
    // Error" dialog when the test dies: a modal box on a crashed test run
    // blocks the whole build gate behind a click nobody will ever make
    // (and it hides the real failure behind a system dialog).
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
    // Same portability rule as the product entry point: never let FLTK core
    // touch fltk.org prefs outside the exe. Must precede any FLTK call.
    Fl_Preferences::file_access(Fl_Preferences::APP_OK);
    Fl::visual(FL_DOUBLE | FL_RGB);

    // Startup sequence MUST mirror main.cpp (see 开发指南 十节 §7). A window
    // built with a different global environment is not the product's window.
    const int fontCount = Fl::set_fonts("*");
    theme_registerBorderBox();
    CHECK(fontCount > 100);   // CJK faces enumerated, not ANSI-only

    Fl::scheme("gtk+");
    ui::g_smokeMode = true;   // no modal loops / detached service threads

    g_smokeRoot = fs::temp_directory_path() /
        ("pecia-mainwindow-smoke-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    std::error_code smokeRootEc;
    fs::create_directories(g_smokeRoot, smokeRootEc);
    CHECK(!smokeRootEc);
    Config::setDefaultDirForTests(g_smokeRoot);
    ai_chat_log::setDefaultLogPathForTests((g_smokeRoot / "wrong-ai-chat.txt").wstring());
    opLogSetRootForTests((g_smokeRoot / "temp").string().c_str());
    remote_image_cache_setRootForTests((g_smokeRoot / "remote-cache").string());
    CHECK(remote_image_cache_dir() == (g_smokeRoot / "remote-cache").string());
    CHECK(fs::path(opLogPathForTests()).parent_path() == g_smokeRoot / "temp");
    ScopedConfigBackup cfgBackup;
    // Pin the tab mode this test asserts on: the "close the last tab hides
    // the window" rule only holds in single-tab mode (see forceSetting).
    cfgBackup.forceSetting("multi_tab", "0");
    cfgBackup.forceSetting("lang", "en");
    cfgBackup.forceSetting("cleanup_temp_old", "0");
    cfgBackup.forceSetting("ai_api_key", "");

    {
        Config cfg(g_smokeRoot);
        initLayoutHeights(cfg);
    }
    I18n::load("en");

    test_mainwindow_runtime_paths_are_isolated();
    test_shortcut_action_identity_coverage();
    test_native_editor_shortcuts_follow_registry();
    test_context_menu_uses_action_identity_and_document_state();
    test_lua_host_write_revalidates_original_tab();
    test_titlebar_right_click_does_not_run_left_actions();
    test_context_menu_sources_match_after_capacity_failure();
    test_context_menu_selection_syncs_main_menu();
    test_language_refresh_and_dialog_ok_cache();

    // Seed 10 recent files BEFORE the window is constructed so its Config
    // loads them; the Recent Files submenu labels are checked below.
    const fs::path recentPath = g_smokeRoot / "recent file.ini";
    std::error_code recentEc;
    const bool hadRecentFile = fs::exists(recentPath, recentEc);
    {
        std::ofstream out(recentPath, std::ios::binary | std::ios::trunc);
        for (int i = 1; i <= 10; ++i)
            out << "File" << i << "=C:\\work\\doc" << i << ".md\n";
    }

    // ── Construct + show: frame, title bar, menu bar, tabs, editor, status ──
    {
    SmokeMainWindow win(1000, 700, "smoke-main");
    CHECK(win.w() > 0 && win.h() > 0);
    CHECK(win.children() > 0);

    win.show();
    CHECK(win.visible());
    settle();

    // ── Recent Files labels: every row carries a two-digit index ───────────
    // Regression: the 10th row used to drop its number entirely because the
    // code only formatted `%d` for i < 9. All rows now use "%02d" so the
    // 10th entry keeps its number and the list stays aligned.
    {
        Fl_Menu_Bar *bar = nullptr;
        for (int i = 0; i < win.children(); ++i) {
            auto *mb = dynamic_cast<Fl_Menu_Bar *>(win.child(i));
            if (mb && mb->menu() && mb->find_item("File/Recent Files")) {
                bar = mb;
                break;
            }
        }
        CHECK(bar != nullptr);
        const Fl_Menu_Item *ri =
            bar ? bar->find_item("File/Recent Files") : nullptr;
        CHECK(ri != nullptr);
        const Fl_Menu_Item *sub =
            ri ? static_cast<const Fl_Menu_Item *>(ri->user_data()) : nullptr;
        CHECK(sub != nullptr);
        int rows = 0;
        if (sub) {
            for (const Fl_Menu_Item *it = sub; it->text; ++it) ++rows;
        }
        CHECK_EQ(rows, 10);
        for (int i = 0; sub && i < rows && i < 10; ++i) {
            char want[4];
            std::snprintf(want, sizeof(want), "%02d", i + 1);
            CHECK(sub[i].text && std::strncmp(sub[i].text, want, 2) == 0);
        }
    }
    if (!hadRecentFile) fs::remove(recentPath, recentEc);

    // ── Show/hide toggles: every one re-lays out the content area ──────────
    // These are the exact callbacks the View menu fires. A regression in the
    // contentLeft()约定 (children parked at x=0 under the side panel) does not
    // crash, so this only proves the re-layout path runs; the geometry contract
    // is documented in 开发指南 §架构速览.
    MainWindow::cbToggleSidePanel(&win, &win);
    settle();
    CHECK(win.visible());

    MainWindow::cbToggleStatusbar(&win, &win);
    MainWindow::cbToggleMenuBar(&win, &win);
    MainWindow::cbToggleScriptBar(&win, &win);
    MainWindow::cbToggleLineNumbers(&win, &win);
    MainWindow::cbToggleWrap(&win, &win);
    MainWindow::cbToggleHighlightLine(&win, &win);
    MainWindow::cbToggleShowWhitespace(&win, &win);
    settle();
    CHECK(win.w() > 0 && win.h() > 0);

    // Restore the bars we turned off so the rest of the run exercises the
    // default arrangement.
    MainWindow::cbToggleMenuBar(&win, &win);
    MainWindow::cbToggleStatusbar(&win, &win);
    settle();

    // ── Right-click menu: editor == preview, only graying differs ──────────
    // 用户契约（2026-11-01）：编辑区与预览区右键菜单**完全等同** —— 同一份
    // buildContextMenu()：Edit 白名单 + View ▶ + Markdown ▶（后两者整份复刻
    // 菜单栏，以后加菜单项自动跟上）。预览只是把会改原文的动作置灰，保留
    // 复制 / 全选。这里逐槽位断言两个数组布局一致，再断言置灰范围。
    {
        Fl_Menu_Item editorMenu[128];
        Fl_Menu_Item previewMenu[128];
        std::memset(editorMenu, 0, sizeof(editorMenu));
        std::memset(previewMenu, 0, sizeof(previewMenu));
        const int ne = win.buildContextMenu(editorMenu, 128, false);
        const int np = win.buildContextMenu(previewMenu, 128, true);
        CHECK(ne > 0);
        CHECK(np == ne);   // 同一份内容：槽位数必须相同

        // 逐槽位比对文案与子菜单标志（置灰位是唯一允许的差异）
        bool layoutSame = (np == ne);
        for (int i = 0; layoutSame && i < ne; ++i) {
            const Fl_Menu_Item &a = editorMenu[i];
            const Fl_Menu_Item &b = previewMenu[i];
            if (!a.text || !b.text) {
                if (a.text != b.text) layoutSame = false;
                continue;
            }
            if (std::strcmp(a.text, b.text) != 0) layoutSame = false;
            if ((a.flags & (FL_SUBMENU | FL_SUBMENU_POINTER)) !=
                (b.flags & (FL_SUBMENU | FL_SUBMENU_POINTER)))
                layoutSame = false;
        }
        CHECK(layoutSame);

        auto sameLabel = [](const Fl_Menu_Item &it, const char *i18nKey,
                            const char *english) {
            const char *t = I18n::get(i18nKey);
            return it.text && ((t && *t && std::strcmp(it.text, t) == 0) ||
                               std::strcmp(it.text, english) == 0);
        };
        // 在同一层里找一项（next(1) 自动跳过子菜单内容与不可见项）。
        auto findInLevel = [&](const Fl_Menu_Item *level, const char *i18nKey,
                               const char *english) -> const Fl_Menu_Item * {
            for (const Fl_Menu_Item *it = level; it->text; it = it->next(1))
                if (sameLabel(*it, i18nKey, english)) return it;
            return nullptr;
        };

        // 预览：Edit 9 条（基础编辑 + Search/Send to AI），
        // 只有 Copy / Select All 可用。
        const Fl_Menu_Item *viewHead = nullptr;
        const Fl_Menu_Item *mdHead = nullptr;
        int editRows = 0, inactiveEdit = 0, activeEdit = 0, grayMismatch = 0;
        for (const Fl_Menu_Item *it = previewMenu; it->text; it = it->next(1)) {
            if (it->flags & (FL_SUBMENU | FL_SUBMENU_POINTER)) {
                if (sameLabel(*it, "menu.view", "View")) viewHead = it;
                if (sameLabel(*it, "menu.markdown", "Markdown")) mdHead = it;
                continue;
            }
            ++editRows;
            const bool allowed =
                sameLabel(*it, "menu.edit.copy", "Copy") ||
                sameLabel(*it, "menu.edit.selectall", "Select All");
            const bool gray = (it->flags & FL_MENU_INACTIVE) != 0;
            if (gray) ++inactiveEdit; else ++activeEdit;
            if (gray != !allowed) ++grayMismatch;   // 该灰的灰、该亮的亮
        }
        CHECK(editRows == 9);
        CHECK(inactiveEdit == 7);
        CHECK(activeEdit == 2);
        CHECK(grayMismatch == 0);

        // View ▶ 整份复刻：开关组 + Font + Zoom（含子项）+ Statistics + Theme
        if (viewHead) {
            const Fl_Menu_Item *sub = viewHead + 1;
            CHECK(findInLevel(sub, "menu.view.menubar", "Menu Bar") != nullptr);
            CHECK(findInLevel(sub, "menu.view.font", "Font") != nullptr);
            CHECK(findInLevel(sub, "menu.view.statistics", "Statistics...") != nullptr);
            const Fl_Menu_Item *zoom = findInLevel(sub, "menu.view.zoom", "Zoom");
            CHECK(zoom != nullptr);
            if (zoom) {
                CHECK(findInLevel(zoom + 1, "menu.view.zoomin", "Zoom In") != nullptr);
                CHECK(findInLevel(zoom + 1, "menu.view.zoomout", "Zoom Out") != nullptr);
                CHECK(findInLevel(zoom + 1, "menu.view.zoomreset", "Reset Zoom") != nullptr);
            }
            const Fl_Menu_Item *theme = findInLevel(sub, "menu.view.theme", "Theme");
            CHECK(theme != nullptr);
            // Theme 必须原样保留 FL_SUBMENU_POINTER：cbSetTheme 靠
            // "项地址 == m_themeMenu[i]" 识别主题，复制一份会让选主题静默失效。
            if (theme) CHECK((theme->flags & FL_SUBMENU_POINTER) != 0);
        }

        // Markdown ▶ 整份复刻：预览开关 + 动作 + Auto Refresh 五档
        if (mdHead) {
            const Fl_Menu_Item *sub = mdHead + 1;
            CHECK(findInLevel(sub, "menu.markdown.preview", "Preview") != nullptr);
            CHECK(findInLevel(sub, "menu.markdown.previewonly", "Preview Only") != nullptr);
            CHECK(findInLevel(sub, "menu.markdown.refresh", "Refresh") != nullptr);
            CHECK(findInLevel(sub, "menu.markdown.openinbrowser", "Open in Browser") != nullptr);
            CHECK(findInLevel(sub, "menu.markdown.exporthtml", "Export HTML...") != nullptr);
            const Fl_Menu_Item *autoRefresh =
                findInLevel(sub, "menu.markdown.autorefresh", "Auto Refresh");
            CHECK(autoRefresh != nullptr);
            if (autoRefresh) {
                int radios = 0;
                for (const Fl_Menu_Item *it = autoRefresh + 1; it->text;
                     it = it->next(1))
                    if (it->flags & FL_MENU_RADIO) ++radios;
                CHECK(radios == 5);   // Off / 1s / 5s / 10s / 30s
            }
        }
    }

    // ── Tab lifecycle + the "last tab closes the window" rule ─────────────
    // MainWindow_files.cpp:107 - closing the last remaining tab hides the
    // window instead of leaving an empty editor. That is what makes Ctrl+W /
    // the tab's ✕ quit the app on the last document; if it ever regresses the
    // user gets a dead window with no menu-visible way out. Pinned here.
    win.newFile();
    settle();
    CHECK(win.visible());

    win.closeCurrentTab();
    settle();
    CHECK(!win.visible());          // last tab closed -> window hidden

    // Bring it back for the remaining checks (main.cpp would exit instead).
    win.show();
    settle();
    CHECK(win.visible());

    // ── Status-bar refresh path (cursor / line-col / encoding / size) ──────
    win.tick();
    CHECK(win.visible());

    // ── D2: tab switching must not leak GDI objects ──────────────────────
    // KNOWN ISSUE (2026-10-23, not yet root-caused): each tab switch leaks
    // ~0.5 GDI objects in the FLTK tab-strip drawing path. Measured:
    // 30 switches +13~15, 300 switches +150 (perfectly linear). Ruled out
    // by experiment: the PreviewPanel create/render/destroy lifecycle
    // (delta 0 over 40 cycles), the editor draw path (hiding the editors
    // still leaks), the font descriptor cache (node count flat), the win32
    // clip/region stack (push/pop balanced, no overflow warning), USER
    // objects (delta 0), the tab close-button symbol (still leaks with
    // FL_WHEN_CLOSED cleared) and focus/cursor changes (delta 0).
    // This gate holds the line at the measured level plus margin so that a
    // WORSE regression is caught; see docs/STRESS_TEST_PLAN.md (D2 row).
    {
        cfgBackup.forceSetting("multi_tab", "1");
        SmokeMainWindow win2(1000, 700, "smoke-d2");
        win2.show();
        settle();
        for (int i = 0; i < 9; ++i) { win2.newFile(); settle(); }
        CHECK(win2.visible());

        Fl::wait(0.3);
        const int base = gdiObjectCount();
        for (int r = 0; r < 30; ++r) {
            win2.switchToTab(r % 10);
            settle();
        }
        Fl::wait(0.3);
        const int after = gdiObjectCount();
        std::fprintf(stderr, "tab switch GDI: base=%d after=%d delta=%d over 30 switches\n", base, after, after - base);
        CHECK(after - base <= 40);   // measured ~15; margin for jitter only
        win2.hide();
    }
    // The D2 block needs multi-tab mode; the rest of the run asserts on the
    // SINGLE-tab rule ("close the last tab hides the window"). Leaving
    // multi_tab=1 behind changed what the remaining checks see - and when
    // the run died before ScopedConfigBackup's destructor, the file kept
    // multi_tab=1 for the NEXT run too (a crashed run silently changed the
    // next one's outcome).
    cfgBackup.forceSetting("multi_tab", "0");

    // ── Side-panel outline: draw cost must follow VISIBLE rows, not total ──
    // 5 MB 文档的大纲有 5498 条标题。绘制一帧若把所有行都过一遍（每行都要
    // 量文本宽度，本机一次 fl_width 约 65us），一帧就是 0.6~1.6 秒 ——
    // 滚动和点大纲都会卡死（用户 2026-10-23 实测上报）。视口裁剪修好后，
    // 5000 行与 200 行的重绘成本应当同阶，这里就用这个比值当门禁：
    // 绝对毫秒数随机器浮动，比值不会。
    {
        Fl_Window host(260, 600);
        SidePanel panel(0, 0, 260, 600);
        host.add(&panel);
        host.show();
        settle();

        auto buildOutline = [](int n, std::vector<std::string> &labels,
                               std::vector<int> &levels, std::vector<std::string> &ids) {
            labels.clear(); levels.clear(); ids.clear();
            for (int i = 0; i < n; ++i) {
                labels.push_back("第 " + std::to_string(i + 1) + " 节 混排与排版压力测试标题");
                levels.push_back((i % 12 == 0) ? 1 : 2);
                ids.push_back("toc-" + std::to_string(i));
            }
        };
        auto timeRepaint = [&](int n) {
            std::vector<std::string> labels, ids;
            std::vector<int> levels;
            buildOutline(n, labels, levels, ids);
            panel.setTab(SidePanel::Outline);
            panel.setOutline(labels, levels, ids, std::vector<int>{});
            host.redraw();
            Fl::check();                    // 第一帧含截断缓存预热
            const auto t0 = std::chrono::steady_clock::now();
            host.redraw();
            Fl::flush();
            return std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - t0).count();
        };

        // 注意：不要用 small / near / far 这类名字——<rpcndr.h> 把 small 定义成
        // char（windows.h 的老宏），`const double small` 会变成 `double char`。
        const double msSmall = timeRepaint(200);
        const double msBig   = timeRepaint(5000);
        std::fprintf(stderr, "outline repaint: 200 rows %.2f ms, 5000 rows %.2f ms\n",
                     msSmall, msBig);
        // 5000 行不该比 200 行贵出一个量级；留 3 倍 + 50ms 的余量吸收抖动。
        CHECK(msBig <= msSmall * 3.0 + 50.0);
        host.hide();
    }

    // ── Hide ───────────────────────────────────────────────────────────────
    win.hide();
    CHECK(!win.visible());
    }

    // ── Preview edit-refresh gate (A5) ────────────────────────────────────
    test_preview_edit_refresh();
    test_preview_toggle_gdi();
    // ── 仅预览的键盘翻页 ──────────────────────────────────────────────────
    test_preview_keyboard_scroll();
    test_preview_right_click_dispatch();
    test_preview_link_click_dispatch();
    test_viewwidget_border_box();
    // ── 仅预览：菜单栏灰度 + 状态栏去行列号 ────────────────────────────────
    test_preview_only_menu_and_status();
    // ── 仅预览：编辑能力锁（键盘 / Lua / AI / APPLY 一律失效）───────────────
    test_preview_only_edit_lock();
    // ── 预览面板不得活过它的窗口（pump 定时器 UAF 回归）────────────────────
    test_preview_panel_dies_with_window();
    test_columns_independent();
    test_remote_image_url_identity();
    test_remote_image_generation_gate();
    test_export_reports_rejected_work();
    test_export_html_to_directory_async();
    test_export_cancels_with_window();
    test_outline_selection_refresh();
    test_unnamed_draft_lifecycle();
    test_window_close_defers_draft_retire();
    test_draft_debounce_has_stale_cap();
    test_draft_debounce_stale_cap_not_starved();
    test_crash_draft_recovery();
    test_restore_dedupes_identical_drafts();
    test_restore_single_tab_newest_only();
    test_crash_drafts_survive_temp_cleanup(cfgBackup);
    test_detach_preserves_tabs_on_save_or_launch_failure();
    test_preview_scroll_anchor();
    test_scroll_sync_reaches_preview_bottom();
    test_zoom_anchor(cfgBackup);
    test_zoom_anchor_sync_off(cfgBackup);

    // ── m025：Lua 执行 ops（MCP 客户端看到的同一张注册表）─────────────────
    test_host_lua_ops();
    test_host_lua_ops_locked();
    test_doc_get_text_is_byte_faithful();
    test_lua_wait_guard_rejects_concurrent_edit();
    test_active_document_text_is_length_faithful();
    test_deferred_script_run_stops_with_window();
    test_script_dialog_measurement();

    cfgBackup.restoreNow();
    fs::remove_all(g_smokeRoot, smokeRootEc);
    CHECK(!smokeRootEc);
    CHECK(!fs::exists(g_smokeRoot, smokeRootEc));

    int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n", test::checkCount(), fails);
    return fails ? 1 : 0;
}
