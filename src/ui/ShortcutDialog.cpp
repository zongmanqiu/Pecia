// ShortcutDialog.cpp - modal dialog for customizing keyboard shortcuts.
#include "ui/ShortcutDialog.h"

#include "core/Config.h"
#include "core/I18n.h"
#include "core/Theme.h"
#include "ui/Layout.h"
#include "ui/BlinkInput.h"    // 与主编辑器同周期闪烁的输入框
#include "ui/ThemeWidgets.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Scroll.H>
#include <FL/fl_draw.H>
#include <FL/platform.H>

#if defined(_WIN32)
#include <windows.h>
#endif

#include <string>
#include <vector>

// Clip `s` to fit `maxW` pixels at the current fl_font: shorten the
// text and append "..." (binary search on the byte length, then back
// off to a UTF-8 character boundary so multi-byte characters are never
// split). The full name is always available via the row tooltip.
// Number of bytes in the UTF-8 character starting at `lead` (1 for ASCII,
// 2..4 for a multi-byte lead; a stray continuation byte counts as 1 so the
// caller never reads past the string).
static int utf8CharBytes(unsigned char lead) {
    if (lead < 0x80) return 1;
    if ((lead & 0xE0) == 0xC0) return 2;
    if ((lead & 0xF0) == 0xE0) return 3;
    if ((lead & 0xF8) == 0xF0) return 4;
    return 1;
}

static std::string clipEllipsis(const std::string &s, int maxW) {
    if (maxW < 24) {
        // No room for "..." here, but never split a multi-byte character:
        // keep one WHOLE leading character (clamped to the available bytes).
        if (s.empty()) return s;
        int n = utf8CharBytes((unsigned char)s[0]);
        if (n > (int)s.size()) n = (int)s.size();
        return s.substr(0, n);
    }
    int tw = 0, th = 0;
    fl_measure(s.c_str(), tw, th);
    if (tw <= maxW) return s;
    const std::string ell = "...";
    int lo = 0, hi = (int)s.size();
    while (lo < hi) {
        int mid = (lo + hi + 1) / 2;
        std::string t = s.substr(0, mid) + ell;
        fl_measure(t.c_str(), tw, th);
        if (tw <= maxW) lo = mid; else hi = mid - 1;
    }
    // Back off until the LAST included byte is a UTF-8 lead byte (a
    // continuation byte at s[lo-1] means the character was cut in half).
    while (lo > 0 && ((unsigned char)s[lo - 1] & 0xC0) == 0x80) --lo;
    return s.substr(0, lo) + ell;
}

// ---------------------------------------------------------------------------
// RowWidget: one action row (name | combo box). Clicking the combo box starts
// recording and pressing a key then captures it. Clicking the same box again
// cancels the recording; clicking elsewhere cancels it as well. The existing
// shortcut is kept until a valid new combo is captured (or explicitly cleared
// with a right-click on the combo box).
// ---------------------------------------------------------------------------

class ShortcutDialog::RowWidget : public Fl_Box {
public:
    RowWidget(int X, int Y, int W, int H)
        : Fl_Box(X, Y, W, H) {
        box(FL_NO_BOX);
        // Without this, FLTK's take_focus() bails out (it requires
        // FL_VISIBLE_FOCUS and a handle(FL_FOCUS) that returns 1), the
        // row never receives keyboard focus, and recording a combo
        // after clicking the box would not work.
        set_visible_focus();
    }

    void setDialog(ShortcutDialog *dlg) { m_dlg = dlg; }
    void setIndex(int i) { m_index = i; }
    void setTheme(const Theme *t) { m_theme = t; }
    void setFontSize(int s) { m_fontSize = s; }
    void setRecording(bool on) { m_recording = on; redraw(); }
    bool isRecording() const { return m_recording; }
    void setConflict(bool on) { m_conflict = on; redraw(); }
    void setComboText(const std::string &t) { m_comboText = t; redraw(); }
    void setRowName(const std::string &t) {
        m_rowName = t;
        // Tooltip carries the FULL name - the row itself may clip it
        // with an ellipsis when the dialog width is tight.
        tooltip(t.c_str());
    }
    int index() const { return m_index; }

