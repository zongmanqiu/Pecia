// MainWindow_view.cpp - MainWindow view-state toggles and dialogs
// (status bar, toolbar visibility, line highlight, whitespace, font
// selection, statistics, Go To Line). Moved here from MainWindow.cpp so
// the main window file stays manageable. Member functions defined in this
// translation unit are part of the same MainWindow class declared in
// ui/MainWindow.h.
#include "ui/MainWindow.h"

#include "editor/Document.h"
#include "editor/Editor.h"
#include "ui/FindReplace.h"
#include "ui/FontDialog.h"
#include "ui/GoTo.h"
#include "ui/SettingsDialog.h"
#include "ui/ConfirmDialog.h"
#include "ui/InfoWindow.h"
#include "core/Config.h"
#include "core/TextStatistics.h"
#include "core/Theme.h"
#include "core/I18n.h"
#include "core/OpLog.h"
#include "core/UiBridge.h"
#include "ui/Layout.h"
#include "ui/WindowFrame.h"   // windowChrome:: rounded corners
#include "ui/WindowShadow.h"
#include <FL/Fl_Text_Editor.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Menu_Item.H>
#include <FL/Fl_Menu_Bar.H>
#include <FL/fl_ask.H>
#include <FL/filename.H>
#include <FL/fl_draw.H>
#include <FL/platform.H>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

// based on its buffer's line count. The width is derived from the
// number of digits in the maximum line number, measured with the
// editor's current font. Only updates when the width actually changes
// to avoid unnecessary redraws on every keystroke.
void MainWindow::s_updateLinenumberWidthCb(void *data) {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    // Red line 6: timer callback - never let an exception escape.
    try {
        self->updateLinenumberWidth();
    } catch (...) {
        opLog("s_updateLinenumberWidthCb: swallowed exception");
    }
}

void MainWindow::updateLinenumberWidth() {
    if (!m_cfg->getLineNumbers()) return;
    for (auto &t : m_tabsList) {
        if (!t.editor || !t.doc) continue;
        Fl_Text_Buffer *buf = t.doc->buffer();
        if (!buf) continue;
        int lines = t.doc->lineCount();   // cached: avoids a full-buffer scan per font change
        if (lines < 1) lines = 1;
        // Count digits in the line number
        int digits = 1;
        for (int n = lines; n >= 10; n /= 10) digits++;
        // Measure width of a string of that many '9' digits (widest digit)
        fl_font(t.editor->linenumber_font(), t.editor->linenumber_size());
        char sample[16];
        memset(sample, '9', digits);
        sample[digits] = '\0';
        double textW = fl_width(sample);
        // 3px padding on each side (matching FLTK's internal layout) + 2 extra
        int newWidth = (int)textW + 8;
        int curWidth = t.editor->linenumber_width();
        if (curWidth != newWidth) {
            t.editor->linenumber_width(newWidth);
            t.editor->redraw();
        }
    }
}

// View > Status Bar - toggle the bottom status bar visibility.
// Called from both the main menu bar and the right-click context menu.
// We always read the current config value and toggle it, because the
// FL_MENU_VALUE flag on popup menu items is unreliable (FLTK's internal
// popup copy is not the same array as menuBar()->menu()).
void MainWindow::cbToggleStatusbar(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    bool on = !self->m_cfg->getShowStatusbar();
    self->m_showStatusbar = on;
    self->m_cfg->setShowStatusbar(on);
    // Sync the main menu bar checkmark
    if (self->m_statusbarItem) { if (on) self->m_statusbarItem->set(); else self->m_statusbarItem->clear(); }
    self->layoutTabs();
    } catch (...) {
        opLog("MainWindow::cbToggleStatusbar: swallowed exception");
    }
}

// View > Menu Bar - toggle the menu bar visibility.
void MainWindow::cbToggleMenuBar(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    bool on = !self->m_cfg->getShowMenuBar();
    self->m_showMenuBar = on;
    self->m_cfg->setShowMenuBar(on);
    if (self->m_menuBarItem) { if (on) self->m_menuBarItem->set(); else self->m_menuBarItem->clear(); }
    self->layoutTabs();
    } catch (...) {
        opLog("MainWindow::cbToggleMenuBar: swallowed exception");
    }
}

