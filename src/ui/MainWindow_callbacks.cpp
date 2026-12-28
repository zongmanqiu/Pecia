// MainWindow_callbacks.cpp - MainWindow menu callbacks (File/Edit/View/
// Settings/Help menu handlers, test dialogs, modify/close callbacks).
// Moved here from MainWindow.cpp so the main window file stays
// manageable. Member functions defined in this translation unit are part
// of the same MainWindow class declared in ui/MainWindow.h.
#include "ui/MainWindow.h"

#include "core/I18n.h"
#include "core/Config.h"
#include "core/ShortcutCore.h"
#include "core/PathUtils.h"   // exeDir (cbUserGuide)
#include "core/ShortcutCore.h"   // shortcutCore_resetDialogOkCache
#include "core/EncodingCore.h"   // wideToUtf8（时间/日期插入用）
#include "AIChat/AiChatLog.h"     // 文件即状态的对话日志（与 AI 窗口共用）

#include "editor/Document.h"
#include "editor/Editor.h"
#include "ui/FindReplace.h"
#include "ui/GoTo.h"
#include "ui/SidePanel.h"
#include "ui/SettingsDialog.h"
#include "ui/ShortcutDialog.h"
#include "ui/ConfirmDialog.h"
#include "ui/InfoWindow.h"
#include "ui/AboutDialog.h"
#include "ui/ParamDialog.h"
#include "mdview/preview_panel.h"   // PreviewPanel::view()：预览选区复制/全选路由
#include "ui/UpdateDialog.h"
#include <FL/Fl.H>
#include <FL/Fl_Window.H>
#include <FL/Fl_Box.H>
#include <cstdlib>

#include "core/Config.h"
#include "core/Theme.h"
#include "core/I18n.h"
#include "core/UiBridge.h"
#include "core/OpLog.h"
#include "script/LuaParamParser.h"
#include "script/ScriptManager.h"
#include "ui/Layout.h"
#include <FL/Fl_Menu_Item.H>
#include <FL/Fl_Menu_Bar.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Text_Editor.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/fl_ask.H>
#include <FL/filename.H>
#include <FL/fl_string_functions.h>
#include <FL/fl_draw.H>
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <string>
#include <vector>
#include <cctype>

// UTF-8 -> UTF-16（宽字符 Win32 API 入参；中文路径/URL 下 ANSI 版失效）
static std::wstring widen(const std::string &utf8) {
    if (utf8.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &w[0], n);
    while (!w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}


//   - In multi-tab mode: creates a new tab, leaving existing ones alone.
void MainWindow::cbNew(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (self) self->newFile();
    } catch (...) {
        opLog("MainWindow::cbNew: swallowed exception");
    }
}

// File > New Window - launch a fresh, independent Pecia process so the
// user can work on a separate set of files without disturbing the
// current window's tabs. We pass the current window position via
// PECIA_POS environment variable so the new window cascades.
void MainWindow::cbNewWindow(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
#if defined(_WIN32)
    wchar_t exePathW[MAX_PATH] = L"";
    if (GetModuleFileNameW(nullptr, exePathW, MAX_PATH) > 0) {
        char posValue[128];
        int x = self ? self->x() : 0;
        int y = self ? self->y() : 0;
        snprintf(posValue, sizeof(posValue), "%d,%d", x, y);
        SetEnvironmentVariableA("PECIA_POS", posValue);
        ShellExecuteW(nullptr, L"open", exePathW, nullptr, nullptr, SW_SHOWNORMAL);
    }
#else
    // Re-exec ourselves with PECIA_POS environment variable
    extern char **__argv;
    char posEnv[128];
    int x = self ? self->x() : 0;
    int y = self ? self->y() : 0;
    snprintf(posEnv, sizeof(posEnv), "PECIA_POS=%d,%d", x, y);
    putenv(posEnv);
    char *argv[] = { __argv[0], nullptr };
    execv(__argv[0], argv);
#endif
    } catch (...) {
        opLog("MainWindow::cbNewWindow: swallowed exception");
    }
}