    int handle(int event) FL_OVERRIDE {
        if (event == FL_PUSH) {
            bool inCombo = (Fl::event_x() >= comboX()) &&
                           (Fl::event_x() < comboX() + kComboW);
            if (m_dlg) {
                if (inCombo && Fl::event_button() == FL_RIGHT_MOUSE)
                    m_dlg->onRowComboClear(this);
                else if (inCombo) m_dlg->onRowComboClicked(this);
                else         m_dlg->onRowBlur(this);   // click elsewhere cancels
            }
            return 1;
        }
        if (event == FL_KEYDOWN && m_recording) {
            int key = Fl::event_key();
            // Ignore modifier keys themselves; wait for the real key.
            switch (key) {
            case FL_Control_L: case FL_Control_R:
            case FL_Shift_L: case FL_Shift_R:
            case FL_Alt_L: case FL_Alt_R:
            case FL_Meta_L: case FL_Meta_R:
            case FL_Caps_Lock: case FL_Num_Lock: case FL_Scroll_Lock:
                return 1;
            default:
                break;
            }
            ShortcutCombo combo;
            combo.key = key;
            combo.mods = Fl::event_state() & (FL_CTRL | FL_SHIFT | FL_ALT);
            if (m_dlg) m_dlg->onRowComboChanged(this, combo);
            return 1;
        }
        if (event == FL_UNFOCUS && m_recording) {
            if (m_dlg) m_dlg->onRowBlur(this);
            return 1;
        }
        // Accept focus (and keep it) so the row can receive FL_KEYDOWN
        // while recording.
        if (event == FL_FOCUS) return 1;
        return Fl_Box::handle(event);
    }

    void draw() FL_OVERRIDE {
        Fl_Box::draw();
        if (!m_theme) return;
        const ThemeColors &c = m_theme->colors();

        // Row name (left), clipped to leave room for the combo box.
        // Color stays the primary text color even while recording.
        fl_color(c.text1);
        fl_font(FL_HELVETICA, m_fontSize);
        int avail = w() - kComboW - 32;
        std::string clipped = clipEllipsis(m_rowName, avail - 12);
        fl_draw(clipped.c_str(), x() + 12, y(), avail, h(),
                FL_ALIGN_LEFT | FL_ALIGN_CENTER, nullptr, 0);

        // Combo box (right): bordered, filled with the panel color;
        // recording gets the accent background. Height matches the
        // dialog's buttons (24 px).
        int cx = comboX();
        int cy = y() + 1;
        int ch = h() - 2;
        fl_color(m_recording ? c.highlight1 : c.background3);
        fl_rectf(cx, cy, kComboW, ch);
        fl_color(m_conflict ? c.highlight3 : c.text1);
        fl_rect(cx, cy, kComboW, ch);
        fl_color(m_recording ? c.text1
                             : (m_conflict ? c.highlight3
                                           : c.text1));
        fl_font(FL_HELVETICA, m_fontSize);
        // Left-aligned so all shortcut texts share one column ("F3",
        // "Ctrl+F" and "Delete" start at the same x); centering would
        // make each row's text float at a different offset.
        fl_draw(m_comboText.c_str(), cx + 8, cy, kComboW - 12, ch,
                FL_ALIGN_LEFT | FL_ALIGN_CENTER, nullptr, 0);
    }

    // take_focus is not virtual in FLTK's Fl_Widget; the plain overload
    // just sets the focus so the row receives FL_KEYDOWN while recording.
    int take_focus() { return Fl_Box::take_focus(); }

private:
    static const int kComboW = 130;
    int comboX() const { return x() + w() - kComboW - 12; }

    ShortcutDialog *m_dlg = nullptr;
    const Theme *m_theme = nullptr;
    int m_index = -1;
    int m_fontSize = 16;
    bool m_recording = false;
    bool m_conflict = false;
    std::string m_rowName;
    std::string m_comboText;
};