// Query the current always-on-top state from config. The state is now
// controlled solely by the title bar pin button (the View menu item was
// removed), so we read it from Config instead of a menu toggle item.
bool MainWindow::alwaysOnTop() const {
    return m_cfg->getAlwaysOnTop();
}

// Apply always-on-top: persist to config, set the Win32 HWND_TOPMOST
// flag, and refresh the title bar pin button so it reflects the new
// state. Called from the title bar pin button.
void MainWindow::setAlwaysOnTop(bool on) {
    m_cfg->setAlwaysOnTop(on);
#if defined(_WIN32)
    HWND hwnd = fl_xid(this);
    if (hwnd) {
        SetWindowPos(hwnd,
                     on ? HWND_TOPMOST : HWND_NOTOPMOST,
                     0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
#endif
    syncTitleBar();
}

// View > Highlight Current Line - toggle current line highlight.
void MainWindow::cbToggleHighlightLine(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    bool on = !self->m_cfg->getHighlightCurrentLine();
    self->m_cfg->setHighlightCurrentLine(on);
    if (self->m_highlightLineItem) { if (on) self->m_highlightLineItem->set(); else self->m_highlightLineItem->clear(); }
    for (auto &t : self->m_tabsList) {
        t.editor->setLineHighlight(on);
    }
    } catch (...) {
        opLog("MainWindow::cbToggleHighlightLine: swallowed exception");
    }
}

// View > Show Space Symbol - toggle space-symbol dots.
void MainWindow::cbToggleShowWhitespace(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    bool on = !self->m_cfg->getShowWhitespace();
    self->m_cfg->setShowWhitespace(on);
    if (self->m_showWhitespaceItem) { if (on) self->m_showWhitespaceItem->set(); else self->m_showWhitespaceItem->clear(); }
    for (auto &t : self->m_tabsList) {
        t.editor->setShowSpaceSymbols(on);
    }
    } catch (...) {
        opLog("MainWindow::cbToggleShowWhitespace: swallowed exception");
    }
}

// View > Rounded Corners - toggle rounded corners on every app window.
// Win11 uses DWM with the theme border colour; Win10/8 fall back to
// region + hard-drawn 1px arc.
void MainWindow::cbToggleRoundedCorners(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    bool on = !self->m_cfg->getRoundedCorners();
    self->m_cfg->setRoundedCorners(on);   // syncFromConfig applies to main window
    windowChrome::setRoundedCornersEnabled(on);
    if (self->m_roundedCornersItem) {
        if (on) self->m_roundedCornersItem->set();
        else    self->m_roundedCornersItem->clear();
    }
    // Open dialogs in this process + the main window itself.
    windowChrome::reapplyRoundedCorners(on);
    // The ramp follows the corner radius, so every glow has to be rebuilt
    // even though no window geometry changed.
    windowShadow::syncAll();
    // Other Pecia instances (settings.ini is shared; m025 removed the
    // separate tool processes, so this is the only cross-process hop left).
    windowChrome::broadcastRoundedCorners(on);
    } catch (...) {
        opLog("MainWindow::cbToggleRoundedCorners: swallowed exception");
    }
}

// View > Window Shadow - toggle the outer glow on every app window.
// One process-wide switch: this window, any open dialog, and (via the
// broadcast) the windows of other running Pecia instances.
void MainWindow::cbToggleWindowShadow(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    const bool on = !self->m_cfg->getWindowShadow();
    self->m_cfg->setWindowShadow(on);
    if (self->m_windowShadowItem) {
        if (on) self->m_windowShadowItem->set();
        else    self->m_windowShadowItem->clear();
    }
    windowShadow::setEnabled(on);
    // Windows that were shown while the glow was off were still marked as
    // candidates, so they get it now; the rest lose theirs.
    windowShadow::applyAll();
    // Already-running tool processes.
    windowShadow::broadcastEnabled(on);
    } catch (...) {
        opLog("MainWindow::cbToggleWindowShadow: swallowed exception");
    }
}

