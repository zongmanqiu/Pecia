// MainWindow_lang.cpp - MainWindow language switching and Recent Files
// menu. Moved here from MainWindow.cpp so the main window file stays
// manageable. Member functions defined in this translation unit are part
// of the same MainWindow class declared in ui/MainWindow.h.
#include "ui/MainWindow.h"

#include "editor/Document.h"
#include "editor/Editor.h"
#include "core/Config.h"
#include "core/Theme.h"
#include "core/I18n.h"
#include "core/OpLog.h"
#include "ui/Layout.h"
#include "ui/GoTo.h"
#include "ui/FindReplace.h"
#include "ui/SidePanel.h"
#include "AIChat/AIChatPane.h"
#include <FL/Fl_Menu_Item.H>
#include <FL/Fl_Menu_Bar.H>
#include <FL/fl_draw.H>
#include <FL/filename.H>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

// blending with the title-bar strip.
// all languages, making them a stable identifier.
void MainWindow::cbSetLanguage(Fl_Widget *w, void *data) {
    try {
    // For dynamic FL_SUBMENU_POINTER menus, data is the language code
    // (user_data_ of the menu item), not the MainWindow*.
    const char *code = static_cast<const char *>(data);
    if (!code || !*code) return;

    // Get MainWindow* from the menu bar's parent widget.
    // RTTI is disabled in FLTK builds, so use static_cast.
    // w->parent() returns Fl_Group*, cast to MainWindow*.
    Fl_Group *parent = w->parent();
    if (!parent) return;
    MainWindow *self = static_cast<MainWindow *>(parent);
    if (!self) return;

    self->m_pendingLangCode = code;
    Fl::remove_timeout(s_applyLangDeferred, self);
    Fl::add_timeout(0.0, s_applyLangDeferred, self);
    } catch (...) {
        opLog("MainWindow::cbSetLanguage: swallowed exception");
    }
}

void MainWindow::s_applyLangDeferred(void *data) {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->m_pendingLangCode) return;
    // Red line 6: timer callback - never let an exception escape.
    try {
        const char *code = self->m_pendingLangCode;
        self->m_pendingLangCode = nullptr;
        if (!self->m_alive || !self->m_alive->load()) return;
        if (!I18n::load(code)) {
            // If the requested language file is missing, fall back to English
            // so the UI stays usable rather than showing raw keys.
            I18n::load("en");
        }
        self->m_cfg->setLang(code);
        // Re-translate the menu bar so the new language takes effect
        // immediately - without this, only the radio check mark moves and
        // the labels stay in the previous language.
        self->applyLanguageToMenu();
        // The dynamic View > Theme submenu (FL_SUBMENU_POINTER) is invisible to
        // applyLanguageToMenu(); its labels come from each theme file's name.<lang>.
        self->refreshThemeMenuLabels();
        // The side panel's synthetic rows ("no file open" / "empty folder" /
        // "no headings") are rebuilt with the new I18n table; the tab labels are
        // drawn live, but row labels were cached until the next rescan.
        if (self->m_sidePanel) self->m_sidePanel->refreshLanguage();
        self->updateStatusBar();
        // Refresh the find/replace bar labels as well.
        if (self->m_findBar) self->m_findBar->refreshLabels();
        if (self->m_goToBar) self->m_goToBar->refreshLabels();
        // m025: in-process tool windows keep their own label tables and
        // shortcut registries - refresh them with the new language.
        if (self->m_aiChat)  { self->m_aiChat->refreshLabels();  self->m_aiChat->applyShortcuts(); }
        // Rebuild the script bar: script display names come from each
        // script's ==Meta== block (@name.<current language>), which depends
        // on the new language. The rebuild also refreshes the script
        // shortcut registry.
        self->rebuildScriptBar();

        // Sync theme too: some lang files may have been placed next to new
        // theme files, so reapply colours for consistency.
        self->applyThemeColors();
    } catch (...) {
        opLog("s_applyLangDeferred: swallowed exception");
    }
}