// Scroll group with the main window's custom scrollbar look (10px flat
// thumb/track, no arrows) and no border lines.
class ShortcutDialog::SettingsScroll : public Fl_Scroll {
public:
    SettingsScroll(int X, int Y, int W, int H, const Theme *theme)
        : Fl_Scroll(X, Y, W, H), m_theme(theme) {
        scrollbar_size(10);
        scrollbar.type(FL_VERT_SLIDER);
        if (theme) styleToolScrollbar(&scrollbar, FL_VERT_SLIDER,
                                      theme->colors());
    }
    void draw() FL_OVERRIDE {
        Fl_Scroll::draw();
        if (m_theme) drawToolScrollbar(&scrollbar, false, m_theme->colors());
    }

private:
    const Theme *m_theme;
};

// ---------------------------------------------------------------------------

// 搜索框组件(输入框高度/图标内缩/boxtype/放大镜)已上提到 ui/ThemeWidgets.h
// (kSearchFieldH / kSearchIconW / searchInputBoxtype() / SearchIconBox),
// 供 ShortcutDialog 与 FontDialog 共用——不要在本文件再抄一份。

ShortcutDialog::ShortcutDialog(int w, int h, const char *title, Config *cfg,
                               const Theme *theme, int uiFontSize)
    : DialogBase(w, h + TITLE_H, title, theme, uiFontSize, ModalDialog),
      m_cfg(cfg), m_theme(theme), m_uiFontSize(uiFontSize),
      m_pad(cfg ? cfg->getDialogPad() : 16) {
    begin();
    initShell(title);

    int margin = 12;
    int btnH = gBtnH;
    // Bottom button bar (bgChrome, gBarH tall, flush against the filter
    // bar). The filter bar and button bar live at the bottom of the
    // content area (0..h); the window adds the title bar on top.
    int btnBarY = TITLE_H + h - gBarH;   // bottom bar top (window coords)
    // Compact layout, no dead space (top -> bottom): title bar, scroll
    // (flush against the title bar and the filter bar), filter bar
    // (find-bar look, flush against the button bar), button bar. The
    // filter bar is FINDBAR_H tall with the input vertically centered
    // (small symmetric gaps above/below, like the find bar's field).
    int filterTop = btnBarY - GOTOBAR_H;   // find-bar look, flush to buttons
    int scrollY = TITLE_H;
    int scrollH = filterTop - scrollY;

    SettingsScroll *scroll = new SettingsScroll(0, scrollY, w, scrollH, theme);
    m_scroll = scroll;   // keep a reference so layoutRows() can find it (it
                         // is no longer child(0): the TitleBar from DialogBase is)
    scroll->type(Fl_Scroll::VERTICAL);
    scroll->box(FL_FLAT_BOX);
    scroll->color(theme ? theme->colors().background1 : FL_WHITE);
    scroll->end();

    // Filter bar at the bottom, styled exactly like the find bar:
    // bgPanel background, one FL_BORDER_BOX input with the accent
    // selection color and a light in-input hint. A magnifier icon sits
    // in the input's left inset (the custom boxtype shifts the text
    // past it). Recording / error feedback shares the in-input hint
    // area, so the bar never grows a second row.
    Fl_Group *filterBar = new Fl_Group(0, filterTop, w, GOTOBAR_H);
    filterBar->box(FL_FLAT_BOX);
    filterBar->color(theme ? theme->colors().background3 : fl_rgb_color(245, 245, 245));

    m_filterInput = new SearchInput(24,
                                 filterTop + (GOTOBAR_H - kSearchFieldH) / 2,
                                 w - 48, kSearchFieldH);
    m_filterInput->textsize(uiFontSize);
    m_filterInput->color(theme ? theme->colors().background1 : FL_WHITE);
    m_filterInput->textcolor(theme ? theme->colors().text1 : FL_BLACK);
    m_filterInput->selection_color(theme ? theme->colors().highlight2
                                         : FL_SELECTION_COLOR);
    m_filterInput->callback(cbFilter, this);
    m_filterInput->when(FL_WHEN_CHANGED | FL_WHEN_RELEASE);
    m_filterInput->iconColor(theme ? theme->colors().text2
                                   : fl_rgb_color(140, 140, 140));

    // Light in-input hint (same look as the find bar's "Find:" note),
    // placed after the icon inset. Doubles as the recording prompt and
    // error line (setHintText()).
    m_hintLabel = new Fl_Box(FL_NO_BOX, m_filterInput->x() + kSearchIconW + 4,
                             m_filterInput->y(),
                             w - 48 - kSearchIconW - 8, kSearchFieldH,
                             I18n::get("shortcut.dialog.filter"));
    m_hintLabel->labelsize(uiFontSize);
    m_hintLabel->labelcolor(theme ? theme->colors().text2
                                  : fl_rgb_color(140, 140, 140));
    m_hintLabel->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);

    filterBar->resizable(nullptr);
    filterBar->end();
    updateHintVisibility();

    // Bottom button bar.
    Fl_Group *btnBar = new Fl_Group(0, btnBarY, w, gBarH);
    btnBar->box(FL_FLAT_BOX);
    btnBar->color(theme ? theme->colors().background2 : FL_BACKGROUND2_COLOR);

    Fl_Color chromeCol = theme ? theme->colors().background2 : FL_BACKGROUND2_COLOR;
    Fl_Color fg = theme ? theme->colors().text1 : FL_BLACK;
    Fl_Color sel = theme ? theme->colors().highlight1 : FL_SELECTION_COLOR;
    Fl_Color selDown = theme ? theme->colors().highlight2 : 0;

    int btnY = btnBarY + (gBarH - btnH) / 2;
    const int gap = 8;
    // Right-aligned: [Restore Defaults] [OK] [Cancel].
    m_resetBtn = new HoverButton(0, btnY, 0, btnH,
                                 I18n::get("shortcut.dialog.reset"));
    m_okBtn = new HoverButton(0, btnY, 0, btnH, I18n::get("settings.ok"));
    m_cancelBtn = new HoverButton(0, btnY, 0, btnH,
                                  I18n::get("settings.cancel"));
    for (auto *b : { m_resetBtn, m_okBtn, m_cancelBtn }) {
        b->color(chromeCol);
        b->selection_color(sel);
        if (auto *hb = dynamic_cast<HoverButton *>(b))
            hb->setPressColor(selDown);
        b->labelsize(uiFontSize);
        b->labelcolor(fg);
    }
    m_okBtn->callback(cbOk, this);
    m_cancelBtn->callback(cbCancel, this);
    m_resetBtn->callback(cbReset, this);

    // Auto-width right-aligned row: [Restore Defaults] [OK] [Cancel].
    fitButtonRow({m_resetBtn, m_okBtn, m_cancelBtn}, w,
                 btnBarY + gBarH / 2, margin, gap);

    btnBar->resizable(nullptr);
    btnBar->end();

    end();
    finalizeShell();
}

