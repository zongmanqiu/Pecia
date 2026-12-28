// MainWindow_timers.cpp - MainWindow timer-driven behavior: status bar
// refresh, cursor blink, auto-save. Each callback is armed via
// Fl::add_timeout and re-arms itself (or is armed by scheduleAutoSave).
// Grouped here per the MVC-style guidance: timers are a distinct module
// managed by the window. Moved from MainWindow.cpp; member functions are
// part of the same MainWindow class declared in ui/MainWindow.h.
#include "ui/MainWindow.h"

#include "editor/Document.h"
#include "editor/Editor.h"
#include "core/Config.h"
#include "core/I18n.h"
#include "core/OpLog.h"
#include <FL/Fl_Text_Buffer.H>
#include "ui/Layout.h"
#include <FL/Fl.H>
#include <limits>
#include <stdio.h>
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")

// --------------------------------------------------------------------------
// 对话框内存整理：打开/保存/另存为对话框关闭后 2s 主动 EmptyWorkingSet
// （工作集交还系统，任务管理器运行内存回落到基线）。
// 每次对话框关闭后都会整理（对话框操作天然低频，无需冷却；
// 第二次打开对话框时 shell 页面本就要重新加载）。
// --------------------------------------------------------------------------
void MainWindow::scheduleTrimSoon()
{
    Fl::remove_timeout(trimSoonCb, this);
    Fl::add_timeout(2.0, trimSoonCb, this);
}

void MainWindow::trimSoonCb(void *data)
{
    auto *win = static_cast<MainWindow *>(data);
    if (!win) return;
    // Red line 6: timer callback - never let an exception escape.
    try {
        // Skip the trim when the window holds a large document: EmptyWorkingSet
        // evicts the whole text buffer from the working set, and the NEXT
        // activation has to soft-fault every page back in - with a 50 MB file
        // that is exactly the "switching between document windows feels
        // sluggish" symptom (editing stays smooth, focus switch does not).
        {
            long long total = 0;
            for (auto &t : win->m_tabsList)
                if (t.doc && t.doc->buffer())
                    total += t.doc->buffer()->length();
            if (total > kTrimSkipBytes) return;
        }
        EmptyWorkingSet(GetCurrentProcess());
    } catch (...) {
        opLog("trimSoonCb: swallowed exception");
    }
}

// One-shot timeout callback - refreshes the status bar once and is done.
// Using add_timeout(0.0, ...) instead of add_idle() means we never have
// to call remove_idle() (and getting that match wrong was the source of
// a real CPU-leak bug: idle handlers piled up on every key press).
void MainWindow::statusUpdateCb(void *data) {
    auto *self = static_cast<MainWindow *>(data);
    if (!self) return;
    // Red line 6: timer callback - never let an exception escape (fastfail).
    try {
        self->updateStatusBar();
        // 预览状态归一化（兜"分屏下把内容删空"的输入路径）：空文档 + 仅预览 →
        // 退回分屏；菜单"仅预览"的置灰跟着"当前文档是否为空"走——菜单项亮着但
        // 点下去被拒绝时，界面上没有任何反馈，看起来就是坏了。每次按键后跑一次，
        // 判空是 O(1) 短路（长度 0 / 超长不扫内容，见 hasPreviewContent）。
        self->normalizePreviewState();
        // If line highlight is on, update it when cursor moves to a new line.
        // updateLineHighlight() is a no-op if the line hasn't changed.
        if (self->m_cfg->getHighlightCurrentLine()) {
            Tab *t = self->activeTab();
            if (t) t->editor->updateLineHighlight();
        }
    } catch (...) {
        opLog("statusUpdateCb: swallowed exception");
    }
}

// Cursor blink timer callback. Toggles the active editor's cursor
// visibility and re-arms the timer for the next tick. We only touch
// the currently focused editor so hidden tabs don't get redrawn.
//
// Notes:
//  - Fl_Text_Display::show_cursor(int) sets the internal mCursorOn
//    flag; the actual drawing happens on the next redraw.
//  - We skip the toggle when the window has no focus or the editor
//    doesn't have focus - in those cases the cursor should stay off
//    anyway, and we avoid pointless redraws.
//  - The timer keeps running for the window's lifetime; at ~500ms with
//    a tiny callback the cost is negligible.
void MainWindow::cursorBlinkCb(void *data) {
    auto *self = static_cast<MainWindow *>(data);
    if (!self) return;
    // Red line 6: timer callback. Re-arm outside the try so one failure
    // cannot permanently stop the blinking caret.
    try {
        self->m_cursorVisible = !self->m_cursorVisible;
        Tab *t = self->activeTab();
        if (t && Fl::focus() == t->editor && self->shown()) {
            t->editor->show_cursor(self->m_cursorVisible ? 1 : 0);
            t->editor->damage(FL_DAMAGE_CHILD);
        }
    } catch (...) {
        opLog("cursorBlinkCb: swallowed exception");
    }
    Fl::add_timeout(0.5, cursorBlinkCb, self);
}

void MainWindow::scheduleDraftSave()
{
    // 2 秒防抖 + 4 秒陈旧上限：每次按键都顺延防抖，连续输入时草稿会一直
    // 停在旧版本——崩溃丢失窗口不受限。超过上限就只等 0.2 秒强制落一次。
    const double now = static_cast<double>(GetTickCount64()) / 1000.0;
    if (m_draftPendingSince <= 0.0) m_draftPendingSince = now;
    Tab *tab = activeTab();
    if (tab) tab->draftSavePending = true;
    // 一旦进入强制收尾倒计时，就不因后续按键重排定时器：否则按住键的
    // 键盘重复（~31ms/次）会让 0.2s 定时器永远到不了期，整段输入零落盘。
    if (m_draftForceFlushPending) return;
    const bool stale = (now - m_draftPendingSince > 4.0);
    if (stale) m_draftForceFlushPending = true;
    Fl::remove_timeout(draftSaveCb, this);
    Fl::add_timeout(stale ? 0.2 : 2.0, draftSaveCb, this);
}

