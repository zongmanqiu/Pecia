// AIChatPane.cpp - AI conversation pane docked in the main window's right
// zone (m037). The logic is unchanged from the old AIChatPane; what is gone
// is the window shell: no title bar, no native chrome, no taskbar button.
#include "AIChat/AIChatPane.h"
#include "AiChatLog.h"

#include "core/AiApiClient.h"
#include "core/Config.h"
#include "core/I18n.h"
#include "core/Theme.h"
#include "core/OpLog.h"
#include "ui/ToolHost.h"
#include "ThemeWidgets.h"
#include "ui/Layout.h"

#include <FL/Fl.H>
#include <FL/fl_draw.H>
#include <FL/Fl_Text_Editor.H>
#include <FL/Fl_Text_Display.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Input.H>
#include <FL/x.H>

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <algorithm>
#include <cerrno>
#include <thread>
#include <windows.h>


namespace {

const int BTN_H = gBtnH;   // unified button height
const int BAR_H = gBarH;   // unified bar height: button row
const int BTN_GAP = 8;

// (r042d: the context depth is user-configurable via
// Config::kDefaultAiContextTurns / the AI settings page - see doSend.)

std::string logChangeHash(const std::string &bytes) {
    uint64_t h = 1469598103934665603ull;
    for (unsigned char c : bytes) {
        h ^= c;
        h *= 1099511628211ull;
    }
    char hex[17];
    snprintf(hex, sizeof(hex), "%016llx",
             static_cast<unsigned long long>(h));
    return hex;
}

const char *kSystemPrompt =    "你是 Pecia 的 AI 助手，帮助用户撰写、润色、翻译和整理各种文本。"
    "请直接运用你的文本能力完成任务（数据清洗、去重、整理、翻译、润色、格式化等），"
    "把处理结果作为普通文本回复。Pecia 的自动化（Lua 脚本、正则、宿主操作）由外部 "
    "AI 通过 MCP 接入完成，不属于本对话窗口的职责；除非用户主动要求，不要输出代码。"
    "文档为 UTF-8 编码。"
    "请记住对话上下文，如果用户提到之前的内容，据此修正。"
    "如果用户消息末尾带有『### target text ###』标记，其后内容就是用户在编辑器中选中的文本，"
    "请按用户要求直接处理这段文本（例如翻译、润色、去重等），把处理结果作为回复内容返回。";

} // namespace

std::atomic<AIChatPane *> AIChatPane::s_active = nullptr;

AIChatPane::AIChatPane(Config *appCfg, const Theme *theme, int w, int h,
                       const std::wstring &logPath)
    : Fl_Group(0, 0, w, h)
    , m_appCfg(appCfg)
    , m_theme(theme)
    , m_logPath(logPath.empty() ? ai_chat_log::defaultLogPath() : logPath) {
    begin();
    applyShortcuts();

    // Chat pane + input pane are edge-to-edge (x=0, full width) matching
    // the main Pecia window. Only the bottom button row is inset: the
    // attach checkbox BTN_GAP from the left edge, the Send button BTN_GAP
    // from the right edge, and the row BTN_GAP above the bottom edge.
    const int x = 0;
    const int cw = w;
    const ThemeColors &tc = m_theme->colors();

    int font = FL_COURIER;
    int fontSize = 13;
    if (m_appCfg) m_appCfg->getFont(font, fontSize);
    const int uiFontSize = m_appCfg ? m_appCfg->getUiFontSize() : 16;

    // Bottom-up layout (no overlaps), same shell as every other window:
    //   input    inputY..inputY+140   (flush to the bottom edge)
    //   buttons  btnY..btnY+BAR_H     (attach checkbox left, buttons right;
    //            flush against input and chat, exactly BAR_H tall like
    //            every other bar - no extra gaps above/below)
    //   chat     fills the rest
    const int inputY = h - 140;
    const int btnY = inputY - BAR_H;
    // Buttons are BTN_H tall, vertically centered in the BAR_H row.
    const int buttonY = btnY + (BAR_H - BTN_H) / 2;

    m_chatBuf = new Fl_Text_Buffer();
    m_chatDisp = new ThemedTextDisplay(x, 0, cw, btnY, tc);
    m_chatDisp->buffer(m_chatBuf);
    m_chatDisp->textsize(fontSize);
    m_chatDisp->wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);   // auto wrap like the main editor

    m_inputBuf = new Fl_Text_Buffer();
    bool hl = m_appCfg ? m_appCfg->getHighlightCurrentLine() : true;
    m_inputEdit = new ThemedTextEditor(x, inputY, cw, 140, tc, hl);
    m_inputEdit->buffer(m_inputBuf);
    m_inputEdit->textsize(fontSize);
    m_inputEdit->textfont(font);
    m_inputEdit->wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);

    Fl_Color chromeCol = tc.background2;
    Fl_Color btnFg = tc.text1;
    auto styleBtn = [&](Fl_Button *b) {
        b->color(chromeCol);
        b->selection_color(tc.highlight1);
        if (auto *hb = dynamic_cast<HoverButton *>(b))
            hb->setPressColor(tc.highlight2);
        b->labelcolor(btnFg);
        b->labelsize(uiFontSize);
    };
    // Right-aligned buttons: [Clear] [Send] - m040 dropped the API, To-Document
    // and attach-selection entries. fitButtonRow sizes each to its label.
    m_sendBtn = new HoverButton(0, buttonY, 0, BTN_H, I18n::get("chat.send"));
    m_sendBtn->callback(cbSend, this);
    styleBtn(m_sendBtn);
    m_clearBtn = new HoverButton(0, buttonY, 0, BTN_H, I18n::get("chat.clear"));
    m_clearBtn->callback(cbClear, this);
    styleBtn(m_clearBtn);
    // Left-to-right: [API][Clear][To Pecia][Enter] (Enter rightmost).
    fitButtonRow({m_clearBtn, m_sendBtn},
                 w, buttonY + BTN_H / 2, BTN_GAP, BTN_GAP);

    end();
    resizable(m_chatDisp);
    color(tc.background2);
    relayout();

    // Restore the persisted conversation (ai_chat.txt): rebuilds
    // m_history and replays the last turns into the chat pane, each with
    // its original date-time from the log.
    loadChatLog();

    // Start the cursor blink timer (same cadence as the main window).
    Fl::add_timeout(0.5, cursorBlinkCb, this);

    // Log-file poll timer: the log file is the single source of truth for
    // the conversation. The main window appends "Send to AI" selections as
    // user turns; this timer notices the file growing, reloads the display
    // and auto-sends a trailing unanswered user turn. No window-to-window
    // push pipe is involved (see pollChatLog()).
    Fl::add_timeout(0.15, logPollCb, this);
}