std::size_t ShortcutDialog::conflictCount() const {
    std::size_t count = 0;
    for (const RowState &row : m_rows)
        if (row.conflict) ++count;
    return count;
}

ShortcutDialog::~ShortcutDialog() = default;

void ShortcutDialog::setRows(const std::vector<ShortcutDialogRow> &rows) {
    m_rows.clear();
    m_rows.reserve(rows.size());
    for (const auto &r : rows) {
        RowState st;
        st.def = r;
        // Effective combo: an explicit config value wins; an EMPTY
        // value is a real "no shortcut" (cleared by the user), only a
        // MISSING key falls back to the built-in default.
        char key[160];
        snprintf(key, sizeof(key), "shortcut.%s", r.id.c_str());
        std::string text = m_cfg ? m_cfg->getShortcut(r.id.c_str()) : "";
        ShortcutCombo combo;
        if (m_cfg && m_cfg->hasKey(key)) {
            if (!text.empty()) shortcutParse(text, &combo);
        } else {
            combo.key = r.defKey;
            combo.mods = r.defMods;
        }
        st.combo = combo;
        m_rows.push_back(st);
    }
    layoutRows();
}

// Build the row widgets from m_rows (called after setRows()): one
// widget per row (index-stable), then position them respecting the
// active filter.
void ShortcutDialog::layoutRows() {
    for (auto *wdg : m_widgets) {
        if (wdg && wdg->parent()) wdg->parent()->remove(wdg);
        delete wdg;
    }
    m_widgets.clear();
    if (m_topSpacer && m_topSpacer->parent()) {
        m_topSpacer->parent()->remove(m_topSpacer);
        delete m_topSpacer;
        m_topSpacer = nullptr;
    }
    if (m_bottomSpacer && m_bottomSpacer->parent()) {
        m_bottomSpacer->parent()->remove(m_bottomSpacer);
        delete m_bottomSpacer;
        m_bottomSpacer = nullptr;
    }
    m_recording = nullptr;

    SettingsScroll *scroll = m_scroll;   // created in the ctor (not child(0))
    if (!scroll) return;
    scroll->begin();

    // Top spacer: a visible 16 px high empty box at the very top of the
    // scroll content. Without it, FL_Scroll computes a negative initial
    // scroll position (child.t=48 vs inner top=32); dragging the
    // scrollbar then clamps to 0 and the top pad vanishes. With the
    // spacer, the content bbox starts at the scroll top and the pad is
    // part of the scrollable content, so it survives scrolling.
    m_topSpacer = new Fl_Box(FL_NO_BOX, 0, scroll->y(), 0, m_pad, nullptr);

    int margin = 12;
    int rowH = 26;

    int idx = 0;
    for (auto &st : m_rows) {
        RowWidget *rw = new RowWidget(margin, 0, w() - margin * 2, rowH);
        rw->setDialog(this);
        rw->setIndex(idx);
        rw->setTheme(m_theme);
        rw->setFontSize(m_uiFontSize);
        rw->setRowName(st.def.name);
        rw->setComboText(comboText(st.combo));
        m_widgets.push_back(rw);
        ++idx;
    }

    // Bottom gap = dialog_pad (same as the Options dialog), so the
    // rows stay the same distance from the filter bar as from the
    // title bar even when the list is short. repositionRows() keeps
    // this spacer right after the last row.
    m_bottomSpacer = new Fl_Box(FL_NO_BOX, 0, 0, 0, m_pad, nullptr);
    scroll->end();
    repositionRows();
    recomputeConflicts();
}