void MainWindow::draftSaveCb(void *data)
{
    try {
        auto *self = static_cast<MainWindow *>(data);
        if (self) self->saveUnnamedDrafts();
    } catch (const std::exception &e) {
        opLog("draft-save timer failed: %s", e.what());
    } catch (...) {
        opLog("draft-save timer failed: unknown exception");
    }
}

void MainWindow::saveUnnamedDrafts()
{
    bool failed = false;
    for (auto &tab : m_tabsList) {
        Document *doc = tab.doc;
        if (!tab.draftSavePending) continue;
        tab.draftSavePending = false;
        if (!doc || doc->filePath()[0] || !doc->isDirty()) continue;
        Fl_Text_Buffer *buffer = doc->buffer();
        if (!buffer) continue;
        if (!tab.draftId.empty() && tab.draftContentRev == doc->contentRev()) continue;
        if (buffer->length() > std::numeric_limits<int>::max()) {
            failed = true;
            continue;
        }
        if (tab.draftId.empty()) tab.draftId = pecia::DraftStore::newId();
        pecia::DraftRecord record;
        record.id = tab.draftId;
        char *text = buffer->text();
        if (!text) {
            failed = true;
            continue;
        }
        record.text.assign(text, static_cast<std::size_t>(buffer->length()));
        free(text);
        record.encoding = doc->encoding();
        record.eol = doc->eol();
        record.ownerPid = static_cast<std::uint64_t>(GetCurrentProcessId());
        record.ownerCreatedTime = pecia::DraftStore::currentProcessCreationTime();
        if (!m_draftStore.save(record)) {
            failed = true;
            tab.draftSavePending = true;   // 落盘失败：保留待存标记，下次编辑会重试
        } else {
            tab.draftContentRev = doc->contentRev();
        }
    }
    m_draftPendingSince = 0.0;   // 本轮已尝试落盘，重新计时陈旧上限
    m_draftForceFlushPending = false;  // 收尾定时器已消费，下一轮输入可重新排防抖
    if (failed) {
        m_scriptNotice.key = "status.draftfailed";
        m_scriptNotice.arg = 0;
        m_scriptNotice.hasArg = false;
        updateStatusBar();
    }
}

bool MainWindow::retireDraft(Tab &tab)
{
    if (tab.draftId.empty()) {
        tab.draftSavePending = false;
        return true;
    }
    if (m_draftStore.remove(tab.draftId)) {
        tab.draftId.clear();
        tab.draftContentRev = 0;
        tab.draftSavePending = false;
        updateStatusBar();
        return true;
    }
    m_scriptNotice.key = "status.draftfailed";
    m_scriptNotice.arg = 0;
    m_scriptNotice.hasArg = false;
    updateStatusBar();
    return false;
}

// --------------------------------------------------------------------------
// Auto-save: silently save all dirty documents that have a file path.
// --------------------------------------------------------------------------
void MainWindow::autoSaveCb(void *data) {
    auto *self = static_cast<MainWindow *>(data);
    if (!self) return;

    int interval = self->m_cfg->getAutoSaveInterval();
    if (interval <= 0) {
        // Record the disabled state: otherwise the stale armed interval makes
        // scheduleAutoSave() think a timer is still running and re-enabling
        // auto-save never arms one again.
        self->m_autoSaveArmedInterval = 0;
        return;
    }

    // Red line 6: timer callback. saveFile() does file IO and the UI updates
    // can allocate; an escaping exception here would fastfail (0xC0000409)
    // and bypass the crash handler. Swallow and log, then re-arm regardless
    // so a single failure cannot silently kill auto-save for the session.
    try {
        // Save every dirty tab that already has a file path.
        // Unnamed files are skipped (no prompt).
        for (int i = 0; i < (int)self->m_tabsList.size(); ++i) {
            Document *doc = self->m_tabsList[i].doc;
            if (!doc->isDirty()) continue;
            if (!doc->filePath()[0]) continue;   // never auto-save unnamed
            // A lossy target needs an explicit user choice ("save as UTF-8").
            // Skip it here instead of popping a modal from the timer callback.
            if (!doc->canEncode(doc->encoding())) continue;
            doc->saveFile();
            // Silently update UI (no error alert on failure — auto-save
            // should be unobtrusive).
            self->updateTabLabel(i);
            self->updateTitle();
            self->updateStatusBar();
        }
    } catch (...) {
        opLog("autoSaveCb: swallowed exception");
    }

    // Re-arm for the next interval and remember the active period.
    self->m_autoSaveArmedInterval = interval;
    Fl::add_timeout((double)interval, autoSaveCb, self);
}

void MainWindow::scheduleAutoSave() {
    const int interval = m_cfg->getAutoSaveInterval();
    // syncFromConfig() runs for every settings.ini change. Re-arm only when
    // the effective interval actually changes; unrelated settings must not
    // continually postpone a due auto-save. The first call always arms.
    if (interval == m_autoSaveArmedInterval) return;
    m_autoSaveArmedInterval = interval;
    Fl::remove_timeout(autoSaveCb, this);
    if (interval > 0) {
        Fl::add_timeout((double)interval, autoSaveCb, this);
    }
}

// --------------------------------------------------------------------------
// UI construction helpers
// --------------------------------------------------------------------------