void MainWindow::cbOpen(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;

    // Get starting directory
    char lastDirA[FL_PATH_MAX];
    self->m_cfg->getLastDir(lastDirA, sizeof(lastDirA), ".");
    if (!lastDirA[0]) { lastDirA[0] = '.'; lastDirA[1] = 0; }
    WCHAR lastDirW[FL_PATH_MAX];
    MultiByteToWideChar(CP_UTF8, 0, lastDirA, -1, lastDirW, FL_PATH_MAX);

    IFileOpenDialog *pfd = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_IFileOpenDialog, (void**)&pfd);
    if (FAILED(hr) || !pfd) return;

    // Filter labels follow the UI language; the patterns stay language-neutral.
    const std::wstring wAll    = widen(I18n::get("filedlg.all"));
    const std::wstring wText   = widen(I18n::get("filedlg.text"));
    const std::wstring wMd     = widen(I18n::get("filedlg.markdown"));
    const std::wstring wLog    = widen(I18n::get("filedlg.log"));
    const std::wstring wConfig = widen(I18n::get("filedlg.config"));
    const std::wstring wData   = widen(I18n::get("filedlg.data"));
    COMDLG_FILTERSPEC fileTypes[] = {
        { wAll.c_str(),               L"*.*" },
        { wText.c_str(),              L"*.txt" },
        { wMd.c_str(),                L"*.md" },
        { wLog.c_str(),               L"*.log" },
        { wConfig.c_str(),            L"*.ini;*.cfg;*.bat;*.ps1" },
        { wData.c_str(),              L"*.csv;*.json;*.xml" },
    };
    pfd->SetFileTypes(ARRAYSIZE(fileTypes), fileTypes);
    pfd->SetFileTypeIndex(1);   // 默认：所有文件 (*)

    IShellItem *psiFolder = nullptr;
    hr = SHCreateItemFromParsingName(lastDirW, nullptr, IID_IShellItem, (void**)&psiFolder);
    if (SUCCEEDED(hr) && psiFolder) {
        pfd->SetFolder(psiFolder);
        psiFolder->Release();
    }

    hr = pfd->Show(nullptr);
    if (FAILED(hr)) {
        pfd->Release();
        self->scheduleTrimSoon();   // 对话框关闭：回收其加载的 DLL 工作集
        return;
    }

    IShellItem *psiResult = nullptr;
    hr = pfd->GetResult(&psiResult);
    if (FAILED(hr) || !psiResult) { pfd->Release(); self->scheduleTrimSoon(); return; }

    PWSTR pszPath = nullptr;
    hr = psiResult->GetDisplayName(SIGDN_FILESYSPATH, &pszPath);
    if (SUCCEEDED(hr) && pszPath) {
        // IFileDialog can return paths longer than FL_PATH_MAX. Convert by
        // measured length so truncation never opens a different file.
        const int needed = WideCharToMultiByte(CP_UTF8, 0, pszPath, -1,
                                                nullptr, 0, nullptr, nullptr);
        std::string chosen;
        if (needed > 0) {
            chosen.assign(static_cast<size_t>(needed), '\0');
            if (WideCharToMultiByte(CP_UTF8, 0, pszPath, -1, &chosen[0],
                                    needed, nullptr, nullptr) > 0) {
                chosen.resize(static_cast<size_t>(needed - 1));
            } else {
                chosen.clear();
            }
        }
        CoTaskMemFree(pszPath);

        if (!chosen.empty()) {
            const size_t slash = chosen.find_last_of("\\/");
            if (slash != std::string::npos)
                self->m_cfg->setLastDir(chosen.substr(0, slash).c_str());
            self->openFile(chosen.c_str());
        }
    }
    psiResult->Release();
    pfd->Release();
    self->scheduleTrimSoon();   // 对话框关闭：回收其加载的 DLL 工作集
    } catch (...) {
        opLog("MainWindow::cbOpen: swallowed exception");
    }
}

void MainWindow::cbSave(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (self) self->doSave(self->activeTabIndex());
    if (self) self->scheduleTrimSoon();
    } catch (...) {
        opLog("MainWindow::cbSave: swallowed exception");
    }
}

void MainWindow::cbSaveAs(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (self) self->doSaveAs(self->activeTabIndex());
    if (self) self->scheduleTrimSoon();
    } catch (...) {
        opLog("MainWindow::cbSaveAs: swallowed exception");
    }
}

void MainWindow::cbClose(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (self) self->closeCurrentTab();
    } catch (...) {
        opLog("MainWindow::cbClose: swallowed exception");
    }
}

void MainWindow::cbExit(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    // Close all tabs (prompting for each unsaved one). When only one tab
    // is left, closeCurrentTab() hides the window instead of deleting the
    // tab, so loop only while more than one tab remains, then close the
    // last tab explicitly (it hides the window) and hide_all_windows()
    // as a fallback. The old `while (!m_tabsList.empty())` loop never
    // terminated because the final closeCurrentTab() keeps the list
    // non-empty - a main-thread infinite hang (fixed).
    while (self->m_tabsList.size() > 1) {
        if (!self->closeCurrentTab()) return;   // user cancelled
    }
    if (!self->m_tabsList.empty()) {
        if (!self->closeCurrentTab()) return;   // user cancelled (last tab)
    }
    Fl::hide_all_windows();
    } catch (...) {
        opLog("MainWindow::cbExit: swallowed exception");
    }
}

void MainWindow::cbUndo(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->activeTab() || !self->activeTab()->doc->isEditable()) return;
    opLog("undo: begin len=%d", self->activeTab()->editor->buffer()->length());
    Fl_Text_Editor::kf_undo(0, self->activeTab()->editor);
    opLog("undo: end len=%d canUndo=%d",
          self->activeTab()->editor->buffer()->length(),
          self->activeTab()->editor->buffer()->can_undo());
    } catch (...) {
        opLog("MainWindow::cbUndo: swallowed exception");
    }
}

void MainWindow::cbRedo(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->activeTab() || !self->activeTab()->doc->isEditable()) return;
    Fl_Text_Editor::kf_redo(0, self->activeTab()->editor);
    } catch (...) {
        opLog("MainWindow::cbRedo: swallowed exception");
    }
}

void MainWindow::cbCut(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->activeTab() || !self->activeTab()->doc->isEditable()) return;
    Fl_Text_Editor::kf_cut(0, self->activeTab()->editor);
    } catch (...) {
        opLog("MainWindow::cbCut: swallowed exception");
    }
}

void MainWindow::cbCopy(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->activeTab()) return;
    // 预览选区优先：预览是只读视图，复制的是渲染出来的文字。仅在"焦点在
    // 预览"或"仅预览"（编辑区被隐藏、焦点必然在预览）时生效；否则照旧复制
    // 编辑区的选区（两处选区互不影响）。
    if (self->m_preview) {
        ViewWidget *v = self->m_preview->view();
        if (v && (self->m_previewOnly || Fl::focus() == v)) {
            v->copy_selection();
            return;
        }
    }
    Fl_Text_Editor::kf_copy(0, self->activeTab()->editor);
    } catch (...) {
        opLog("MainWindow::cbCopy: swallowed exception");
    }
}

void MainWindow::cbPaste(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->activeTab() || !self->activeTab()->doc->isEditable()) return;
    Editor *ed = self->activeTab()->editor;
    // 剪贴板里没有文本、只有图片/文件时，素材落盘 + 插入链接（选项默认关，
    // 由 Editor::pasteMedia 自己判断）。有文本时它立刻返回 false，走默认粘贴。
    if (ed && ed->pasteMedia()) return;
    Fl_Text_Editor::kf_paste(0, ed);
    } catch (...) {
        opLog("MainWindow::cbPaste: swallowed exception");
    }
}