// Re-read I18n strings after the settings.ini watcher detects a language
// change. Updates button labels, the attach-selection checkbox (label +
// tooltip), and the title bar. Button widths are re-measured because
// translations have different lengths.
void AIChatPane::applyTheme() {
    if (!m_theme) return;
    const ThemeColors &tc = m_theme->colors();
    // The pane is chrome-themed (the button row sits on background2), unlike
    // a work-area widget; re-assert it on every theme/language switch.
    color(tc.background2);

    // Chat display + input editor + checkbox + buttons pick up the palette.
    if (m_chatDisp) {
        m_chatDisp->color(tc.background1);
        m_chatDisp->textcolor(tc.text1);
        m_chatDisp->selection_color(tc.highlight2);
    }
    if (m_inputEdit) {
        m_inputEdit->color(tc.background1);
        m_inputEdit->textcolor(tc.text1);
        m_inputEdit->selection_color(tc.highlight2);
        m_inputEdit->cursor_color(tc.text1);
        // 正文颜色由行高亮样式表决定,改色后必须重建样式表,
        // 否则输入区残留旧主题色(与主窗口编辑器同一套机制)。
        m_inputEdit->syncHighlightBuffer();
    }
    for (auto *b : { m_sendBtn, m_clearBtn }) {
        if (b) b->labelcolor(tc.text1);
    }
    redraw();
}

void AIChatPane::refreshLabels() {
    if (m_sendBtn)      m_sendBtn->copy_label(I18n::get("chat.send"));
    if (m_clearBtn)     m_clearBtn->copy_label(I18n::get("chat.clear"));
    if (m_sendTime) emitElapsed((long long)(time(nullptr) - m_sendTime));

    // Re-fit the auto-width button row after labels change (translations
    // differ in length). Buttons already carry their new labels above;
    // re-center on the row they already sit in.
    relayout();
}

// secs >= 0 hands the host the elapsed count for the tab label; -1 means idle.
void AIChatPane::emitElapsed(long long secs) {
    if (m_onElapsed) m_onElapsed(secs);
}

// The pane is a CHILD of the main window since m037, so every child
// coordinate is absolute: a layout written against 0..w (the old top-level
// window's client area) paints the chat over the editor while the pane
// itself sits in the right zone. resize() therefore re-runs the whole
// internal layout from the pane's own x()/y().
void AIChatPane::resize(int X, int Y, int W, int H) {
    Fl_Group::resize(X, Y, W, H);
    relayout();
}

// One source for the internal geometry: chat on top, button row, input at
// the bottom edge. Called by the constructor, by resize() and after a
// language change (button widths are label-driven).
void AIChatPane::relayout() {
    if (!m_chatDisp) return;
    const int X = x(), Y = y(), W = w(), H = h();
    const int inputH = 140;
    const int barY = Y + H - inputH - BAR_H;
    const int buttonY = barY + (BAR_H - BTN_H) / 2;
    m_chatDisp->resize(X, Y, W, barY - Y);
    if (m_inputEdit) m_inputEdit->resize(X, Y + H - inputH, W, inputH);
    if (m_sendBtn) {
        fitButtonRow({m_clearBtn, m_sendBtn},
                     X + W, buttonY + BTN_H / 2, BTN_GAP, BTN_GAP);
    }
    redraw();
}

AIChatPane::~AIChatPane() {
    Fl::remove_timeout(cursorBlinkCb, this);
    Fl::remove_timeout(logPollCb, this);    // cancel the log poll (dangling this otherwise)
    Fl::remove_timeout(s_timerCb, this);    // cancel the elapsed-time timer (dangling this otherwise)
    if (m_cancelRequested) m_cancelRequested->store(true);
    m_requestClaim.reset();
    if (s_active.load() == this) s_active.store(nullptr);
    // FLTK removes buffer callbacks but does not own external text buffers.
    // Detach while the widgets are still alive; Fl_Group subsequently deletes
    // its children, whose now-null buffer pointers are safe. The editor's
    // private style buffer is released by ThemedTextEditor's destructor.
    if (m_inputEdit) m_inputEdit->buffer(nullptr);
    delete m_inputBuf;
    m_inputBuf = nullptr;
    if (m_chatDisp) m_chatDisp->buffer(nullptr);
    delete m_chatBuf;
    m_chatBuf = nullptr;
}