// Position the rows: visible rows (matching the filter) stack from the
// top with the normal row gap and a fixed dialog_pad above. The bottom
// spacer sits right after the last row so scrolling always leaves a
// dialog_pad gap at the bottom (like the Options dialog).
void ShortcutDialog::repositionRows() {
    SettingsScroll *scroll = m_scroll;
    if (!scroll) return;
    // Reset the top spacer to the scroll top: scrolling moves every
    // child (Fl_Scroll::scroll_to repositions them), so after a scroll
    // the spacer would sit at a negative y and drag the content bbox
    // with it, breaking the layout. Reposition it on every relayout.
    if (m_topSpacer)
        m_topSpacer->resize(0, scroll->y(), 0, m_pad);

    int margin = 12;
    int rowH = 26;
    int gap = 2;

    int y = scroll->y() + m_pad;
    int lastRowBottom = y;
    for (size_t i = 0; i < m_rows.size() && i < m_widgets.size(); ++i) {
        RowWidget *rw = m_widgets[i];
        if (!rowVisible(i)) {
            rw->hide();
            continue;
        }
        rw->show();
        rw->resize(margin, y, w() - margin * 2, rowH);
        y += rowH + gap;
        lastRowBottom = y - gap;
    }

    // Bottom spacer after the last row: scrolling leaves a dialog_pad
    // gap below the rows (like the Options dialog).
    if (m_bottomSpacer)
        m_bottomSpacer->resize(0, lastRowBottom, 0, m_pad);
    scroll->redraw();
}