void MainWindow::cbDelete(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->activeTab() || !self->activeTab()->doc->isEditable()) return;
    Fl_Text_Buffer *buf = self->activeTab()->doc->buffer();
    int start, end;
    // With a selection: remove it. Without one: delete the character at
    // the cursor (same as the editor's native Delete binding, so the
    // Delete menu shortcut never swallows character deletion).
    if (buf->selection_position(&start, &end)) {
        buf->remove(start, end);
    } else {
        Fl_Text_Editor::kf_delete(0, self->activeTab()->editor);
    }
    } catch (...) {
        opLog("MainWindow::cbDelete: swallowed exception");
    }
}

void MainWindow::cbSelectAll(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->activeTab()) return;
    // 与 cbCopy 同一条路由：焦点在预览 / 仅预览 → 选预览里的文字，
    // 否则选编辑区全文。
    if (self->m_preview) {
        ViewWidget *v = self->m_preview->view();
        if (v && (self->m_previewOnly || Fl::focus() == v)) {
            v->select_all();
            return;
        }
    }
    Fl_Text_Buffer *buf = self->activeTab()->doc->buffer();
    buf->select(0, buf->length());
    self->activeTab()->editor->redraw();
    } catch (...) {
        opLog("MainWindow::cbSelectAll: swallowed exception");
    }
}

// 当前时间/日期（记事本同款，F5）。有选区时替换选区，否则插在光标处；
// 光标随后停在插入内容之后，连按 F5 不会互相覆盖。
//
// 格式刻意不写死：交给系统的本地区域设置（GetTimeFormatEx /
// GetDateFormatEx + LOCALE_NAME_USER_DEFAULT）。这样中文系统出
// "18:53 2026/10/5"、英文系统出 "6:53 PM 10/5/2026"，16 个语言版本都不用
// 维护格式表，也和记事本的行为保持一致。
void MainWindow::cbTimeDate(Fl_Widget * /*w*/, void *data) {
    // FLTK 回调边界：异常不能逃出事件循环（AGENTS.md 一.6 / 开发指南十.2）。
    try {
        MainWindow *self = static_cast<MainWindow *>(data);
        if (!self) return;
        Tab *t = self->activeTab();
        // 与 cbDelete 一致：不可编辑（只读文件 / 仅预览编辑锁）不写入。
        if (!t || !t->doc || !t->editor || !t->doc->isEditable()) return;

        SYSTEMTIME st;
        GetLocalTime(&st);

        wchar_t timeBuf[64] = {0};
        wchar_t dateBuf[64] = {0};
        // TIME_NOSECONDS：记事本只到分钟，秒对"插入时间戳"没有意义。
        GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &st,
                        nullptr, timeBuf, (int)std::size(timeBuf));
        GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &st,
                        nullptr, dateBuf, (int)std::size(dateBuf), nullptr);

        // 时区/区域名可能带 Unicode，先转 UTF-8 再交给 buffer（内部统一 UTF-8）。
        // 注意 wideToUtf8() 对 len<=0 直接返回 out=nullptr，所以必须传真实长度，
        // 不能图省事传 -1。
        char *timeUtf8 = nullptr;
        char *dateUtf8 = nullptr;
        int timeLen = 0;
        int dateLen = 0;
        const int timeWLen = (int)wcslen(timeBuf);
        const int dateWLen = (int)wcslen(dateBuf);
        if (timeWLen == 0) return;
        if (!wideToUtf8(timeBuf, timeWLen, &timeUtf8, &timeLen) || !timeUtf8) return;
        std::string stamp(timeUtf8);
        delete[] timeUtf8;   // wideToUtf8() 用 new[] 分配，必须配对 delete[]
        if (dateWLen > 0 &&
            wideToUtf8(dateBuf, dateWLen, &dateUtf8, &dateLen) && dateUtf8) {
            stamp += ' ';
            stamp += dateUtf8;
            delete[] dateUtf8;   // 同上
        }
        if (stamp.empty()) return;

        Fl_Text_Buffer *buf = t->doc->buffer();
        int start = 0;
        int end = 0;
        if (buf->selection_position(&start, &end)) {
            buf->replace(start, end, stamp.c_str());
            end = start + (int)stamp.size();
        } else {
            start = t->editor->insert_position();
            buf->insert(start, stamp.c_str());
            end = start + (int)stamp.size();
        }
        // 光标移到插入内容之后，并清掉选区（否则下一次 F5 会把刚插入的内容又替掉）。
        buf->unselect();
        t->editor->insert_position(end);
        t->editor->show_insert_position();
        t->editor->redraw();
    } catch (...) {
        opLog("cbTimeDate: unknown exception");
    }
}

// 取选中文本（trim 后返回）；无选中返回空
static std::string selected_trimmed(Fl_Text_Buffer *buf)
{
    if (!buf) return {};
    // selection_text() 每次调用都会 malloc 一块；只调一次并复用结果，
    // 否则第一次判空拿到的那块永远没人释放。
    int start = 0, end = 0;
    if (!buf->selection_position(&start, &end) || end <= start) return {};
    char *raw = buf->selection_text();
    if (!raw) return {};
    std::string s(raw, static_cast<size_t>(end - start));
    ::free((void *)raw);   // selection_text() returns malloc'd memory
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// URL 编码（查询参数用）
static std::string url_encode(const std::string &s)
{
    std::string out;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            out += (char)c;
        else {
            char buf[4];
            snprintf(buf, sizeof(buf), "%%%02X", c);
            out += buf;
        }
    }
    return out;
}

// 打开选中的 URL（http/https）；非 URL 无操作（已移除——Ctrl+Click 覆盖）
// （无）