int AIChatPane::handle(int event) {
    // Configurable shortcuts first (window ops + chat actions): a
    // text field may otherwise consume the key before we see it.
    if (event == FL_KEYDOWN || event == FL_SHORTCUT) {
        if (dispatchShortcut()) return 1;
    }
    return Fl_Group::handle(event);
}

int AIChatPane::dispatchShortcut() {
    int key = Fl::event_key();
    int state = Fl::event_state();
    if (const std::string *id = m_shortcutRegistry.find(key, state)) {
        auto it = m_shortcutHandlers.find(*id);
        if (it != m_shortcutHandlers.end()) {
            it->second();
            return 1;
        }
    }
    return 0;
}

// r042b item 3: the button row gets a filled backdrop using the same color
// parameter the status bar uses (background2), replacing the two hairline
// rules from r042 - the user prefers a solid row over edge lines.
void AIChatPane::draw() {
    const ThemeColors &tc = m_theme->colors();
    const int inputH = 140;
    const int barY = y() + h() - inputH - BAR_H;
    // fill BEFORE the children draw, so the buttons sit on top of the row
    fl_rectf(x(), barY, w(), BAR_H, tc.background2);
    Fl_Group::draw();
}

// Measured, not guessed: HoverButton::fit() sized each button to its label in
// the current language, so this is the narrowest column that still shows both.
int AIChatPane::minRowWidth() const
{
    int need = BTN_GAP;
    for (Fl_Button *b : { m_clearBtn, m_sendBtn }) {
        if (!b || b->w() <= 0) continue;
        need += b->w() + BTN_GAP;
    }
    return need > 1 ? need : 1;
}

void AIChatPane::focusInput() {
    if (m_inputEdit && m_inputEdit->visible()) m_inputEdit->take_focus();
}

void AIChatPane::prefillInput(const std::string &text) {
    if (!m_inputBuf || text.empty()) return;
    // Append to any text the user already typed, on a new line, so repeated
    // "send to AI" quotes do not overwrite each other. Nothing is sent: the
    // user adds the instruction and presses Send themselves.
    const char *cur = m_inputBuf->text();
    std::string next = (cur && *cur) ? std::string(cur) + "\n" + text : text;
    m_inputBuf->text(next.c_str());
    free((void *)cur);
    focusInput();
}

std::string AIChatPane::currentInputText() const {
    if (!m_inputBuf) return std::string();
    const char *cur = m_inputBuf->text();
    std::string out = cur ? cur : "";
    free((void *)cur);
    return out;
}

// Re-read the shortcut.* config keys (shared settings.ini) and rebuild
// the local dispatch registry. Called at startup and whenever the
// settings.ini watcher fires (e.g. after the main window's Shortcuts
// dialog saved new combos).
void AIChatPane::applyShortcuts() {
    m_shortcutRegistry.clear();
    m_shortcutHandlers.clear();
    if (!m_appCfg) return;

    auto bind = [this](const char *id, int defKey, unsigned defMods,
                       std::function<void()> fn) {
        ShortcutCombo combo;
        char key[160];
        snprintf(key, sizeof(key), "shortcut.%s", id ? id : "");
        std::string text = m_appCfg->getShortcut(id);
        if (m_appCfg->hasKey(key)) {
            if (!text.empty()) shortcutParse(text, &combo);   // empty = explicit none
        } else {
            combo.key = defKey;
            combo.mods = defMods;
        }
        if (combo.empty()) return;
        m_shortcutRegistry.set(id, combo.key, combo.mods);
        m_shortcutHandlers[id] = std::move(fn);
    };

    // Tool buttons (Window > Button group): one config key, bound here.
    bind("win.button.run", FL_Enter, FL_CTRL, [this]() { doSend(); });
    bind("win.button.clear", 0, 0, [this]() { cbClear(nullptr, this); });
}

// Push-channel poll: connect to the main process's push pipe (retrying
// until it exists), then drain 4-byte-length-prefixed frames. A frame
// is sent as an AI message immediately (auto-send) and the main window's
// selection is cleared so a later reply insertion replaces nothing.
void AIChatPane::logPollCb(void *data) {
    try {
        auto *self = static_cast<AIChatPane *>(data);
        if (self) self->pollChatLog();
    } catch (...) {
        opLog("AIChatPane::logPollCb: unknown exception");
    }
    Fl::add_timeout(0.15, logPollCb, data);
}

void AIChatPane::cursorBlinkCb(void *data) {
    try {
        auto *self = static_cast<AIChatPane *>(data);
        if (!self) return;
        self->m_cursorVisible = !self->m_cursorVisible;
        // Only blink when the input editor has keyboard focus and the pane is
        // the zone's occupant (the old window's shown() flag has no meaning
        // for a docked child - visible() is the same question).
        if (self->m_inputEdit && Fl::focus() == self->m_inputEdit &&
            self->visible()) {
            self->m_inputEdit->show_cursor(self->m_cursorVisible ? 1 : 0);
            self->m_inputEdit->damage(FL_DAMAGE_CHILD);
        }
    } catch (...) {
        opLog("AIChatPane::cursorBlinkCb: unknown exception");
    }
    Fl::add_timeout(0.5, cursorBlinkCb, data);
}

void AIChatPane::setStatus(const char *text) {
    // Status messages are shown in the chat pane instead of a dedicated
    // status line (which the user asked to remove). They are NOT added to
    // the conversation history so they never reach the AI as context.
    if (!m_chatBuf || !text || !*text) return;
    std::string block = std::string("── ") + I18n::get("chat.ai") + " ──\n" +
                        text + "\n\n";
    int pos = m_chatBuf->length();
    m_chatBuf->insert(pos, block.c_str(), (int)block.size());
    m_chatDisp->insert_position(m_chatBuf->length());
    m_chatDisp->show_insert_position();
}

