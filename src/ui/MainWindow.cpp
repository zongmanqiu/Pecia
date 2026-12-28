// MainWindow.cpp - multi-tab main window implementation
#include "MainWindow.h"

#include "editor/Document.h"
#include "ui/FindReplace.h"
#include "ui/GoTo.h"
#include "ui/SettingsDialog.h"
#include "ui/ConfirmDialog.h"
#include "ui/InfoWindow.h"
#include "ui/TitleBar.h"
#include "ui/WindowFrame.h"   // windowChrome:: rounded-corner registry
#include "ui/WindowShadow.h"  // outer glow (View > Window Shadow)

#include "script/LuaEngine.h"
#include "AIChat/AIChatPane.h"
#include "core/Config.h"
#include "core/Theme.h"
#include "core/I18n.h"
#include "core/PathUtils.h"
#include "core/UiBridge.h"
#include "core/OpLog.h"

#include <FL/Fl_Menu_Bar.H>
#include <FL/Fl_Menu_Button.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Group.H>
#include "editor/Editor.h"
#include <FL/Fl_Text_Editor.H>
#include <FL/Fl_Output.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Menu_Item.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Box.H>
#include <FL/fl_ask.H>
#include <FL/filename.H>
#include <FL/fl_string_functions.h>
#include <FL/platform.H>
#include <FL/fl_draw.H>

#if defined(_WIN32)
#include <windows.h>
#endif

// Case-insensitive ASCII string compare (portable, no platform deps).
#include <FL/x.H>                 // for Windows-specific path helpers
#include "resource.h"             // IDI_PECIA for the app icon

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>               // GET_X_LPARAM / GET_Y_LPARAM
#include <ole2.h>                  // RegisterDragDrop, ReleaseStgMedium, FORMATETC
#include <shellapi.h>              // DragQueryFileW, HDROP
#include <shobjidl.h>              // IFileOpenDialog / IFileSaveDialog
#include <shlobj.h>                // CFSTR_FILEDESCRIPTOR, FILEDESCRIPTOR
#endif

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <ctime>
#include <algorithm>
#include <vector>
#include <utility>
#include <string>
#include <map>
#include <memory>

#include "ui/DropTarget.h"
#include "ui/Layout.h"
#include "ui/HoverMenuBar.h"

void uninstallUiBridge(const Theme *theme);

// Buffer sizes above this force word wrap off at open time (the wrap
// Layout constants
// Layout constants are defined in ui/Layout.h (TITLE_H, MENU_H, etc.)

// ---------------------------------------------------------------------------
// Helper: get the Fl_Menu_Item that triggered a callback from the
// source widget. Works for clicks from the menu bar (Fl_Menu_Bar) and
// toolbar dropdown buttons (Fl_Menu_Button) alike — both are Fl_Menu_
// subclasses, so mvalue() returns the just-picked item.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// StatusOutput - Fl_Output subclass that draws its text with a fixed
// left padding (6px from the widget's left edge) instead of the default
// box-dx padding. We override draw() so the text starts at exactly
// x()+LEFT_PAD, which lets us match the spec "status bar text 6px from
// the left edge of the window" (status bar widget itself starts at x=0).
// Fl_Input_::drawtext is protected, so we can call it from this subclass
// of Fl_Output (->Fl_Input->Fl_Input_).
// ---------------------------------------------------------------------------
class StatusOutput : public Fl_Output {
public:
    StatusOutput(int X, int Y, int W, int H, const char *l = nullptr)
        : Fl_Output(X, Y, W, H, l) {}

    void draw() FL_OVERRIDE {
        Fl_Boxtype b = box();
        if (damage() & FL_DAMAGE_ALL) draw_box(b, color());
        // 6px left padding from the widget's left edge (which is the
        // window's left edge, since the status bar widget starts at x=0).
        const int LEFT_PAD = 6;
        Fl_Input_::drawtext(x() + LEFT_PAD,
                            y() + Fl::box_dy(b),
                            w() - LEFT_PAD - Fl::box_dx(b),
                            h() - Fl::box_dh(b));
    }

    int handle(int event) FL_OVERRIDE {
        // Reject focus and all mouse events — the status bar is
        // display-only, not interactive.
        if (event == FL_FOCUS || event == FL_UNFOCUS)
            return 0;
        // Never show the text I-beam: Fl_Input_ sets FL_CURSOR_INSERT on
        // enter/move. Force the default arrow (FL_LEAVE falls through to
        // Fl_Input_, which restores it).
        if (event == FL_ENTER || event == FL_MOVE ||
            event == FL_PUSH || event == FL_RELEASE ||
            event == FL_DRAG) {
            if (window()) window()->cursor(FL_CURSOR_DEFAULT);
            return 0;
        }
        return Fl_Output::handle(event);
    }
};



// --------------------------------------------------------------------------
// Menu table
// --------------------------------------------------------------------------
// FLTK menu paths use "/" for submenu nesting.
// Tab characters in the label separate the label from the shortcut text.
// The menu is rebuilt (with translated labels) whenever the language changes.
//
// We keep this as a static mutable array because Fl_Menu_Bar::copy() wants
// a non-const source.