// 按配置的搜索引擎 URL 模板搜索选中内容（%s = 选中内容）
void MainWindow::cbSearchSelection(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->activeTab()) return;
    std::string sel = selected_trimmed(self->activeTab()->doc->buffer());
    if (sel.empty()) return;
    char tmpl[512];
    self->m_cfg->getSearchEngineUrl(tmpl, sizeof(tmpl));
    std::string url = tmpl;
    std::string enc = url_encode(sel);
    size_t pos = url.find("%s");
    if (pos != std::string::npos)
        url.replace(pos, 2, enc);
    else
        url += enc;   // 模板不含 %s：追加到末尾
    ShellExecuteW(nullptr, L"open", widen(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } catch (...) {
        opLog("MainWindow::cbSearchSelection: swallowed exception");
    }
}

// 选中内容"引用到 AI"：把选区放进 AI 输入框待发送，**不自动发请求、不清空
// 选区**。用户还没说要翻译、润色还是总结，直接把原文当 user 消息发出是错误的
// 默认（报告 P0）。 AI 栏按需打开（幂等），输入框追加在已有文字之后；用户写
// 好指令自己点发送。与"搜索选中内容"的区别：这里不加工内容、不选搜索引擎。
void MainWindow::cbSendToAi(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    Tab *tab = self->activeTab();
    if (!tab || !tab->doc) return;
    std::string sel = selected_trimmed(tab->doc->buffer());
    if (sel.empty()) return;
    self->quoteToAiChat(sel);            // 保留选区：原文还在，可继续引用或改写
    } catch (...) {
        opLog("MainWindow::cbSendToAi: swallowed exception");
    }
}

// 把文本交给 AI 窗口。**文件即状态**：直接把文本作为一条 user 记录追加进
// 共享的对话日志（ai_chat.txt，与 AI 窗口同一个文件），然后确保 AI
// 窗口在运行——窗口开着就由它的 0.15s 文件轮询发现并自动发送；窗口关着
// 则重启它，启动加载时看到尾部未回复的 user 记录同样自动补发。
// 不需要任何窗口间推送管道（原 AiPushServer 已删除）。
std::wstring MainWindow::aiChatLogPath() const {
    return m_aiChatLogPath.empty() ? ai_chat_log::defaultLogPath() : m_aiChatLogPath;
}

bool MainWindow::sendToAiChat(const std::string &text, std::string *errMsg) {
    return sendToAiChatWithOffset(text, errMsg, nullptr);
}

bool MainWindow::sendToAiChatWithOffset(const std::string &text,
                                        std::string *errMsg,
                                        long long *offsetOut) {
    if (offsetOut) *offsetOut = -1;
    if (text.empty()) {
        if (errMsg) *errMsg = "empty text";
        return false;
    }
    opLog("sendtoai: %zu bytes", text.size());
    SYSTEMTIME st;
    GetLocalTime(&st);
    char ts[40];
    snprintf(ts, sizeof(ts), "%04u-%02u-%02u %02u:%02u:%02u",
             st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    std::string block = ai_chat_log::serializeTurn("user", ts, text);
    const std::wstring logPath = aiChatLogPath();
    long long before = 0;
    if (!ai_chat_log::appendBlockChecked(logPath, block, &before, nullptr)) {
        if (errMsg) *errMsg = "cannot append chat log (lock, disk full or short write)";
        opLog("sendtoai: log append FAILED");
        return false;
    }
    if (offsetOut) *offsetOut = before;
    opLog("sendtoai: appended to chat log at %lld", before);

    // m025: the AI window is in-process; opening it lets its log poller
    // pick the appended turn up immediately.
    showAIChat();
    return true;
}

void MainWindow::cbFind(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    if (self->m_findBar->visible()) {
        self->m_findBar->hide();
        self->layoutTabs();
    } else {
        self->showFindBar(false);
    }
    } catch (...) {
        opLog("MainWindow::cbFind: swallowed exception");
    }
}

void MainWindow::cbFindNext(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    if (!self->m_findBar->visible()) self->showFindBar(false);
    self->m_findBar->findNext();
    } catch (...) {
        opLog("MainWindow::cbFindNext: swallowed exception");
    }
}

void MainWindow::cbFindPrev(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    if (!self->m_findBar->visible()) self->showFindBar(false);
    self->m_findBar->findPrev();
    } catch (...) {
        opLog("MainWindow::cbFindPrev: swallowed exception");
    }
}

void MainWindow::cbReplace(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    if (self->m_findBar->visible()) {
        self->m_findBar->hide();
        self->layoutTabs();
    } else {
        self->showFindBar(true);
    }
    } catch (...) {
        opLog("MainWindow::cbReplace: swallowed exception");
    }
}


void MainWindow::cbZoomIn(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (self) self->setFontSize(self->fontSize() + 1);
    } catch (...) {
        opLog("MainWindow::cbZoomIn: swallowed exception");
    }
}

void MainWindow::cbZoomOut(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (self) self->setFontSize(self->fontSize() - 1);
    } catch (...) {
        opLog("MainWindow::cbZoomOut: swallowed exception");
    }
}

void MainWindow::cbZoomReset(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (self) self->setFontSize(self->m_baseFontSize);
    } catch (...) {
        opLog("MainWindow::cbZoomReset: swallowed exception");
    }
}

void MainWindow::cbToggleWrap(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    bool on = !self->m_cfg->getWrap();
    for (auto &t : self->m_tabsList) {
        t.editor->wrap_mode(on ? Fl_Text_Display::WRAP_AT_BOUNDS
                                : Fl_Text_Display::WRAP_NONE, 0);
    }
    self->m_cfg->setWrap(on);
    if (self->m_wrapItem) { if (on) self->m_wrapItem->set(); else self->m_wrapItem->clear(); }
    } catch (...) {
        opLog("MainWindow::cbToggleWrap: swallowed exception");
    }
}

void MainWindow::cbToggleLineNumbers(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    bool on = !self->m_cfg->getLineNumbers();
    if (!on) {
        for (auto &t : self->m_tabsList) {
            t.editor->linenumber_width(0);
            t.editor->redraw();
        }
    }
    self->m_cfg->setLineNumbers(on);
    if (self->m_lineNumbersItem) { if (on) self->m_lineNumbersItem->set(); else self->m_lineNumbersItem->clear(); }
    if (on) self->updateLinenumberWidth();
    } catch (...) {
        opLog("MainWindow::cbToggleLineNumbers: swallowed exception");
    }
}