// View > Font - opens FontDialog (system font picker).
void MainWindow::cbSelectFont(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    char curFont[64];
    self->m_cfg->getEditorFont(curFont, sizeof(curFont));

    FontDialog dlg(&self->m_theme, self->m_cfg->getUiFontSize(), curFont);
    if (!dlg.runModal()) return;               // cancelled
    const std::string &name = dlg.chosen();
    if (name.empty() || name == curFont) return;

    self->m_cfg->setEditorFont(name.c_str());
    for (auto &t : self->m_tabsList) {
        t.editor->setFontFace(name.c_str());
    }
    // 换字体后行号数字宽度变了，行号区宽度要按新字体重算
    // （updateLinenumberWidth 用 linenumber_font() 量的）。
    self->updateLinenumberWidth();
    // 预览跟随编辑器字体：字体名写进了注入 CSS，文档内容没变但样式变了，
    // 必须强制重渲染（与 togglePreview 同法）。
    if (self->m_preview && self->m_previewActive) {
        self->m_previewGate.invalidate();
        self->refreshPreview();
    }
    } catch (...) {
        opLog("MainWindow::cbSelectFont: swallowed exception");
    }
}

// View > Statistics... - full document plus the current non-empty selection.
void MainWindow::cbStatistics(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->activeTab()) return;
    Fl_Text_Buffer *buf = self->activeTab()->doc->buffer();
    if (!buf) return;

    auto statsFor = [](const char *text, int len) {
        TextStatisticsData s;
        calculateTextStatistics(text, len > 0 ? static_cast<std::size_t>(len) : 0, s);
        return s;
    };

    char *full = buf->text();
    const TextStatisticsData document = statsFor(full, buf->length());
    free(full);

    int selStart = 0, selEnd = 0;
    const bool hasSelection = buf->selection_position(&selStart, &selEnd) &&
                              selEnd > selStart;
    TextStatisticsData selection;
    if (hasSelection) {
        char *selected = buf->text_range(selStart, selEnd);
        selection = statsFor(selected, selEnd - selStart);
        free(selected);
    }

    auto rowsFor = [](const TextStatisticsData &s, bool includeBytes) {
        std::vector<InfoRow> rows = {
            { I18n::get("statistics.characters"), std::to_string(s.characters) },
            { I18n::get("statistics.wordchars"), std::to_string(s.charactersNoSpace) },
            { I18n::get("statistics.cjk"), std::to_string(s.cjkCharacters) },
            { I18n::get("statistics.words"), std::to_string(s.words) },
            { I18n::get("statistics.paragraphs"), std::to_string(s.paragraphs) },
            { I18n::get("statistics.emptylines"), std::to_string(s.emptyLines) },
            { I18n::get("statistics.lines"), std::to_string(s.lines) }
        };
        if (includeBytes)
            rows.push_back({ I18n::get("statistics.utf8bytes"),
                             std::to_string(s.utf8Bytes) });
        return rows;
    };

    std::vector<InfoRow> rows;
    if (hasSelection) {
        rows.push_back({ I18n::get("statistics.selection"), "" });
        auto selectedRows = rowsFor(selection, false);
        rows.insert(rows.end(), selectedRows.begin(), selectedRows.end());
        rows.push_back({ I18n::get("statistics.document"), "" });
    }
    auto documentRows = rowsFor(document, true);
    rows.insert(rows.end(), documentRows.begin(), documentRows.end());

    InfoWindow iw;
    iw.setTheme(&self->m_theme, self->m_cfg->getUiFontSize());
    iw.setTitle(I18n::get(hasSelection ? "statistics.title_selection"
                                       : "statistics.title"));
    iw.setWidth(340);
    iw.setRows(rows);
    iw.show();
    } catch (...) {
        opLog("MainWindow::cbStatistics: swallowed exception");
    }
}

// Edit > Go To... - shows the Go To bar
void MainWindow::cbGotoLine(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->canGoToLine()) return;
    Tab *t = self->activeTab();
    if (!t) return;

    if (self->m_findBar && self->m_findBar->visible()) {
        self->m_findBar->clearMatchHighlight();
        self->m_findBar->hide();
    }

    self->m_goToBar->setEditor(t->editor);
    self->m_goToBar->activate();
    self->layoutTabs();
    } catch (...) {
        opLog("MainWindow::cbGotoLine: swallowed exception");
    }
}

// Tools > Lua Script... - lazily create and show the script dialog.