// --------------------------------------------------------------------------
// File chooser localization - applied once when the first dialog opens.
// Fl_File_Chooser exposes its labels as static const char* pointers we
// can reassign at runtime.
// --------------------------------------------------------------------------


// --------------------------------------------------------------------------
// Construction
// --------------------------------------------------------------------------

void MainWindow::reportConfigRecovery(const Config::LoadRecovery &recovery) {
    if (!recovery.failed) return;
    const auto replaceFirst = [](const std::string& text, const std::string& value) {
        const size_t pos = text.find("%s");
        if (pos == std::string::npos) return text;
        return text.substr(0, pos) + value + text.substr(pos + 2);
    };
    std::string msg;
    if (recovery.backupCreated) {
        msg = replaceFirst(I18n::get("error.config_read_failed_backed_up"),
                           recovery.backupPath.filename().u8string());
    } else {
        msg = I18n::get("error.config_read_failed_locked");
    }
    if (UiBridge *b = uiBridge())
        b->message(I18n::get("error.title"), msg.c_str(), I18n::get("dlg.ok"));
}

MainWindow::MainWindow(int w, int h, const char *title,
                       std::filesystem::path draftRoot,
                       std::filesystem::path configDir,
                       std::filesystem::path tempRoot,
                       std::wstring aiChatLogPath)
    : Fl_Double_Window(w, h, title)
    , m_draftStore(draftRoot.empty() ? pecia::DraftStore::systemRoot() : draftRoot)
    , m_menu(nullptr)
    , m_tabs(nullptr)
    , m_findBar(nullptr)
    , m_goToBar(nullptr)
    , m_status(nullptr)
    , m_cfg(configDir.empty() ? new Config() : new Config(configDir))
    , m_titleBar(nullptr)
    , m_recentMenu(nullptr)
    , m_recentMenuSize(0)
    , m_cursorVisible(true) {
    m_tempRootOverride = tempRoot.u8string();
    m_aiChatLogPath = std::move(aiChatLogPath);
    // Remove the OS-provided title bar / border so we can draw our own
    // custom title bar (with a pin button for always-on-top). All edge
    // resizing is handled in handle().
    border(0);
    // Minimum size enforced by WM_GETMINMAXINFO ptMinTrackSize
    // (kMinClientW=200, kMinClientH=100 in MainWindow_frame.cpp).

    // Capture the persisted base font size once. Zoom operations modify
    // the editor's textsize() but never m_baseFontSize, so a saved size
    // of 14 (e.g. from a previous Ctrl+wheel in an older build) still
    // displays as 100% on this startup since both values are 14.
    {
        m_baseFontSize = m_cfg->getUiFontSize();
        // Restore the persisted editor zoom (editor_zoom_size; 0 = never
        // zoomed -> follow the base size). Kept separate from
        // ui_font_size so the status-bar percentage stays relative to
        // the user's chosen base (plan.txt #10: 记忆缩放).
        int savedZoom = m_cfg->getEditorZoomSize();
        if (savedZoom >= 6 && savedZoom <= 48)
            m_editorFontSize = savedZoom;
        else
            m_editorFontSize = m_baseFontSize;
    }

    begin();

    // Custom title bar at the very top
    m_titleBar = new TitleBar(0, 0, w, TITLE_H);
    m_titleBar->box(FL_FLAT_BOX);
    m_titleBar->color(FL_BACKGROUND2_COLOR);
    m_titleBar->setOnNewFile([this]() { newFile(); });
    m_titleBar->setOnCloseTab([this](int idx) { closeTab(idx); });
    m_titleBar->setOnSwitchToTab([this](int idx) { switchToTab(idx); });
    m_titleBar->setOnTabContextMenu([this](int idx, int, int) { showTabContextMenu(idx); });
    m_titleBar->setOnTogglePin([this]() { setAlwaysOnTop(!alwaysOnTop()); });
    // Native path (ShowWindow), same as win.minimize: the frame comment at
    // MainWindow_frame.cpp documents iconize() as unreliable for border(0)
    // windows - the taskbar button could stay lit while the window hid.
    m_titleBar->setOnMinimize([this]() { minimizeWindow(); });
    m_titleBar->setOnToggleMaximize([this]() { toggleMaximize(); });
    m_titleBar->setOnCloseWindow([this]() { cbWindowClose(this, this); });
    m_titleBar->setFontSize(m_cfg->getUiFontSize());

    // Load theme colors from config BEFORE applying to TitleBar
    m_theme.load(*m_cfg);
    theme_updateBorderColour(m_theme.colors());
    applyTooltipTheme(m_theme.colors(), m_cfg->getUiFontSize());
    m_titleBar->color(m_theme.colors().background2);
    m_titleBar->setTheme(&m_theme);
    // Ensure theme colors are persisted to INI (writes defaults if missing)
    m_theme.save(*m_cfg);

    // The window's own colour is what shows through wherever no child paints a
    // background (the side panel's content area is one such place: SidePanel
    // and its Fl_Scroll are FL_NO_BOX). FLTK defaults it to FL_GRAY, which then
    // leaked into two places: the non-client pixels (the border's inner half
    // blends against it) and any momentary gap between child repaints. Keep it
    // on the editor background so both read as "no frame at all".
    color(m_theme.colors().background1);

    int menuY = TITLE_H;
    m_menu = new HoverMenuBar(0, menuY, w, MENU_H);
    m_menu->box(FL_FLAT_BOX);
    m_menu->color(m_theme.colors().background3);
    m_menu->textcolor(m_theme.colors().text1);
    m_menu->selection_color(m_theme.colors().highlight1);
    m_menu->check_color(m_theme.colors().highlight2);
    if (auto *hb = dynamic_cast<HoverMenuBar *>(m_menu)) {
        hb->setPressColor(m_theme.colors().highlight2);
        // File > Recent Files is a dynamic FL_SUBMENU_POINTER array that only
        // this process rebuilds on open/save. Refresh it from disk right
        // before the File menu pops up so entries added by other Pecia
        // windows (single-tab mode = one process per file) show up too.
        hb->setBeforeFirstMenuPopup([this]() { refreshRecentMenu(); });
    }
    m_menu->copy(g_menu, this);
    m_menu->textsize(m_cfg->getUiFontSize());

    // Set label color on all menu items so toggle checkmarks use textPrimary too.
    for (int i = 0; i < m_menu->size(); ++i) {
        Fl_Menu_Item *item = (Fl_Menu_Item *)m_menu->menu() + i;
        if (item->text) item->labelcolor(m_theme.colors().text1);
    }

    // Markdown preview: auto-refresh interval (persisted) with the menu
    // radio synced at startup. The Markdown menu is not translated, so
    // the English path stays valid in every language.
    m_autoRefreshMs = m_cfg->getPreviewAutoRefreshMs();
    syncAutoRefreshMenu();
    // 启动时清理上次崩溃/退出残留的预览目录（只删进程已不存在的）
    cleanupDeadPreviewDirs(m_tempRootOverride);
    m_scrollSyncEnabled = m_cfg->getPreviewScrollSync();

    // Tools bar - sits between the menu bar and the editor area.
    // Script-driven buttons are created here via rebuildScriptBar().
    m_showScriptBar = m_cfg->getShowToolbar();
    buildScriptBar();

    // Tabs occupy the area between the menu/toolbar and the find bar /
    // status bar. We leave the find bar slot always reserved even when
    // hidden so the editor doesn't resize when it pops up.
    int toolbarH = m_showScriptBar ? SCRIPTBAR_H : 0;
    int menuBarH = m_showMenuBar ? MENU_H : 0;
    int contentTop = TITLE_H + menuBarH + toolbarH;
    // Use runtime status bar visibility for initial layout
    int statusH = m_showStatusbar ? STATUS_H : 0;
    int statusY = h - statusH;
    int editorH = statusY - contentTop;

    m_tabs = new Fl_Tabs(0, contentTop, w, editorH);
    m_tabs->box(FL_FLAT_BOX);   // no inner border; only outer window border remains
    // Use the same background color as the text editor so that any
    // Fl_Tabs selection border area blends in seamlessly.
    m_tabs->color(m_theme.colors().background1);
    m_tabs->selection_color(m_theme.colors().background1);
    // Disable Fl_Tabs' default resizable (which is itself). With
    // resizable()==this, Fl_Group::resize() re-layouts children using
    // its bounds array, but Fl_Tabs children use window-absolute
    // coordinates and we position them manually in layoutTabs().
    // This prevents stale bounds data from causing bottom gaps.
    m_tabs->resizable(nullptr);
    // Close-tab callback (fires when the user clicks the X on a tab
    // in multi-tab mode, or switches tabs).
    m_tabs->callback(cbTabClose, this);
    // Fl_Tabs constructor calls begin(), which makes m_tabs the current
    // group. We must end it now so the find bar and status bar created
    // below are added to *this* window, not to m_tabs (otherwise Fl_Tabs
    // treats them as extra tab pages with empty labels).
    m_tabs->end();
    Fl_Group::current(this);

    // The find bar floats above the editor's bottom edge when shown.
    m_findBar = new FindReplace(0, statusY - FINDBAR_H, w, FINDBAR_H);
    m_findBar->setFontSize(m_cfg->getUiFontSize());
    m_findBar->setTheme(&m_theme);
    m_findBar->setCloseCallback([this]() { layoutTabs(); });
    m_findBar->setHighlightCallback([this](bool active) {
        // When search highlight turns off, re-apply line highlight
        // (FindReplace's highlight_data() overrides ours while active).
        if (!active) {
            Tab *t = activeTab();
            if (t && m_cfg->getHighlightCurrentLine()) {
                t->editor->refreshLineHighlight();
            }
        }
    });

    m_goToBar = new GoTo(0, statusY - GOTOBAR_H, w, GOTOBAR_H);
    m_goToBar->setFontSize(m_cfg->getUiFontSize());
    m_goToBar->setTheme(&m_theme);
    m_goToBar->setCloseCallback([this]() { layoutTabs(); });
    m_goToBar->setGoCallback([this](long lineNum) {
        Tab *t = activeTab();
        if (!t) return;
        Fl_Text_Editor *ed = t->editor;
        if (!ed) return;
        Fl_Text_Buffer *buf = ed->buffer();
        if (!buf) return;

        int totalLines = buf->count_lines(0, buf->length()) + 1;
        if (totalLines < 1) return;
        if (lineNum > totalLines) lineNum = totalLines;

        // skip_lines(startPos, nLines) jumps forward nLines lines from
        // startPos and returns the position at the start of the next line.
        // To get the position of line N (1-based), skip (N-1) lines from 0.
        int pos = buf->skip_lines(0, (int)(lineNum - 1));

        ed->insert_position(pos);
        ed->show_insert_position();
        ed->redraw();
        updateStatusBar();
        Fl::focus(ed);
    });

    m_status = new StatusOutput(0, statusY, w, STATUS_H);
    m_status->box(FL_FLAT_BOX);
    m_status->color(m_theme.colors().background2);
    m_status->textfont(FL_HELVETICA);
    m_status->textsize(m_cfg->getUiFontSize());
    m_status->textcolor(m_theme.colors().text1);
    m_status->value("");

    end();

    // Initial empty tab
    newFile();

    // Window close button (X) handling
    callback(cbWindowClose, this);
    iconlabel("Pecia");

    // Apply persisted scheme
    char scheme[32];
    m_cfg->getScheme(scheme, sizeof(scheme), "gtk+");
    applyScheme(scheme);

    // Install the UI bridge so core/editor layers (Document) can report
    // errors and confirmations without depending on UI widgets.
    installUiBridge(&m_theme, m_cfg->getUiFontSize());

    m_wrapItem = (Fl_Menu_Item *)m_menu->find_item("View/Word Wrap");
    if (m_wrapItem) {
        if (m_cfg->getWrap()) m_wrapItem->set(); else m_wrapItem->clear();
    }
    m_lineNumbersItem = (Fl_Menu_Item *)m_menu->find_item("View/Line Numbers");
    if (m_lineNumbersItem) {
        if (m_cfg->getLineNumbers()) m_lineNumbersItem->set(); else m_lineNumbersItem->clear();
    }

    // Apply persisted status bar visibility (default on). Cached pointer
    // is used by applySettings() and saveSettings() too.
    m_showStatusbar = m_cfg->getShowStatusbar();
    m_statusbarItem = (Fl_Menu_Item *)m_menu->find_item("View/Status Bar");
    if (m_statusbarItem) {
        if (m_showStatusbar) m_statusbarItem->set(); else m_statusbarItem->clear();
    }
    // Side panel toggle moved from Markdown to View; cache it while the menu
    // is still in English (find_item by English path fails after translation).
    m_sidePanelItem = (Fl_Menu_Item *)m_menu->find_item("View/Side Panel");
    if (m_sidePanelItem) m_sidePanelItem->clear();   // default off; config applied later

    // Apply persisted menu bar visibility (default on).
    m_showMenuBar = m_cfg->getShowMenuBar();
    m_menuBarItem = (Fl_Menu_Item *)m_menu->find_item("View/Menu Bar");
    if (m_menuBarItem) {
        if (m_showMenuBar) m_menuBarItem->set(); else m_menuBarItem->clear();
    }

    // Cache the "View > Script Bar" toggle pointer and sync it with the
    // persisted state. m_showScriptBar was already read above (before
    // buildScriptBar) so the initial layout uses the correct value; here
    // we just sync the menu checkmark.
    m_scriptBarItem = (Fl_Menu_Item *)m_menu->find_item("View/Script Bar");
    if (m_scriptBarItem) {
        if (m_showScriptBar) m_scriptBarItem->set(); else m_scriptBarItem->clear();
    }
    // Multi Tab toggle has moved to the Settings dialog; nothing to
    // cache here anymore.
    // Cache the remaining View toggle pointers and sync them with the
    // persisted state. The corresponding features are still being
    // implemented, but the menu state must be consistent so toggling
    // them on/off doesn't lose the user's choice across sessions.
    m_highlightLineItem = (Fl_Menu_Item *)m_menu->find_item("View/Highlight Current Line");
    if (m_highlightLineItem) {
        if (m_cfg->getHighlightCurrentLine()) m_highlightLineItem->set(); else m_highlightLineItem->clear();
    }
    m_showWhitespaceItem = (Fl_Menu_Item *)m_menu->find_item("View/Show Space Symbol");
    if (m_showWhitespaceItem) {
        if (m_cfg->getShowWhitespace()) m_showWhitespaceItem->set(); else m_showWhitespaceItem->clear();
    }
    // Rounded corners apply to every app window. Publish the persisted value
    // for dialogs created later in this process; the main window itself is
    // rounded in fixTaskbarCb() once its HWND exists.
    m_roundedCornersItem = (Fl_Menu_Item *)m_menu->find_item("View/Rounded Corners");
    {
        const bool rounded = m_cfg->getRoundedCorners();
        windowChrome::setRoundedCornersEnabled(rounded);
        if (m_roundedCornersItem) {
            if (rounded) m_roundedCornersItem->set(); else m_roundedCornersItem->clear();
        }
    }
    // Outer glow: same scope as the corners (every app window), published
    // here so dialogs opened later in this process pick it up. The main
    // window itself attaches its glow in fixTaskbarCb, once the HWND and
    // the final frame exist.
    m_windowShadowItem = (Fl_Menu_Item *)m_menu->find_item("View/Window Shadow");
    {
        const bool glow = m_cfg->getWindowShadow();
        windowShadow::setEnabled(glow);
        if (m_windowShadowItem) {
            if (glow) m_windowShadowItem->set(); else m_windowShadowItem->clear();
        }
    }

    // Apply persisted always-on-top state to the window right away so
    // that windows restored as topmost actually appear above other
    // windows from the very first paint. setAlwaysOnTop() also refreshes
    // the title bar pin button. Doing this in the constructor is safe:
    // HWND_TOPMOST affects window Z-order metadata that Windows keeps
    // even before the window is shown.
    setAlwaysOnTop(m_cfg->getAlwaysOnTop());

    // Wire the "Recent Files" submenu placeholder (FL_SUBMENU_POINTER)
    // to our dynamically-managed m_recentMenu array. FLTK reads the
    // submenu pointer from menu()->user_data(), so we set it to point
    // at our member. refreshRecentMenu() will fill m_recentMenu below.
    //
    // We also cache the parent item pointer in m_recentMenuItem so
    // refreshRecentMenu() can update its user_data() later without
    // having to find_item() by the English path - which would fail
    // once applyLanguageToMenu() translates the menu to Chinese.
    const Fl_Menu_Item *ri = m_menu->find_item("File/Recent Files");
    if (ri) {
        m_recentMenuItem = const_cast<Fl_Menu_Item *>(ri);
        m_recentMenuItem->user_data(m_recentMenu);   // initial: nullptr -> empty
    }

    // Wire the "Theme" and "Language" FL_SUBMENU_POINTER placeholders.
    // Cache the parent items so we can set their user_data to our
    // dynamic arrays below.
    {
        Fl_Menu_Item *ti = (Fl_Menu_Item *)m_menu->find_item("View/Theme");
        if (ti) {
            m_themeMenuItem = ti;
            m_themeMenuItem->user_data(m_themeMenu);  // initial: nullptr
        }
        Fl_Menu_Item *li = (Fl_Menu_Item *)m_menu->find_item("Settings/Language");
        if (li) {
            m_langMenuItem = li;
            m_langMenuItem->user_data(m_langMenu);    // initial: nullptr
        }
    }

    // Populate the Recent Files submenu from Config. This MUST run
    // before any m_menu->setonly() call: setonly() walks the whole
    // menu (including FL_SUBMENU_POINTER entries like "Recent Files")
    // via first_submenu_item(), which recurses into the submenu
    // pointer stored in user_data_. If m_recentMenu is still nullptr
    // here, the recursion dereferences nullptr and crashes the app.
    refreshRecentMenu();

    // Build dynamic Theme menu by scanning theme/ directory.
    {
        auto themes = Theme::scanExtraThemes();
        themes.insert(themes.begin(), "light");  // built-in default

        m_themeMenuSize = (int)themes.size() + 1;  // +1 for nullptr terminator
        m_themeMenu = new Fl_Menu_Item[m_themeMenuSize];
        memset(m_themeMenu, 0, sizeof(Fl_Menu_Item) * m_themeMenuSize);
        for (int i = 0; i < (int)themes.size(); ++i) {
            // Read display name from theme file
            const char *stem = themes[i].c_str();
            std::string displayName = stem;  // fallback to filename
            std::string dir = pathutil::exeDir();
            if (!dir.empty()) {
                char path[FL_PATH_MAX];
                snprintf(path, sizeof(path), "%s/theme/%s.ini", dir.c_str(), stem);
                ThemeColors tc;
                tc.loadFromFile(path);
                const char *curLang = I18n::currentCode();
                std::string localized = tc.localizedName(curLang);
                if (!localized.empty()) displayName = localized;
            }
            m_themeMenu[i].text = _strdup(displayName.c_str());
            m_themeMenu[i].user_data_ = _strdup(stem);  // store actual filename stem
            m_themeMenu[i].callback_ = MainWindow::cbSetTheme;
            m_themeMenu[i].flags = FL_MENU_RADIO;
        }
        if (m_themeMenuItem) m_themeMenuItem->user_data(m_themeMenu);
    }

    // Build dynamic Language menu by scanning lang/ directory.
    {
        auto languages = I18n::scanLanguages();
        bool hasEn = false;
        for (auto &l : languages) { if (l.code == "en") { hasEn = true; break; } }
        if (!hasEn) languages.insert(languages.begin(), {"en", "English"});

        m_langMenuSize = (int)languages.size() + 1;
        m_langMenu = new Fl_Menu_Item[m_langMenuSize];
        memset(m_langMenu, 0, sizeof(Fl_Menu_Item) * m_langMenuSize);
        for (int i = 0; i < (int)languages.size(); ++i) {
            char label[128];
            snprintf(label, sizeof(label), "%s (%s)", languages[i].displayName.c_str(), languages[i].code.c_str());
            m_langMenu[i].text = _strdup(label);
            m_langMenu[i].callback_ = MainWindow::cbSetLanguage;
            m_langMenu[i].user_data_ = _strdup(languages[i].code.c_str());
            m_langMenu[i].flags = FL_MENU_RADIO;
        }
        if (m_langMenuItem) m_langMenuItem->user_data(m_langMenu);
    }

    // Scan the exe-adjacent script/ folder and populate the script
    // toolbar buttons (must happen after the window exists, like
    // refreshRecentMenu).
    rebuildScriptBar();

    // Sync the Language radio submenu with the persisted choice.
    // We walk the dynamic m_langMenu array directly instead of using
    // find_item() which is unreliable with FL_SUBMENU_POINTER.
    {
        char curLang[64] = "en";
        m_cfg->getLang(curLang, sizeof(curLang), "en");
        for (int i = 0; i < m_langMenuSize && m_langMenu[i].text; ++i) {
            const char *code = static_cast<const char *>(m_langMenu[i].user_data_);
            if (code && strcmp(code, curLang) == 0) {
                m_langMenu[i].set();
            } else {
                m_langMenu[i].clear();
            }
        }
    }

    // The View > Font item is a single entry that opens FontDialog; there is
    // no radio submenu left to sync (the old hard-coded 9-entry list is gone).

    // Sync the Theme radio submenu with the persisted theme.
    // Walk the dynamic m_themeMenu array directly.
    // Use user_data_ (filename stem) to match with theme.name setting.
    {
        const char *cur = m_theme.presetName().c_str();
        for (int i = 0; i < m_themeMenuSize && m_themeMenu[i].text; ++i) {
            const char *stem = static_cast<const char *>(m_themeMenu[i].user_data_);
            if (stem && strcmp(stem, cur) == 0) {
                m_themeMenu[i].set();
            } else {
                m_themeMenu[i].clear();
            }
        }
    }

    // Apply Markdown scroll sync (must run after dynamic insertion)
    if (m_scrollSyncEnabled) {
        std::string p = std::string(I18n::get("menu.markdown")) + "/" + I18n::get("menu.markdown.scrollsync");
        Fl_Menu_Item *ss = (Fl_Menu_Item *)m_menu->find_item("Markdown/Scroll Sync");
        if (!ss) ss = (Fl_Menu_Item *)m_menu->find_item(p.c_str());
        if (ss) ss->set();
    }

    // Build the menu-key mapping AFTER dynamic insertion
    buildMenuKeys();

    applyLanguageToMenu();

    // Build the shortcut dispatch registry + menu shortcut labels from
    // the shortcut.* config keys (Settings > Shortcuts...). Must run
    // after buildMenuKeys() so the menu item pointers exist.
    applyShortcuts();

    updateTitle();
    updateStatusBar();

    // Lay out the initial tab page
    layoutTabs();

    // 恢复上次的左侧面板状态（文件树/大纲；默认关闭）
    if (m_cfg && m_cfg->getSidePanel()) toggleSidePanel();

    // Start the cursor blink timer. The callback re-arms itself on each
    // tick, so this single add_timeout is enough to keep the cursor
    // blinking for the lifetime of the window. See cursorBlinkCb().
    Fl::add_timeout(0.5, cursorBlinkCb, this);

    // Idle callback to refresh status bar (caret position, file size).
    // We don't keep the idle permanently installed - it would prevent
    // the process from being paged out and keep waking it. Instead we
    // install it only when the caret moves or buffer changes (see
    // cbModify / handle()).

    // One-shot timeout to fix the taskbar button. On Windows, border(0)
    // strips WS_EX_APPWINDOW which makes the window disappear from the
    // taskbar. We re-add it after the window is shown (the timeout
    // fires after the first Fl::run() iteration, by which time the
    // HWND exists and is visible).
    //
    // When multiple Pecia processes start simultaneously (e.g., when
    // detaching tabs), their SetForegroundWindow calls conflict. We
    // read PECIA_DELAY to stagger the fixTaskbarCb calls.
    double taskbarDelay = 0.0;
#if defined(_WIN32)
    const char *delayEnv = getenv("PECIA_DELAY");
    if (delayEnv && *delayEnv) {
        taskbarDelay = atoi(delayEnv) / 1000.0;
    }
#endif
    Fl::add_timeout(taskbarDelay, fixTaskbarCb, this);

    // Start the file-change watcher so this window stays in sync with other
    // Pecia processes that write to settings.ini. Uses ReadDirectoryChangesW
    // on Windows for immediate notification.
    // Old #11: defer the rebuild out of Config's Fl::awake callback. It can
    // run inside a pulldown menu's modal loop (Fl_Menu.cxx calls Fl::wait),
    // so wait until no menu/modal grab is active before touching menu item
    // text pointers or rebuilding the script bar.
    m_cfg->setChangeCallback([this]() {
        if (!m_alive->load() || m_configSyncScheduled) return;
        m_configSyncScheduled = true;
        Fl::remove_timeout(s_configSyncDeferred, this);
        Fl::add_timeout(0.05, s_configSyncDeferred, this);
    });
    m_cfg->startWatcher();

    // Start the auto-save timer. Repeats every getAutoSaveInterval() seconds
    // (0 = off). The callback re-arms itself on each tick.
    scheduleAutoSave();

    // Host capability registry (core/HostOps): single source of truth for
    // Lua bindings today and the m021 MCP tools projection.
    registerHostOps();

    // m025: script-facing dialogs come from THIS window's theme, so the
    // hooks are installed with the registry and cleared in the destructor.
    installScriptUiHooks();
}