void MainWindow::refreshAll() {
    // 1. Re-read settings.ini for any external changes (e.g. another
    //    Pecia process changed theme/language, or the user hand-edited it).
    m_cfg->reloadFromDisk();
    // The dialog-OK combo is cached process-wide in ShortcutCore; a changed
    // shortcut would otherwise only take effect after a restart.
    shortcutCore_resetDialogOkCache();

    // 2. Re-scan script/ folder and rebuild the script toolbar buttons.
    rebuildScriptBar();

    // 3. Reload the current language file.
    char lang[32] = "en";
    m_cfg->getLang(lang, sizeof(lang));
    I18n::load(lang);
    applyLanguageToMenu();
    refreshThemeMenuLabels();
    if (m_sidePanel) m_sidePanel->refreshLanguage();
    updateTitle();
    updateStatusBar();
    if (m_findBar) m_findBar->refreshLabels();

    // 4. Reload the color theme and apply to all UI.
    m_theme.load(*m_cfg);
    applyThemeColors();

    // 5. Re-apply shortcuts (may have changed on disk).
    applyShortcuts();

    // 6. Update menu radio states (theme/language toggles).
    if (m_statusbarItem) {
        if (m_showStatusbar) m_statusbarItem->set();
        else m_statusbarItem->clear();
    }

    redraw();
}

namespace {

struct DeferredRefreshAll {
    MainWindow *window;
    std::shared_ptr<std::atomic<bool>> alive;
};

void runDeferredRefreshAll(void *data) {
    auto *task = static_cast<DeferredRefreshAll *>(data);
    if (!task) return;
    // Red line 6: Fl::awake / timer callback - never let an exception escape.
    try {
        if (!task->alive || !task->alive->load() || !task->window) {
            delete task;
            return;
        }
        // Like s_configSyncDeferred: Settings > Refresh is armed from a
        // pulldown callback whose modal Fl::wait loop still holds pointers
        // into the menu arrays that refreshAll() replaces.
        if (Fl::grab() || Fl::modal()) {
            Fl::remove_timeout(runDeferredRefreshAll, task);
            Fl::add_timeout(0.05, runDeferredRefreshAll, task);
            return;
        }
        task->window->refreshAll();
    } catch (...) {
        opLog("runDeferredRefreshAll: swallowed exception");
    }
    delete task;
}

} // namespace

void MainWindow::cbRefreshAll(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !self->m_alive->load()) return;
    // Menu text pointers belong to m_menuTexts; replace them after the
    // pulldown callback that requested the refresh has returned.
    auto *task = new DeferredRefreshAll{self, self->m_alive};
    Fl::awake(runDeferredRefreshAll, task);
    } catch (...) {
        opLog("MainWindow::cbRefreshAll: swallowed exception");
    }
}