void AIChatPane::appendTurn(const char *roleLabel, const std::string &text,
                              const std::string &ts) {
    if (!m_chatBuf) return;
    // One-line header: "── hh:mm:ss role ──" (time + role merged,
    // double-dash kept as the visual message boundary). Restored history
    // entries carry their original date-time from the log file instead.
    char tsbuf[48];
    if (!ts.empty()) {
        snprintf(tsbuf, sizeof(tsbuf), "%s", ts.c_str());
    } else {
        SYSTEMTIME st;
        GetLocalTime(&st);
        snprintf(tsbuf, sizeof(tsbuf), "%02d:%02d:%02d",
                 st.wHour, st.wMinute, st.wSecond);
    }
    std::string block = std::string("── ") + tsbuf + " " + roleLabel +
                        " ──\n" + text + "\n\n";
    int pos = m_chatBuf->length();
    m_chatBuf->insert(pos, block.c_str(), (int)block.size());
    m_chatDisp->insert_position(m_chatBuf->length());
    m_chatDisp->show_insert_position();
}

// ---------------------------------------------------------------------------
// Buttons
// ---------------------------------------------------------------------------

void AIChatPane::cbSend(Fl_Widget *, void *data) {
    try {
        static_cast<AIChatPane *>(data)->doSend();
    } catch (...) {
        opLog("AIChatPane::cbSend: unknown exception");
    }
}
void AIChatPane::cbClear(Fl_Widget *, void *data) {
    AIChatPane *self = static_cast<AIChatPane *>(data);
    if (!self) return;
    try {

    // Truncate the persistent log FIRST. If opening/writing/closing fails,
    // retain both the file and the visible history; otherwise the next poll
    // would resurrect it and may auto-send an unanswered user turn.
    ai_chat_log::LogLock lock(self->chatLogPath());
    if (!lock.owned()) {
        self->setStatus(I18n::getOr("ai.clearfailed",
            "Could not lock the AI chat log; history was not cleared."));
        return;
    }
    FILE *f = _wfopen(self->chatLogPath().c_str(), L"wb");
    if (!f) {
        self->setStatus(I18n::getOr("ai.clearfailed",
            "Could not clear the AI chat log; history was kept."));
        return;
    }
    const bool flushOk = fflush(f) == 0;
    const bool closeOk = fclose(f) == 0;
    if (!flushOk || !closeOk) {
        self->setStatus(I18n::getOr("ai.clearfailed",
            "Could not finish clearing the AI chat log; reload before sending."));
        // We cannot safely claim the file is empty. Force a full reload from
        // disk, do not reset m_logSize to zero, and block requests built on
        // stale history until that reload succeeds.
        self->m_logSize = -1;
        self->m_historyReady = false;
        return;
    }

    // File is confirmed truncated. Only now invalidate a late reply and reset
    // the in-memory/polling state.
    if (self->m_busy) {
        if (self->m_cancelRequested) self->m_cancelRequested->store(true);
        self->finishRequestUi();
        ++self->m_requestGen;
    }
    self->m_requestClaim.reset();
    self->m_requestPrefixHash.clear();
    self->m_requestedUserOffset = -1;
    self->m_requestedUserIdentity.clear();
    self->m_nextClaimRetryTick = 0;
    self->m_requestInsertOffset = 0;
    self->m_logDirtyWhileBusy = false;
    self->m_history.clear();
    self->m_loadOmitted = 0;
    if (self->m_chatBuf) self->m_chatBuf->text("");
    self->m_logSize = 0;
    } catch (...) {
        opLog("AIChatPane::cbClear: unknown exception");
        self->m_logSize = -1; // do not claim a cleared state after an exception
        self->m_historyReady = false;
    }
}
// ---------------------------------------------------------------------------
// Send / receive
// ---------------------------------------------------------------------------

void AIChatPane::doSend() {
    // 输入框路径：用户在窗口里手动发送。校验输入 → 把 user 记录追加进
    // 日志文件（+内存缓存+对话窗格）→ startRequest() 完成实际请求。
    // key/endpoint 的校验在 startRequest() 里做（两条路径共用）。
    if (m_busy) return;
    if (!m_historyReady) {
        loadChatLog(false);
        if (!m_historyReady) {
            setStatus(I18n::getOr("ai.logreadfailed",
                "The AI chat log could not be read; message was not sent."));
            return;
        }
    }
    const char *prompt = m_inputBuf->text();
    if (!prompt || !*prompt) { free((void *)prompt); setStatus(I18n::get("ai.noprompt")); return; }

    std::string message = prompt;
    free((void *)prompt);

    // m040: the "attach selection" checkbox is gone. Selection -> AI stays
    // available where it is unambiguous: the editor's context menu
    // "Send to AI" appends the selection as its own user message.

    // Persist first. A short write/close failure must not enter the in-memory
    // history/size accounting or start a request that cannot be recovered.
    long long userBlockOffset = -1;
    if (!appendChatFile("user", message, &userBlockOffset, &m_logSize)) {
        setStatus(I18n::getOr("ai.logwritefailed",
            "Could not save the message to the AI chat log; it was not sent."));
        return;
    }
    m_historyFileOffset = userBlockOffset;
    m_requestedUserOffset = -1;  // a genuinely new user turn may be sent
    m_requestedUserIdentity.clear();
    m_nextClaimRetryTick = 0;
    m_historyReady = true;
    m_history.push_back({"user", message});
    appendTurn(I18n::get("chat.you"), message);
    m_inputBuf->text("");

    startRequest();
}