// Filter match: the query (lowercase) is a substring of the action's
// display name or its current shortcut text.
bool ShortcutDialog::rowVisible(size_t i) const {
    if (m_filterText.empty()) return true;
    if (i >= m_rows.size()) return false;
    const RowState &st = m_rows[i];
    auto lower = [](std::string s) {
        for (auto &c : s) {
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        }
        return s;
    };
    if (lower(st.def.name).find(m_filterText) != std::string::npos) return true;
    std::string ct = lower(shortcutToString(st.combo));
    return ct.find(m_filterText) != std::string::npos;
}

// Filter box callback: narrow the visible rows to the typed query.
void ShortcutDialog::applyFilter() {
    stopRecording();
    std::string q = m_filterInput ? m_filterInput->value() : "";
    m_filterText.clear();
    for (char c : q) {
        m_filterText += (char)((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c);
    }
    repositionRows();
}

// Show/hide the in-input hint (same rule as the find bar): the plain
// "Filter" placeholder is visible only while the input is empty and not
// focused. An active recording prompt or an error message is content and
// stays visible regardless of the filter text, moved onto its own strip
// above the filter bar when a filter is active so it never overlaps what
// the user typed.
void ShortcutDialog::updateHintVisibility() {
    if (!m_hintLabel || !m_filterInput) return;
    const char *v = m_filterInput->value();
    const bool hasFilter = v && *v;
    const bool status = !m_errText.empty() || m_recording;
    Fl_Group *bar = m_filterInput->parent();
    if (status && hasFilter && bar) {
        m_hintLabel->box(FL_FLAT_BOX);
        m_hintLabel->color(bar->color());
        m_hintLabel->resize(12, bar->y() - kSearchFieldH - 2,
                            w() - 36, kSearchFieldH);
    } else {
        m_hintLabel->box(FL_NO_BOX);
        m_hintLabel->resize(m_filterInput->x() + kSearchIconW + 4,
                            m_filterInput->y(),
                            m_filterInput->w() - kSearchIconW - 8,
                            kSearchFieldH);
    }
    if (status)
        m_hintLabel->show();
    else if (hasFilter || Fl::focus() == m_filterInput)
        m_hintLabel->hide();
    else
        m_hintLabel->show();
    m_hintLabel->redraw();
}

int ShortcutDialog::handle(int event) {
    // A click in an empty area of the dialog cancels an active recording.
    // Never pre-empt the row widgets: onRowComboClicked has to see the click
    // to toggle-cancel the same box or to switch rows, and stopping here
    // first turned that toggle branch into dead code (and re-cleared the
    // original shortcut). Clicks inside any row are handled by RowWidget.
    if (event == FL_PUSH && m_recording) {
        bool onRow = false;
        for (RowWidget *w : m_widgets) {
            if (w && w->visible() && Fl::event_inside(w)) { onRow = true; break; }
        }
        if (!onRow) {
            stopRecording();
            setError(nullptr);
        }
    }
    // User-assignable OK shortcut (Window > Button > OK): trigger OK
    // unless a row is recording a combo (keys go to the recording row
    // then).
    if ((event == FL_KEYDOWN || event == FL_SHORTCUT) && !m_recording) {
        if (dialogOkShortcutMatches(Fl::event_key(), Fl::event_state())) {
            finishOk();
            return 1;
        }
    }
    int ret = DialogBase::handle(event);
    if (event == FL_FOCUS || event == FL_UNFOCUS || event == FL_KEYUP) {
        updateHintVisibility();
    }
    return ret;
}

void ShortcutDialog::cbFilter(Fl_Widget * /*w*/, void *data) {
    auto *self = static_cast<ShortcutDialog *>(data);
    if (self) self->applyFilter();
}

std::string ShortcutDialog::comboText(const ShortcutCombo &combo) const {
    std::string t = shortcutToString(combo);
    return t.empty() ? I18n::get("shortcut.dialog.none") : t;
}

namespace {

// The three button actions are not all live in the same input context:
// OK belongs to modal dialogs, while Run/Clear belong to the AI chat pane.
// Keep their cross-context default usable, but still report two actions
// that genuinely share one pane (Run vs Clear).
int shortcutButtonContext(const std::string &id) {
    if (id == "win.button.ok") return 1;
    if (id == "win.button.run" || id == "win.button.clear") return 2;
    return 0;
}

bool shortcutConflictContextsAreExclusive(const std::string &left,
                                          const std::string &right) {
    const int a = shortcutButtonContext(left);
    const int b = shortcutButtonContext(right);
    return a != 0 && b != 0 && a != b;
}

} // namespace

void ShortcutDialog::recomputeConflicts() {
    for (RowState &row : m_rows) row.conflict = false;

    for (size_t i = 0; i < m_rows.size(); ++i) {
        const ShortcutCombo &a = m_rows[i].combo;
        if (a.empty()) continue;
        for (size_t j = i + 1; j < m_rows.size(); ++j) {
            const ShortcutCombo &b = m_rows[j].combo;
            if (b.empty() || a.key != b.key || a.mods != b.mods) continue;
            if (shortcutConflictContextsAreExclusive(m_rows[i].def.id,
                                                     m_rows[j].def.id))
                continue;
            m_rows[i].conflict = true;
            m_rows[j].conflict = true;
        }
    }

    for (size_t i = 0; i < m_rows.size(); ++i) {
        if (i < m_widgets.size()) m_widgets[i]->setConflict(m_rows[i].conflict);
    }
}

void ShortcutDialog::rebuildComboLabels() {
    for (size_t i = 0; i < m_rows.size() && i < m_widgets.size(); ++i) {
        m_widgets[i]->setComboText(comboText(m_rows[i].combo));
    }
}

// Click on a row's combo box: start recording. The existing shortcut stays
// intact until a valid new combo arrives, so cancelling never destroys it.
void ShortcutDialog::onRowComboClicked(RowWidget *w) {
    if (m_recording == w) {
        // Clicking the same box again cancels the recording (original kept).
        stopRecording();
        setError(nullptr);
        return;
    }
    stopRecording();
    m_recording = w;
    w->setRecording(true);
    w->take_focus();
    rebuildComboLabels();
    recomputeConflicts();
    setError(nullptr);
    updateHintText();   // show the recording prompt
}

// Right-click on a combo box: explicit "clear this shortcut" path. Without
// it, preserving the old combo until a valid new key is captured would leave
// no way to unbind a row.
void ShortcutDialog::onRowComboClear(RowWidget *w) {
    stopRecording();
    if (w && w->index() >= 0 && (size_t)w->index() < m_rows.size())
        m_rows[w->index()].combo = ShortcutCombo();
    rebuildComboLabels();
    recomputeConflicts();
    setError(nullptr);
    updateHintText();
}

// Click outside any combo box (or focus loss): cancel the recording.
void ShortcutDialog::onRowBlur(RowWidget *w) {
    if (m_recording != w) return;
    stopRecording();
    setError(nullptr);
}

void ShortcutDialog::stopRecording() {
    if (m_recording) {
        m_recording->setRecording(false);
        m_recording = nullptr;
        updateHintText();   // back to the Filter hint
    }
}

void ShortcutDialog::onRowComboChanged(RowWidget *w, const ShortcutCombo &combo) {
    if (m_recording != w) return;
    const char *err = shortcutValidate(combo);
    if (err) {
        setError(err);
        return;   // keep recording
    }
    // If another action in the SAME input context already uses this combo,
    // clear it (set to none) so every shortcut stays unique; the new binding
    // wins. 上下文互斥的绑定（对话框 OK 与工具窗 Run/Clear）可以共存：
    // 冲突判定不标红，录制时也不能把它们静默抹掉。
    if (w->index() >= 0 && (size_t)w->index() < m_rows.size()) {
        const std::string &myId = m_rows[w->index()].def.id;
        for (auto &other : m_rows) {
            if (other.def.id != myId && other.combo == combo &&
                !shortcutConflictContextsAreExclusive(myId, other.def.id)) {
                other.combo = ShortcutCombo();
            }
        }
    }
    stopRecording();
    if (w->index() >= 0 && (size_t)w->index() < m_rows.size()) {
        m_rows[w->index()].combo = combo;
    }
    rebuildComboLabels();
    recomputeConflicts();
    setError(nullptr);
}

void ShortcutDialog::setError(const char *text) {
    m_errText = text ? text : "";
    updateHintText();
}

// The in-input hint shows, in priority order: an error (red), the
// recording prompt, or the plain "Filter" label.
void ShortcutDialog::updateHintText() {
    if (!m_hintLabel) return;
    if (!m_errText.empty()) {
        m_hintLabel->label(m_errText.c_str());
        m_hintLabel->labelcolor(m_theme ? m_theme->colors().highlight3
                                        : fl_rgb_color(200, 30, 30));
    } else if (m_recording) {
        m_hintLabel->label(I18n::get("shortcut.dialog.recording"));
        m_hintLabel->labelcolor(m_theme ? m_theme->colors().text1
                                        : FL_BLACK);
    } else {
        m_hintLabel->label(I18n::get("shortcut.dialog.filter"));
        m_hintLabel->labelcolor(m_theme ? m_theme->colors().text2
                                        : fl_rgb_color(140, 140, 140));
    }
    // updateHintVisibility keeps an error or the recording prompt visible
    // even while the filter box has text (shifted above the filter bar),
    // while the plain Filter placeholder follows the empty-and-unfocused rule.
    updateHintVisibility();
    m_hintLabel->redraw();
}

void ShortcutDialog::finishOk() {
    for (const auto &st : m_rows) {
        if (m_cfg) m_cfg->setShortcut(st.def.id.c_str(), shortcutToString(st.combo));
    }
    user_data(reinterpret_cast<void *>((intptr_t)1));
    hide();
}

void ShortcutDialog::cbOk(Fl_Widget * /*w*/, void *data) {
    auto *self = static_cast<ShortcutDialog *>(data);
    if (self) self->finishOk();
}

void ShortcutDialog::cbCancel(Fl_Widget * /*w*/, void *data) {
    auto *self = static_cast<ShortcutDialog *>(data);
    if (self) self->hide();
}

int ShortcutDialog::handleRowEvent(size_t row, int event) {
    return row < m_widgets.size() ? m_widgets[row]->handle(event) : 0;
}

// Restore Defaults: every row back to its built-in combo.
void ShortcutDialog::resetToDefaults() {
    stopRecording();
    for (auto &st : m_rows) {
        st.combo.key = st.def.defKey;
        st.combo.mods = st.def.defMods;
    }
    rebuildComboLabels();
    recomputeConflicts();
    setError(nullptr);
}

void ShortcutDialog::cbReset(Fl_Widget * /*w*/, void *data) {
    auto *self = static_cast<ShortcutDialog *>(data);
    if (self) self->resetToDefaults();
}


bool ShortcutDialog::runModal() {
    position((Fl::w() - w()) / 2, (Fl::h() - h()) / 2);
    m_okBtn->when(FL_WHEN_RELEASE);
    m_cancelBtn->when(FL_WHEN_RELEASE);
    user_data(reinterpret_cast<void *>((intptr_t)0));
    show();

    // Note: no WS_EX_APPWINDOW here. border(0) windows carry
    // WS_EX_TOOLWINDOW, which keeps the dialog off the taskbar (that
    // style wins over APPWINDOW), matching every other modal dialog.

    while (shown()) Fl::wait();
    return reinterpret_cast<intptr_t>(user_data()) != 0;
}