// Open the exe-adjacent script/ folder in Explorer so the user can add,
// edit, or delete their Lua scripts directly. Creates the folder on first
// use so the entry point always works.
void MainWindow::cbOpenScriptFolder(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;

    ScriptCatalog cat = scriptManagerScan();
    std::string dir = cat.rootPath;
    if (dir.empty()) {
        // No script/ folder yet: create it next to the exe.
        // 宽字符路径：中文安装目录下 GetModuleFileNameA 会得到乱码。
        wchar_t exePathW[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, exePathW, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            for (DWORD i = n; i > 0; --i) {
                if (exePathW[i - 1] == L'\\') { exePathW[i - 1] = 0; break; }
            }
            std::wstring dirW(exePathW);
            dirW += L"\\script";
            CreateDirectoryW(dirW.c_str(), nullptr);
            int u8n = WideCharToMultiByte(CP_UTF8, 0, dirW.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (u8n > 0) {
                dir.resize(u8n - 1);
                WideCharToMultiByte(CP_UTF8, 0, dirW.c_str(), -1, &dir[0], u8n, nullptr, nullptr);
            }
        }
    }
    if (!dir.empty()) {
        ShellExecuteW(nullptr, L"open", widen(dir).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
    } catch (...) {
        opLog("MainWindow::cbOpenScriptFolder: swallowed exception");
    }
}

void MainWindow::cbSettings(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;

    // Remember the old Multi Tab state so applySettings() can detect a
    // transition from on -> off and run the detach flow. If the detach
    // fails (user cancels a Save As prompt), we revert the config.
    bool oldMultiTab = self->m_cfg->getMultiTab();

    int dlgPad = self->m_cfg->getDialogPad();
    SettingsDialog dlg(480, 260 + 2 * dlgPad, I18n::get("settings.title"), &self->m_theme,
                       self->m_cfg->getUiFontSize(), dlgPad);
    dlg.loadFrom(*self->m_cfg);
    if (!dlg.runModal()) return;       // user cancelled

    bool changed = dlg.saveTo(*self->m_cfg);
    if (!changed) return;

    // Multi Tab off -> on, or on -> off: the tab layout has to be
    // rebuilt. Turning OFF with multiple tabs open detaches the extra
    // tabs into independent windows; if that fails we revert.
    bool newMultiTab = self->m_cfg->getMultiTab();
    if (!newMultiTab && oldMultiTab) {
        // Persist multi_tab=false BEFORE spawning the detached windows,
        // otherwise the new processes would read the still-true value
        // and their later saveSettings() could overwrite our false.
        self->m_cfg->setMultiTab(false);
        if (!self->detachExtraTabsToNewWindows()) {
            // Detach aborted: the user cancelled a Save As prompt, a save
            // failed, or spawning one of the detached windows failed (the
            // detach returns false in all of these cases). Revert multi_tab.
            self->m_cfg->setMultiTab(true);
            // Still apply the rest of the settings (tab width, etc.).
            self->applySettings(*self->m_cfg);
            return;
        }
    }

    self->applySettings(*self->m_cfg);
    } catch (...) {
        opLog("MainWindow::cbSettings: swallowed exception");
    }
}

// Style an Fl_File_Chooser to match the application's look.
// We customize:
//   - file list background (soft white) and text font/size
//   - icon size (slightly larger than default)
//   - OK button label is set by the caller (打开/保存)
// Fl_File_Chooser picks up the current Fl::scheme() automatically
// so its buttons/scrollbars already match the rest of the app.



void MainWindow::applySettings(Config &cfg) {
    // Font face is owned by the single source of truth `editor_font`
    // (View > Font / syncFromConfig); the legacy font_id key is dead and
    // no longer forced onto the editors here.
    // The UI bridge (core/editor dialogs) holds its own copy of the theme
    // pointer and UI font size: refresh it when Settings applies a new font
    // size so later error dialogs scale like the rest of the UI (old #16).
    installUiBridge(&m_theme, cfg.getUiFontSize());
    const int uiFontSize = cfg.getUiFontSize();
    if (uiFontSize != m_baseFontSize) {
        // The Settings dialog changed the BASE size: reset the zoom to
        // the new base and clear the persisted zoom, otherwise the stale
        // editor_zoom_size would override the newly chosen base on the
        // next startup.
        m_baseFontSize = uiFontSize;
        m_editorFontSize = uiFontSize;
        m_cfg->setEditorZoomSize(0);
        // Preview scale is synced after all editors receive the new size
        // below; syncing here would compute from the old editor textsize().
    }
    bool ln = cfg.getLineNumbers();
    bool wrap = cfg.getWrap();

    // Editors follow the live zoom size (m_editorFontSize), never the bare UI
    // base size: applying Options used to snap every zoomed tab back to
    // ui_font_size while m_editorFontSize kept its old value, so the next
    // newly-opened tab came up at a different size than the existing ones.
    const int editorFontSize = m_editorFontSize;
    for (auto &t : m_tabsList) {
        // Only reset editors whose size actually differs from the live value
        // (a freshly opened tab is already created at m_editorFontSize).
        if (t.editor->textsize() != editorFontSize) {
            t.editor->textsize(editorFontSize);
            t.editor->syncStyleFont();
        }
        if (t.editor->linenumber_size() != editorFontSize)
            t.editor->linenumber_size(editorFontSize);
        t.editor->linenumber_width(0);  // will be set by updateLinenumberWidth()
        t.editor->wrap_mode(wrap ? Fl_Text_Display::WRAP_AT_BOUNDS
                                  : Fl_Text_Display::WRAP_NONE, 0);
        t.editor->buffer()->tab_distance(cfg.getTabWidth());
        t.editor->setLongLineMarker(cfg.getLongLineMarker());
        t.doc->setTrimTrailing(cfg.getTrimTrailingWhitespace());
        t.doc->setSaveFormat(cfg.getTrimLeadingBlank(),
                             cfg.getTrimEndingBlank(),
                             cfg.getExpandTabsOnSave(),
                             cfg.getTabWidth());
        t.editor->redraw();
    }
    if (ln) updateLinenumberWidth();
    // All editor text sizes and the new base are now consistent; only here
    // may the preview ratio be derived from them. This also keeps the call
    // when the base did not change but Settings applied another font size.
    syncPreviewFontScale();

    // Apply theme.
    char scheme[32];
    cfg.getScheme(scheme, sizeof(scheme), "gtk+");
    applyScheme(scheme);

    // Sync the View menu toggle items with the persisted state.
    // Use cached pointers (saved in constructor) so this still works
    // after the menu has been translated to Chinese.
    if (m_wrapItem) {
        if (wrap) m_wrapItem->set(); else m_wrapItem->clear();
    }
    if (m_lineNumbersItem) {
        if (ln) m_lineNumbersItem->set(); else m_lineNumbersItem->clear();
    }

    // Re-apply window corner style (the user may have toggled Round
    // Rebuild the tab strip layout (the user may have toggled Multi Tab
    // in the Settings dialog; even when unchanged, this is cheap and
    // makes sure the editor area matches the current status bar /
    // single/multi-tab mode).
    layoutTabs();
    syncTitleBar();

    // Refresh auto-save timer (interval may have changed).
    scheduleAutoSave();

    redraw();
}

void MainWindow::cbAbout(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    showAboutDialog(self ? &self->m_theme : nullptr,
                    self ? self->m_cfg->getUiFontSize() : 14);
    } catch (...) {
        opLog("MainWindow::cbAbout: swallowed exception");
    }
}

// Help > Check for Updates - opens the update page (see ui/UpdateDialog.h).
// Everything network-related (check, download, hand-off to the
// updater script) lives behind that window, so this callback stays a one-liner
// and the old "verdict dialog + second progress window" pair is gone.
// Help > User Guide: open the offline HTML handbook shipped next to the exe.
// The handbook ships per language (docs/使用说明.zh-CN.html, docs/使用说明.en.html,
// r042 item 5): the current UI language picks the file - Chinese UIs read the
// zh-CN edition, everything else falls back to the English one, and a missing
// localized file falls back to English too (never to "file not found" when an
// English copy is present). Missing file reports itself instead of the menu
// click dying silently.
static bool guideFileExists(const std::string &utf8Path)
{
    int wn = MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, nullptr, 0);
    if (wn <= 0) return false;
    std::wstring wpath(wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8Path.c_str(), -1, &wpath[0], wn);
    return GetFileAttributesW(wpath.c_str()) != INVALID_FILE_ATTRIBUTES;
}