// 以 m_history（= 日志文件缓存）为上下文发起一次请求。两条路径汇合点：
// 输入框手动发送（doSend 追加完 user 记录）、文件轮询发现主窗口追加的
// 推送记录、回复落盘后发现仍有未回复的 user 记录（排队）。
void AIChatPane::startRequest() {
    if (m_busy || !m_historyReady || m_history.empty()) return;
    // Only one live request per shared log. Another Pecia instance may own
    // the claim; its OS lock disappears if it crashes.
    // The previous request's claim stays held across result reconciliation
    // and an immediately queued next request.
    auto claim = m_requestClaim
        ? std::move(m_requestClaim)
        : std::make_unique<ai_chat_log::RequestClaim>(chatLogPath());
    if (!claim->owned()) {
        // Another instance owns the tail turn. Say so instead of silently
        // ignoring the click: retries continue every 1.5 s until it finishes.
        setStatus(I18n::getOr("ai.otherbusy",
            "Another Pecia window is answering this message; please wait."));
        // Keep the trailing user turn eligible and retry at a low frequency.
        // loadChatLog() itself does not need to rerun for an unchanged file.
        m_nextClaimRetryTick = GetTickCount64() + 1500;
        return;
    }
    // Claim was acquired. Non-claim early exits (for example a missing API
    // key) must not turn unchanged-file polling into a repeated retry loop.
    m_nextClaimRetryTick = 0;
    if (m_history.back().first != "user") {
        m_requestClaim.reset();
        return;
    }
    const std::string &userIdentity = m_history.back().second;
    if (ai_chat_log::sameUserTurnIdentity(
            m_requestedUserOffset, m_requestedUserIdentity,
            m_historyFileOffset, userIdentity)) {
        m_requestClaim.reset();
        return;
    }
    char keyBuf[512], modelBuf[256], endpointBuf[512];
    if (m_appCfg) {
        m_appCfg->getAiKey(keyBuf, sizeof(keyBuf), "");
        // The defaults belong to Config, not to this call site.
        m_appCfg->getAiModel(modelBuf, sizeof(modelBuf));
        m_appCfg->getAiEndpoint(endpointBuf, sizeof(endpointBuf));
    } else {
        keyBuf[0] = modelBuf[0] = endpointBuf[0] = 0;
    }
    const char *key = keyBuf;
    const char *model = modelBuf;
    const char *endpoint = endpointBuf;
    // Not configured is not the same failure as a network error: telling the
    // user to check the key when the URL is blank sends them to the wrong page.
    // An empty key is fine for a loopback endpoint (local server), matching
    // AiApiClient's own check; only a public endpoint needs one.
    if (!model || !*model || !endpoint || !*endpoint) {
        m_requestClaim.reset();
        setStatus(I18n::get("ai.notconfigured"));
        return;
    }
    const AiEndpointParts parsed = parseAiEndpoint(endpoint);
    if ((!key || !*key) && !(parsed.valid && aiIsLoopbackHost(parsed.host))) {
        m_requestClaim.reset();
        setStatus(I18n::get("ai.notconfigured"));
        return;
    }

    std::vector<AiChatMessage> msgs;
    std::string sysPrompt = kSystemPrompt;
    // Language hint: tell the model the user's UI language (display name
    // from the lang file's `name` key + the code suffix), so it replies
    // in the right language even when the message text is in another
    // language (e.g. pasted error messages). Falls back to the bare code
    // when the lang file has an empty/absent `name`.
    const char *langCode = I18n::currentCode();
    std::string langName = I18n::getOr("name", "");
    sysPrompt += "\n\n";
    if (!langName.empty()) {
        sysPrompt += "The user's interface language is ";
        sysPrompt += langName;
        sysPrompt += " (";
        sysPrompt += langCode;
        sysPrompt += ").";
    } else {
        sysPrompt += "The user's interface language code is ";
        sysPrompt += langCode;
        sysPrompt += ".";
    }
    sysPrompt +=
        " Always respond in that language, unless the user explicitly "
        "asks otherwise.\n";
    // Context depth is user-configurable (r042d): turns from the AI settings
    // page, converted to messages here. The getter re-clamps, so a
    // hand-edited settings.ini cannot poison the request builder; the appCfg
    // pointer is null in tests, which fall back to the historical default.
    size_t maxMessages = (size_t)Config::kDefaultAiContextTurns * 2;
    if (m_appCfg) {
        int turns = m_appCfg->getAiContextTurns();
        maxMessages = (size_t)turns * 2;
    }
    const size_t start = ai_chat_log::recentHistoryStart(m_history.size(), maxMessages);
    sysPrompt = ai_chat_log::withHistoryTruncationNotice(
        sysPrompt, m_loadOmitted + start);
    sysPrompt +=
        "\n\n##### 提示词结束，以下是与用户的对话 #####\n";
    msgs.push_back({"system", sysPrompt});
    for (size_t i = start; i < m_history.size(); ++i) {
        msgs.push_back({m_history[i].first.c_str(), m_history[i].second});
    }

    m_busy = true;
    m_logDirtyWhileBusy = false;
    m_requestedUserOffset = m_historyFileOffset;
    m_requestedUserIdentity = m_history.back().second;
    m_nextClaimRetryTick = 0;
    m_requestInsertOffset = m_historyFileOffset;
    m_requestExpectedSize = m_logSize;
    // Filled from the file below; if it cannot be read, no rewrite is safe.
    m_requestPrefixHash.clear();
    if (m_logSize == 0) m_requestPrefixHash = logChangeHash(std::string());
    if (m_logSize > 0 && m_logSize < (64LL << 20)) {
        FILE *pf = _wfopen(chatLogPath().c_str(), L"rb");
        if (pf) {
            std::string prefix(static_cast<size_t>(m_logSize), '\0');
            const size_t got = fread(&prefix[0], 1, prefix.size(), pf);
            fclose(pf);
            if (got == prefix.size()) {
                // FNV-1a is only a change detector, not a security hash.
                m_requestPrefixHash = logChangeHash(prefix);
            }
        }
    }
    m_requestClaim = std::move(claim);
    // Start the elapsed-time display in the title bar (Send button width
    // stays fixed). A queued request can be started from s_handleResult
    // while the previous request's repeating timeout is still registered;
    // remove it first or the elapsed callback runs twice per second.
    Fl::remove_timeout(s_timerCb, this);
    m_sendTime = time(nullptr);
    Fl::add_timeout(1.0, s_timerCb, this);
    // No status banner while waiting - the user sees the request is in
    // flight; a "Generating..." line would just pollute the chat pane.

    s_active.store(this);
    Result *r = new Result();
    r->owner = this;
    r->gen = ++m_requestGen;
    // Reset cancel flag for this new request. The flag is heap-allocated
    // and shared with the worker thread (shared_ptr), so it stays valid
    // even if this window is destroyed while the request is in flight.
    m_cancelRequested = std::make_shared<std::atomic<bool>>(false);
    std::thread([key = std::string(key), model = std::string(model),
                 endpoint = std::string(endpoint), msgs, r,
                 cancelFlag = m_cancelRequested]() {
        // Red line #6: an escaping exception in a thread entry is a
        // fastfail 0xC0000409 that bypasses CrashReport entirely (no dump)
        // and leaves m_busy stuck. Same shape as UpdateDialog's workers.
        try {
            AiChatResult res = aiChatCompletion(key, model, msgs, endpoint, 300000, cancelFlag.get());
            r->ok = res.ok;
            r->content = res.content;
            r->error = res.error;
        } catch (const std::exception &e) {
            r->ok = false;
            r->error = e.what();
        } catch (...) {
            r->ok = false;
            r->error = "internal error";
        }
        try {
            Fl::awake(s_handleResult, r);
        } catch (...) {
            delete r; // no UI callback will take ownership
            opLog("AIChatPane: Fl::awake(result) failed");
        }
    }).detach();
}