MainWindow::~MainWindow() {
    // First act: retire the liveness token. Deferrals whose Fl::add_timeout
    // data is a heap struct (runScriptDeferred) cannot be revoked by
    // remove_timeout, so they check this flag instead - and it must already
    // read false before any member below is torn down.
    m_alive->store(false);
    for (Tab &tab : m_tabsList) {
        if (tab.alive) tab.alive->store(false);
    }
    if (m_exportCancel) m_exportCancel->store(true);

    unregisterHostOps();   // dispatch must never reach a dying window
    clearScriptUiHooks();  // same reason for the win:input/select hooks
    // The static UiBridgeImpl holds &m_theme; drop it if this window owns it
    // so no later core call can reach a dangling Theme*.
    uninstallUiBridge(&m_theme);

    // Revoke the OLE drop target before the window is destroyed.
    // RevokeDragDrop releases the reference held by OLE; if our
    // m_dropTarget was the last reference, the object deletes itself.
#if defined(_WIN32)
    if (m_dropTarget) {
        HWND hwnd = fl_xid(this);
        if (hwnd) RevokeDragDrop(hwnd);
        static_cast<PeciaDropTarget *>(m_dropTarget)->Release();
        m_dropTarget = nullptr;
    }
#endif

    // Stop the file-change watcher thread and drop its callback: an awake
    // message already queued in FLTK must not invoke a lambda that captures
    // this half-destroyed window (old #11).
    if (m_cfg) {
        m_cfg->setChangeCallback(std::function<void()>());
        m_cfg->stopWatcher();
    }

    saveSettings();

    // 退出时删除本进程的预览目录（正常退出；崩溃残留由下次启动清理兜底）
    cleanupOwnPreviewDir();
    // 退出时清理 7 天前的临时文件残留（可选，默认开）
    cleanupOldTempDirs();

    // Remove all pending timeouts that capture 'this' so they don't fire
    // after the object is destroyed.
    Fl::remove_timeout(cursorBlinkCb, this);
    Fl::remove_timeout(autoSaveCb, this);
    Fl::remove_timeout(draftSaveCb, this);
    Fl::remove_timeout(statusUpdateCb, this);
    Fl::remove_timeout(fixTaskbarCb, this);
    Fl::remove_timeout(s_applyLangDeferred, this);
    Fl::remove_timeout(s_updateLinenumberWidthCb, this);
    // Preview-related timers (also capture 'this'; previously omitted, so
    // closing the window with the preview open ran these callbacks on a
    // destroyed object - use-after-free).
    Fl::remove_timeout(destroyPreviewCb, this);
    Fl::remove_timeout(autoRefreshLoopCb, this);
    Fl::remove_timeout(scrollSyncCb, this);
    Fl::remove_timeout(trimSoonCb, this);
    // Two more 'this'-capturing deferrals, scheduled by file open and by
    // theme switching (audit B20): closing the window in the same frame
    // used to leave them queued against a destroyed MainWindow.
    // runScriptDeferred is NOT listed here: it carries a heap
    // DeferredRunScript* (not `this`), so remove_timeout cannot address it -
    // it now reads the m_alive token cleared above instead.
    Fl::remove_timeout(autoPreviewCb, this);
    Fl::remove_timeout(s_applyThemeDeferred, this);
    Fl::remove_timeout(s_configSyncDeferred, this);
    m_configSyncScheduled = false;

    // Preview teardown: the preview view is a CHILD of this window, so letting
    // FLTK destroy it together with the window would leave PreviewPanel (its
    // 30 ms pump timer and its worker thread) alive around a freed widget - the
    // next tick runs pump() -> Fl_Widget::damage() on that widget and the
    // process dies with 0xC0000005 in whichever event loop runs next (measured
    // 2026-11-26 in mainwindow_smoke, several windows after the preview tests).
    // Same teardown the deferred close uses.
    shutdownPreview();

    for (auto &t : m_tabsList) {
        retireTabLiveness(t);
        // Detach the editor from the buffer BEFORE deleting the document:
        // Fl_Text_Display's destructor calls remove_modify_callback() on
        // its buffer, which must still be alive (otherwise FLTK warns
        // "Can't find modify CB to remove" at exit).
        t.editor->buffer(nullptr);
        delete t.doc;       // deletes its Fl_Text_Buffer too
        // t.page and t.editor are children of m_tabs and are deleted by FLTK
    }
    m_tabsList.clear();

    // Free the Lua scripting resources. Since m025 the console and the AI
    // chat are in-process child windows of this window - delete them here
    // (their destructors persist the last script). Delete BEFORE m_cfg to
    // keep the ordering unambiguous.
    delete m_aiChat;
    m_aiChat = nullptr;
    delete m_luaEngine;
    m_luaEngine = nullptr;

    delete m_cfg;

    // Free the recent-files submenu strings and array (we own them
    // because they were allocated with _strdup / new[] in refreshRecentMenu).
    if (m_recentMenu) {
        for (int i = 0; i < m_recentMenuSize; ++i) {
            if (m_recentMenu[i].text) free((void *)m_recentMenu[i].text);
        }
        delete[] m_recentMenu;
        m_recentMenu = nullptr;
    }
    // Free the dynamic theme menu array.
    if (m_themeMenu) {
        for (int i = 0; i < m_themeMenuSize; ++i) {
            if (m_themeMenu[i].text) free((void *)m_themeMenu[i].text);
            if (m_themeMenu[i].user_data_) free(m_themeMenu[i].user_data_);
        }
        delete[] m_themeMenu;
        m_themeMenu = nullptr;
    }
    // Free the dynamic language menu array.
    if (m_langMenu) {
        for (int i = 0; i < m_langMenuSize; ++i) {
            if (m_langMenu[i].text) free((void *)m_langMenu[i].text);
            if (m_langMenu[i].user_data_) free(m_langMenu[i].user_data_);
        }
        delete[] m_langMenu;
        m_langMenu = nullptr;
    }
    // Free the script toolbar menu array (the toolbar widget itself is
    // deleted by FLTK after this destructor via the window). The array
    // contains nested submenus each null-terminated, so walk the full
    // recorded count rather than stopping at the first null .text.
    if (m_scriptBarMenu) {
        for (int i = 0; i < m_scriptBarMenuCount; ++i) {
            free((void *)m_scriptBarMenu[i].text);
            if (m_scriptBarMenu[i].user_data_) free(m_scriptBarMenu[i].user_data_);
        }
        delete[] m_scriptBarMenu;
        m_scriptBarMenu = nullptr;
        m_scriptBarMenuCount = 0;
    }
}