static bool shellOpenFile(const std::wstring &wpath)
{
    HINSTANCE r = ShellExecuteW(nullptr, L"open", wpath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    if ((INT_PTR)r > 32) return true;
    if (UiBridge *bridge = uiBridge())
        bridge->message("Pecia",
                        "no program is associated with .html files on this system", "OK");
    return false;
}

void MainWindow::cbUserGuide(Fl_Widget * /*w*/, void * /*data*/)
{
    try {
    const std::string dir = pathutil::exeDir();
    // zh-CN and zh-TW both read the simplified-Chinese edition; every other
    // language gets English.
    std::string code = I18n::currentCode();
    std::string preferred =
        (code.rfind("zh", 0) == 0) ? "\\docs\\\u4f7f\u7528\u8bf4\u660e.zh-CN.html"
                                   : "\\docs\\\u4f7f\u7528\u8bf4\u660e.en.html";
    std::string english = "\\docs\\\u4f7f\u7528\u8bf4\u660e.en.html";
    std::string target = guideFileExists(dir + preferred) ? dir + preferred
                        : guideFileExists(dir + english)  ? dir + english
                                                          : std::string();
    if (target.empty()) {
        if (UiBridge *bridge = uiBridge())
            bridge->message("Pecia",
                            "docs/使用说明.html not found; the release package should contain the docs folder.", "OK");
        return;
    }
    int wn = MultiByteToWideChar(CP_UTF8, 0, target.c_str(), -1, nullptr, 0);
    std::wstring wpath(wn, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, target.c_str(), -1, &wpath[0], wn);
    shellOpenFile(wpath);
    } catch (...) {
        opLog("MainWindow::cbUserGuide: swallowed exception");
    }
}

void MainWindow::cbCheckUpdates(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;
    UpdateDialog dlg(&self->m_theme, self->m_cfg->getUiFontSize(), self->m_cfg,
                     [self]() { return self->confirmUnsavedBeforeUpdate(); });
    dlg.run();
    } catch (...) {
        opLog("MainWindow::cbCheckUpdates: swallowed exception");
    }
}

void MainWindow::applyShortcutChanges() {
    applyShortcuts();
    shortcutCore_resetDialogOkCache();
    rebuildScriptBar();
}

// Settings > Shortcuts - opens the shortcut customization dialog.
// On OK the dialog has already written every row to Config; here we
// rebuild the menu labels and the dispatch registry so the change
// takes effect immediately (other Pecia processes pick it up via their
// settings.ini watchers).
void MainWindow::cbShortcuts(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;

    ShortcutDialog dlg(520, 560, I18n::get("shortcut.dialog.title"),
                       self->m_cfg, &self->m_theme,
                       self->m_cfg->getUiFontSize());
    dlg.setRows(self->buildShortcutRows());
    if (!dlg.runModal()) return;   // cancelled
    self->applyShortcutChanges();
    } catch (...) {
        opLog("MainWindow::cbShortcuts: swallowed exception");
    }
}

// AI 对话窗（同进程）——通过 Tools 菜单触发（cbAIChat）。

void MainWindow::cbModify(int pos, int nInserted, int nDeleted,
                          int nRestyled, const char *deletedText,
                          void *cbArg) {
    MainWindow *self = static_cast<MainWindow *>(cbArg);
    if (!self) return;
    // Red line 6: FLTK modify callback - never let an exception escape.
    try {
    // 在 Shift+Tab 循环期间跳过所有回调——循环结束后会统一刷新
    Tab *t = self->activeTab();
    if (t && t->editor->isShiftTab()) return;

    if (nInserted || nDeleted) {
        // 先手动执行 Document 的 dirty 判定：FLTK 的 modify 回调按
        // “后注册先执行”，cbModify 先于 Document::modifyCallback 运行，
        // 第一个字符时 dirty 还是 0——updateTitle 会错过未保存标记。
        // （Document 的回调随后仍会执行一次，setDirty 幂等，无副作用）
        Tab *dt = self->activeTab();
        if (dt && dt->doc) {
            Document::modifyCallback(pos, nInserted, nDeleted, nRestyled,
                                     deletedText, dt->doc);
        }
        // FLTK 1.4.5 的 count_lines()/line_start()/next_char() 在位置参数
        // 超过 buffer 长度时死循环(next_char 越界返回原位置,调用循环
        // 永不前进)。undo/redo 时本回调在 Fl_Text_Display 更新光标位置
        // 之前被触发,insert_position() 可能陈旧于新长度——先把光标
        // clamp 到 [0, length],保护所有后续位置计算(状态栏/行高亮/绘制)。
        Tab *at = self->activeTab();
        if (at && at->editor && at->editor->buffer()) {
            int blen = at->editor->buffer()->length();
            int bpos = at->editor->insert_position();
            if (bpos > blen) {
                at->editor->insert_position(blen);
                at->editor->show_insert_position();
            }
        }
        // Update the active tab label and window title
        int i = self->activeTabIndex();
        if (i >= 0) self->updateTabLabel(i);
        self->updateTitle();
        self->updateStatusBar();
        // Reset the blink phase so the cursor is immediately visible
        // after the user types something - matches the behavior of
        // virtually every other editor.
        self->m_cursorVisible = true;
        Tab *t2 = self->activeTab();
        if (t2) {
            if (!t2->doc->filePath()[0] && t2->doc->isDirty())
                self->scheduleDraftSave();
            t2->editor->show_cursor(1);
            t2->editor->damage(FL_DAMAGE_CHILD);
            // Markdown 预览：内容变化由固定间隔循环定时器检测（此处无需干预）
            // Sync line highlight style buffer with text buffer changes
            if (self->m_cfg->getHighlightCurrentLine()) {
                t2->editor->syncLineHighlightBuffer(pos, nInserted, nDeleted);
            } else {
                t2->editor->refreshUrlHighlight(pos, nInserted, nDeleted);
            }
        }
        // Defer line number width update so it doesn't run on every
        // keystroke - the width only needs to change when the number of
        // digits in the line count changes (e.g. 9→10, 99→100, etc.)
        // Use a named callback (with dedupe) so the destructor can cancel
        // it - an anonymous lambda armed with add_timeout could otherwise
        // fire on a destroyed MainWindow (use-after-free).
        Fl::remove_timeout(s_updateLinenumberWidthCb, self);
        Fl::add_timeout(0.0, s_updateLinenumberWidthCb, self);
    }
    } catch (...) {
        opLog("cbModify: swallowed exception");
    }
}