void AIChatPane::s_handleResult(void *data) {
    std::unique_ptr<Result> r(static_cast<Result *>(data));
    AIChatPane *self = r->owner;
    if (!self || self != s_active.load() || r->gen != self->m_requestGen)
        return;
    try {
        const bool wasBusy = self->m_busy;
        bool replyDurable = false;
        self->finishRequestUi(false);
        if (r->ok && wasBusy) {
            replyDurable = self->commitAssistantReply(r->content);
            if (!replyDurable) {
                self->setStatus(I18n::getOr("ai.logwritefailed",
                    "The reply could not be saved safely; reloading the chat log."));
            }
        } else if (!r->ok) {
            self->setStatus(r->error.empty() ? I18n::get("ai.error")
                                             : r->error.c_str());
        }
        // Keep the claim until the rebuilt view knows whether another queued
        // user turn exists; otherwise a second process could claim it in the
        // gap and send the same tail twice.
        if (self->m_logDirtyWhileBusy || r->ok) {
            self->m_logDirtyWhileBusy = false;
            const bool reloaded = self->loadChatLog(false);
            if (!reloaded) replyDurable = false;
        }
        // A later unanswered user turn may be sent only after this reply is
        // durable. Failure does not auto-retry to avoid an error loop.
        if (replyDurable && !self->m_history.empty() &&
            self->m_history.back().first == "user" &&
            !ai_chat_log::sameUserTurnIdentity(
                self->m_requestedUserOffset, self->m_requestedUserIdentity,
                self->m_historyFileOffset,
                self->m_history.back().second)) {
            self->startRequest(); // moves the existing claim into the new request
        }
        // Do not release the claim if startRequest() just installed a new
        // in-flight request; only the idle/finished path releases it.
        if (!self->m_busy) self->m_requestClaim.reset();
    } catch (...) {
        opLog("AIChatPane::s_handleResult: unknown exception");
        // The result was never reconciled, so the UI must still leave the busy
        // state: finishRequestUi stops the elapsed-time timer, which otherwise
        // repeats forever, and releases the cross-process claim.
        self->finishRequestUi(true);
    }
}

void AIChatPane::s_timerCb(void *data) {
    try {
        auto *self = static_cast<AIChatPane *>(data);
        if (!self || self->m_sendTime == 0) return;   // reply arrived, stop
        // Show the elapsed time in the title bar (not on the Send button, so
        // the button width stays constant for the whole request).
        self->emitElapsed((long long)(time(nullptr) - self->m_sendTime));
    } catch (...) {
        opLog("AIChatPane::s_timerCb: unknown exception");
    }
    Fl::repeat_timeout(1.0, s_timerCb, data);
}