// Rebuild the Recent Files submenu from Config. Allocates a new
// Fl_Menu_Item array (m_recentMenu) sized to recentCount + 2 (one for
// each entry plus the trailing nullptr terminator, or a single disabled
// "(empty)" entry + terminator when there are no recent files).
//
// The FL_SUBMENU_POINTER flag on the parent "Recent Files" item tells
// FLTK to read its user_data() as a pointer to this submenu array.
void MainWindow::refreshRecentMenu() {
    // Pick up entries that other Pecia windows added since this process
    // started (single-tab mode runs one process per opened file).
    if (m_cfg) m_cfg->recentSync();

    // Free the previous array and its _strdup'd strings (if any).
    if (m_recentMenu) {
        for (int i = 0; i < m_recentMenuSize; ++i) {
            if (m_recentMenu[i].text) free((void *)m_recentMenu[i].text);
        }
        delete[] m_recentMenu;
        m_recentMenu = nullptr;
    }
    m_recentMenuSize = 0;

    int n = m_cfg->recentCount();
    if (n <= 0) {
        // Single disabled "(empty)" entry + nullptr terminator
        m_recentMenuSize = 2;
        m_recentMenu = new Fl_Menu_Item[m_recentMenuSize];
        memset(m_recentMenu, 0, sizeof(Fl_Menu_Item) * m_recentMenuSize);
        m_recentMenu[0].text = _strdup("(empty)");
        m_recentMenu[0].flags = FL_MENU_INACTIVE;
    } else {
        m_recentMenuSize = n + 1;  // entries + nullptr terminator
        m_recentMenu = new Fl_Menu_Item[m_recentMenuSize];
        memset(m_recentMenu, 0, sizeof(Fl_Menu_Item) * m_recentMenuSize);
        // Write cursor separate from the source index: a hole (text == 0)
        // in the middle makes FLTK treat the array as ended, silently
        // dropping every newer entry, and would desync cbOpenRecent's idx.
        int w = 0;
        for (int i = 0; i < n; ++i) {
            char path[FL_PATH_MAX];
            m_cfg->recentGet(i, path, sizeof(path));
            if (!path[0]) continue;
            const char *base = fl_filename_name(path);
            char label[FL_PATH_MAX + 64];
            // Zero-padded two-digit index ("01".."10"): keeps every row
            // aligned and stops the 10th entry from losing its number.
            // 5-space gap between index, filename, and path.
            snprintf(label, sizeof(label),
                     "%02d     %s     %s",
                     w + 1, base ? base : path, path);
            m_recentMenu[w].text = _strdup(label);
            m_recentMenu[w].callback_ = cbOpenRecent;
            m_recentMenu[w].user_data_ = reinterpret_cast<void *>((intptr_t)i);
            ++w;
        }
        m_recentMenuSize = w + 1;   // shrink to entries actually written
    }

    // Point the parent "Recent Files" entry's user_data at the new
    // array. We use the cached pointer from m_recentMenuItem (captured
    // in the constructor while the menu was still in English) instead
    // of find_item() - the English path lookup would fail once the
    // menu has been translated to Chinese, leaving the parent pointing
    // at freed memory (use-after-free crash on the next submenu open).
    if (m_recentMenuItem) {
        m_recentMenuItem->user_data(m_recentMenu);
    }
    m_menu->redraw();
}

void MainWindow::cbOpenRecent(Fl_Widget *w, void *data) {
    try {
    // `w` is the Fl_Menu_Bar that fired the callback; its parent is the
    // MainWindow. `data` is the per-item user_data we stored in
    // refreshRecentMenu() - the recent-files index (cast through intptr_t).
    Fl_Menu_Bar *mb = dynamic_cast<Fl_Menu_Bar *>(w);
    if (!mb) return;
    MainWindow *mw = dynamic_cast<MainWindow *>(mb->parent());
    if (!mw) return;
    intptr_t idx = reinterpret_cast<intptr_t>(data);
    if (idx < 0 || idx >= mw->m_cfg->recentCount()) return;
    char path[FL_PATH_MAX];
    mw->m_cfg->recentGet((int)idx, path, sizeof(path));
    if (!path[0]) return;
    mw->openFile(path);
    } catch (...) {
        opLog("MainWindow::cbOpenRecent: swallowed exception");
    }
}

// File > Clear Recent Files - wipe the recent-files list and the
// backing "recent file.ini" on disk, then refresh the submenu so the
// change is visible immediately.
void MainWindow::cbClearRecent(Fl_Widget *w, void * /*data*/) {
    try {
    Fl_Menu_Bar *mb = dynamic_cast<Fl_Menu_Bar *>(w);
    if (!mb) return;
    MainWindow *mw = dynamic_cast<MainWindow *>(mb->parent());
    if (!mw) return;
    mw->m_cfg->recentClear();
    mw->refreshRecentMenu();
    } catch (...) {
        opLog("MainWindow::cbClearRecent: swallowed exception");
    }
}