void MainWindow::setFontSize(int size) {
    if (size < 6) size = 6;
    if (size > 48) size = 48;
    std::vector<float> scrollRatios;
    scrollRatios.reserve(m_tabsList.size());
    for (const auto &t : m_tabsList)
        scrollRatios.push_back(t.editor->verticalScrollRatio());
    Tab *active = activeTab();
    // 缩放锚点只在"编辑区↔预览滚动同步确实生效"时才有意义：此时两者位置
    // 一致，沿用编辑区比例可保持同步。仅预览（编辑区隐藏、比例陈旧）或
    // 同步关闭时，编辑区比例与预览无关，强行传入会把预览拽回陈旧位置；
    // 传 -1 让 PreviewPanel 保留自身 scroll_y/可滚动范围（旧版语义）。
    const bool useEditorAnchor = m_scrollSyncEnabled && !m_previewOnly &&
                                 active && active->editor;
    const float anchorRatio = useEditorAnchor
        ? active->editor->verticalScrollRatio() : -1.0f;
    const bool resumeScrollSync = m_scrollSyncArmed;
    if (resumeScrollSync) stopScrollSync();

    m_editorFontSize = size;
    for (size_t i = 0; i < m_tabsList.size(); ++i) {
        auto &t = m_tabsList[i];
        t.editor->textsize(size);
        t.editor->linenumber_size(size);
        t.editor->syncStyleFont();
        t.editor->setVerticalScrollRatio(scrollRatios[i]);
    }
    // Persist the zoom (Ctrl+/-/0, Ctrl+wheel) so the next launch reopens
    // at the same magnification. Stored in its own key (editor_zoom_size)
    // so the base size (ui_font_size, saved by the Settings dialog) and
    // the status-bar zoom percentage are unaffected. Resetting to the
    // base (Ctrl+0) stores 0 = "no zoom".
    m_cfg->setEditorZoomSize(size == m_baseFontSize ? 0 : size);
    // 预览与编辑区共用同一套缩放状态：预览比例 = 字号/基准字号。
    // setFontScale 内部会跳过未变化的调用，不会白白重排。
    syncPreviewFontScale(anchorRatio);
    if (resumeScrollSync) startScrollSync();
    // The line-number gutter width is measured from the current font, so
    // it must be recomputed whenever the zoom changes (plan.txt #10).
    updateLinenumberWidth();
    updateStatusBar();
}

// Scan theme/ directory for .ini files and dynamically populate the