// Window close (X button) callback - distinct from cbClose (Ctrl+W)
// which only closes the current tab.
//
// NOTE: do NOT loop closeCurrentTab() here - it would re-create a fresh
// tab when the list becomes empty (see closeCurrentTab), causing an
// infinite loop and unbounded memory growth. Instead, iterate over the
// tabs once to prompt for unsaved changes, then hide the window - the
// destructor cleans up the actual tab storage.
void MainWindow::cbWindowClose(Fl_Widget * /*w*/, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;

    // Persist geometry/menu state. A failed write (read-only directory, locked
    // file) is reported, but it must not trap the user: refusing to close left
    // the only way out as killing the process. Settings are lost either way, so
    // tell the user once and continue with the normal close flow.
    self->saveSettings();
    if (self->m_cfg && !self->m_cfg->lastSaveError().empty()) {
        self->reportConfigSaveFailure();
        ConfirmDialog(I18n::get("error.title"),
                      I18n::get("status.configsavefailed"),
                      I18n::get("dlg.ok"), nullptr, nullptr,
                      &self->m_theme, self->m_cfg->getUiFontSize()).run();
    }

    // Walk through all tabs. For each dirty one, switch to it so the
    // user sees what they're being asked about, then prompt.
    //
    // 草稿回收推迟到"确认退出"之后统一做：用户对某个标签选了"不保存"
    // 之后，如果后面的标签 Cancel 或保存失败中止了退出，窗口和这些文档
    // 都还在——先删草稿会破坏"脏未命名文档必有草稿"这条崩溃保护不变量。
    std::vector<int> retireAfterExit;
    for (int i = 0; i < (int)self->m_tabsList.size(); ++i) {
        Document *doc = self->m_tabsList[i].doc;
        if (!doc->isDirty()) {
            retireAfterExit.push_back(i);
            continue;
        }
        self->switchToTab(i);
        int r = ConfirmDialog(I18n::get("confirm.unsaved.title"),
            I18n::get("confirm.unsaved.msg"),
            I18n::get("dlg.save"), I18n::get("dlg.dontsave"), I18n::get("dlg.cancel"),
            &self->m_theme, self->m_cfg->getUiFontSize()).run();
        if (r == 2) return;                       // Cancel -> abort exit
        if (r == 0) {
            if (!self->doSave(i)) return;          // Save failed/cancelled
        } else if (r == 1) {
            retireAfterExit.push_back(i);
        }
        // r == 1 -> Don't Save, continue（按钮顺序：Save=0 / Don't Save=1 / Cancel=2）
    }
    bool draftRetireFailed = false;
    for (int i : retireAfterExit) {
        if (!self->retireDraft(self->m_tabsList[i])) {
            draftRetireFailed = true;
            break;
        }
    }
    if (draftRetireFailed) {
        // Some earlier tabs may already have had their draft ids cleared.
        // Mark every still-dirty unnamed tab for an immediate rewrite before
        // aborting exit, so no surviving document loses crash protection.
        for (Tab &tab : self->m_tabsList) {
            if (tab.doc && tab.doc->isDirty() && !tab.doc->filePath()[0]) {
                tab.draftId.clear();
                tab.draftContentRev = 0;
                tab.draftSavePending = true;
            }
        }
        self->saveUnnamedDrafts();
        ConfirmDialog(I18n::get("error.title"),
                      I18n::get("status.draftfailed"),
                      I18n::get("dlg.ok"), nullptr, nullptr,
                      &self->m_theme, self->m_cfg->getUiFontSize()).run();
        return;
    }
    Fl::hide_all_windows();
    } catch (...) {
        opLog("MainWindow::cbWindowClose: swallowed exception");
    }
}

// Fl_Tabs callback - fires when the user clicks a tab to switch to it.
// Also handles middle-click to close the tab in multi-tab mode.
//
// Note: the per-tab close button (✕) is handled by cbTabPageClose(),
// which is set as the callback on each page widget with FL_WHEN_CLOSED.
void MainWindow::cbTabClose(Fl_Widget *w, void *data) {
    try {
    Fl_Tabs *tabs = (Fl_Tabs *)w;
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self || !tabs) return;

    // Middle-click on a tab closes it.
    if (Fl::event_button() == FL_MIDDLE_MOUSE) {
        self->closeCurrentTab();
        return;
    }

    // Normal tab switch: find the newly-selected tab and update UI state.
    Fl_Widget *cur = tabs->value();
    for (size_t i = 0; i < self->m_tabsList.size(); ++i) {
        if (self->m_tabsList[i].page == cur) {
            self->switchToTab((int)i);
            break;
        }
    }
    } catch (...) {
        opLog("MainWindow::cbTabClose: swallowed exception");
    }
}

// Callback for individual tab pages - fires when the built-in close
// button (FL_WHEN_CLOSED) is clicked.
void MainWindow::cbTabPageClose(Fl_Widget *w, void *data) {
    try {
    MainWindow *self = static_cast<MainWindow *>(data);
    if (!self) return;

    if (Fl::callback_reason() == FL_REASON_CLOSED) {
        // Find the tab index for this page, then defer to
        // closeCurrentTab() so the save-prompt and single-tab-closes-
        // window rules are applied consistently across all close paths
        // (Ctrl+W, middle-click, and the tab ✕ button).
        Fl_Widget *page = w;
        for (size_t i = 0; i < self->m_tabsList.size(); ++i) {
            if (self->m_tabsList[i].page == page) {
                self->switchToTab((int)i);
                self->closeCurrentTab();
                return;
            }
        }
    }
    } catch (...) {
        opLog("MainWindow::cbTabPageClose: swallowed exception");
    }
}