// ---------------------------------------------------------------------------
// 历史落盘（照 Lua 控制台 script.last.txt 的模式）：
//   · 文件 = exe 同级 ai_chat.txt（宽字符路径，兼容中文安装目录）
//   · 追加式日志：每条消息发送/收到时立即落盘，"清除"才清空——不点清除
//     就不消失。不需要"窗口关闭时保存"：没有未落盘的窗口期。
//   · 格式与容错解析见 AIChat/AiChatLog.h（有独立门禁 test_ai_chat_log）。
// ---------------------------------------------------------------------------
bool AIChatPane::appendChatFile(const char *role, const std::string &text,
                                long long *beforeSize, long long *newSize) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char ts[40];
    snprintf(ts, sizeof(ts), "%04u-%02u-%02u %02u:%02u:%02u",
             st.wYear, st.wMonth, st.wDay,
             st.wHour, st.wMinute, st.wSecond);
    std::string block = ai_chat_log::serializeTurn(role, ts, text);
    long long before = 0, after = 0;
    if (!ai_chat_log::appendBlockChecked(chatLogPath(), block, &before, &after)) {
        opLog("AIChatPane: log append/flush/close failed");
        // The file may contain a half-written turn: force a full reload from
        // disk and block requests built on stale history (same as cbClear).
        m_logSize = -1;
        m_historyReady = false;
        return false;
    }
    if (beforeSize) *beforeSize = before;
    if (newSize) *newSize = after;
    return true;
}

void AIChatPane::rebuildChatView(
        const std::vector<ai_chat_log::Entry> &entries) {
    m_history.clear();
    m_historyReady = true;
    if (m_chatBuf) m_chatBuf->text("");
    const size_t total = entries.size();
    // The displayed/replayed history must use the SAME depth as the request
    // builder (startRequest), otherwise a 100-turn setting asks for 200
    // messages while the pane only kept 100: the extra context was invisible
    // and the truncation notice counted a different omitted set. Derive the
    // cap from config with a null-appCfg fallback (tests construct no Config).
    size_t maxMessages = (size_t)Config::kDefaultAiContextTurns * 2;
    if (m_appCfg)
        maxMessages = (size_t)m_appCfg->getAiContextTurns() * 2;
    const size_t skip = ai_chat_log::recentHistoryStart(total, maxMessages);
    m_loadOmitted = skip;
    m_historyFileOffset = skip < total
        ? static_cast<long long>(entries[skip].fileOffset) : 0;
    for (size_t i = skip; i < total; ++i) {
        const ai_chat_log::Entry &e = entries[i];
        m_history.push_back({e.role, e.content});
        m_historyFileOffset = static_cast<long long>(e.fileOffset);
        appendTurn(e.role == "user" ? I18n::get("chat.you") : I18n::get("chat.ai"),
                   e.content, e.time);
    }
}

bool AIChatPane::loadChatLog(bool allowAutoSend) {
    // Lock out another instance's append while reading a consistent prefix.
    ai_chat_log::LogLock lock(chatLogPath());
    if (!lock.owned()) {
        m_historyReady = false;
        return false;
    }
    FILE *f = _wfopen(chatLogPath().c_str(), L"rb");
    if (!f) {
        if (errno == ENOENT) {
            // No log yet is a confirmed empty history, not a read failure.
            m_logSize = 0;
            m_historyFileOffset = 0;
            std::vector<ai_chat_log::Entry> empty;
            rebuildChatView(empty);
            return true;
        }
        m_logSize = -1;
        m_historyReady = false;
        return false;
    }
    if (_fseeki64(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    const __int64 fileSize = _ftelli64(f);
    if (fileSize < 0 || _fseeki64(f, 0, SEEK_SET) != 0) {
        fclose(f); return false;
    }
    if (fileSize == 0) {
        fclose(f);
        m_logSize = 0;
        m_historyFileOffset = 0;
        std::vector<ai_chat_log::Entry> empty;
        rebuildChatView(empty);
        return true;
    }
    if (fileSize >= (64LL << 20)) {
        fclose(f);
        m_logSize = fileSize;
        m_historyReady = false;
        return false;
    }
    std::string buf(static_cast<size_t>(fileSize), '\0');
    const size_t got = fread(&buf[0], 1, buf.size(), f);
    const bool readOk = got == buf.size() && ferror(f) == 0;
    const bool closeOk = fclose(f) == 0;
    if (!readOk || !closeOk) {
        m_logSize = -1;
        m_historyReady = false;
        return false;
    }

    std::vector<ai_chat_log::Entry> entries = ai_chat_log::parseChatLog(buf);
    rebuildChatView(entries);
    m_logSize = fileSize;

    // Startup and external-append recovery auto-send only when no request is
    // active. startRequest() also takes the cross-process claim.
    if (allowAutoSend && !m_busy && !m_history.empty() &&
        m_history.back().first == "user" &&
        !ai_chat_log::sameUserTurnIdentity(
            m_requestedUserOffset, m_requestedUserIdentity,
            m_historyFileOffset, m_history.back().second) &&
        GetTickCount64() >= m_nextClaimRetryTick)
        startRequest();
    return true;
}

void AIChatPane::pollChatLog() {
    if (m_busy) {
        // Do not clear/rebuild the history used by the in-flight request.
        // Remember that the file changed and reconcile after the result.
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (GetFileAttributesExW(chatLogPath().c_str(),
                                 GetFileExInfoStandard, &fa)) {
            const long long size = ((long long)fa.nFileSizeHigh << 32) |
                                   fa.nFileSizeLow;
            if (size != m_requestExpectedSize) m_logDirtyWhileBusy = true;
        }
        return;
    }
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(chatLogPath().c_str(),
                              GetFileExInfoStandard, &fa))
        return;
    const long long size = ((long long)fa.nFileSizeHigh << 32) |
                           fa.nFileSizeLow;
    if (m_historyReady && m_logSize >= 0 && size == m_logSize) {
        // A previous attempt may have lost the cross-process claim without
        // any file-size change. Retry that same unsent turn at a low rate.
        if (!m_history.empty() && m_history.back().first == "user" &&
            !ai_chat_log::sameUserTurnIdentity(
                m_requestedUserOffset, m_requestedUserIdentity,
                m_historyFileOffset, m_history.back().second) &&
            m_nextClaimRetryTick != 0 &&
            GetTickCount64() >= m_nextClaimRetryTick)
            startRequest();
        return;
    }
    loadChatLog();
}

void AIChatPane::finishRequestUi(bool releaseClaim) {
    Fl::remove_timeout(s_timerCb, this);
    m_sendTime = 0;
    m_busy = false;
    emitElapsed(-1);
    if (releaseClaim) m_requestClaim.reset();
}

bool AIChatPane::commitAssistantReply(const std::string &content) {
    // Serialize with external appenders. If the file changed underneath this
    // request beyond ordinary appends, do not rewrite it; append the reply and
    // force a full reload, preserving every byte already on disk.
    ai_chat_log::LogLock lock(chatLogPath());
    if (!lock.owned()) return false;

    std::string block = ai_chat_log::serializeTurn(
        "assistant", nullptr, content);
    if (block.empty()) return false;

    FILE *rf = _wfopen(chatLogPath().c_str(), L"rb");
    std::string requestBytes, suffix;
    long long currentSize = 0;
    bool canInsert = false;
    if (rf) {
        if (_fseeki64(rf, 0, SEEK_END) == 0) {
            __int64 sz = _ftelli64(rf);
            if (sz >= 0) {
                currentSize = static_cast<long long>(sz);
                if (currentSize >= m_requestExpectedSize &&
                    m_requestInsertOffset >= 0 &&
                    m_requestInsertOffset <= m_requestExpectedSize &&
                    m_requestExpectedSize < (64LL << 20)) {
                    if (_fseeki64(rf, 0, SEEK_SET) == 0) {
                        std::string original(static_cast<size_t>(m_requestExpectedSize), '\0');
                        const size_t originalGot = original.empty() ? 0
                            : fread(&original[0], 1, original.size(), rf);
                        bool ok = originalGot == original.size() && ferror(rf) == 0;
                        if (ok) ok = logChangeHash(original) == m_requestPrefixHash;
                        if (ok) {
                            requestBytes = original.substr(
                                static_cast<size_t>(m_requestInsertOffset));
                            suffix.resize(static_cast<size_t>(
                                currentSize - m_requestExpectedSize));
                            if (!suffix.empty())
                                ok = fread(&suffix[0], 1, suffix.size(), rf) == suffix.size();
                            canInsert = ok && ferror(rf) == 0;
                        }
                    }
                }
            }
        }
        fclose(rf);
    }

    if (canInsert) {
        // Keep the exact original prefix (including earlier turns) and put
        // this reply immediately after the request's user block, before any
        // turns appended while the network request was in flight.
        std::string rebuilt;
        rebuilt.reserve(static_cast<size_t>(m_requestInsertOffset) +
                        requestBytes.size() + block.size() + suffix.size());
        {
            FILE *pf = _wfopen(chatLogPath().c_str(), L"rb");
            if (!pf) { canInsert = false; }
            else {
                rebuilt.resize(static_cast<size_t>(m_requestInsertOffset));
                const size_t got = rebuilt.empty() ? 0
                    : fread(&rebuilt[0], 1, rebuilt.size(), pf);
                fclose(pf);
                if (got != rebuilt.size()) { canInsert = false; rebuilt.clear(); }
            }
        }
        if (canInsert) rebuilt += requestBytes;
        if (canInsert) rebuilt += block;
        if (canInsert) rebuilt += suffix;

        if (canInsert) {
            // Write a complete replacement first so a failed rewrite never
            // truncates the only history. All log handles are short-lived;
            // if an uncooperative instance prevents replacement, report
            // failure and preserve the original path.
            const std::wstring tmp = chatLogPath() + L".reply." +
                std::to_wstring(GetCurrentProcessId()) + L"." +
                std::to_wstring(GetCurrentThreadId()) + L".tmp";
            bool ok = false;
            FILE *wf = _wfopen(tmp.c_str(), L"wb");
            if (wf) {
                const size_t n = fwrite(rebuilt.data(), 1, rebuilt.size(), wf);
                ok = n == rebuilt.size() && ferror(wf) == 0;
                if (fflush(wf) != 0) ok = false;
                if (fclose(wf) != 0) ok = false;
            }
            if (ok && !MoveFileExW(tmp.c_str(), chatLogPath().c_str(),
                                   MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                ok = false;
            if (!ok) DeleteFileW(tmp.c_str());
            if (ok) {
                m_logSize = static_cast<long long>(rebuilt.size());
                return true;
            }
            m_logSize = -1;
            canInsert = false; // fall through without touching the original
        }
    }

    // The prefix changed or its identity could not be proved. Do NOT append
    // the late reply to a possibly cleared/different conversation: that could
    // resurrect history or pair it with the wrong user turn. The network reply
    // remains only in this result and the UI reports that persistence failed.
    opLog("AIChatPane: reply not committed; log prefix changed or unsafe");
    m_logSize = -1;
    return false;
}
