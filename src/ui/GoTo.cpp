#include "GoTo.h"
#include "core/Theme.h"
#include "ui/ThemeWidgets.h"

#include <FL/Fl_Input.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Text_Editor.H>
#include <FL/fl_draw.H>
#include <string.h>

#include "core/I18n.h"
#include "ui/Layout.h"

// Fl_Input subclass that does NOT consume Ctrl+H / Ctrl+F / Ctrl+G
// internally, so those shortcuts can reach MainWindow's dispatchShortcut.
// 直接复用共享头（ui/PassThruInput.h）—— 这里以前又抄了一份同名类，导致
// Go To 的输入框和 Find/Replace 行为不完全一致（连光标闪烁都少一份）。
#include "ui/PassThruInput.h"

static const int LINE_H = gBarH;   // one bar row (unified height)
static const int GAP = 6;
static const int FIELD_H = 22;
static constexpr int kInputWidth = 120;  // shared by Find/Replace/GoTo

// Measure the label text ("Line:" / "琛岋細") width at labelsize 12 so the
// label overlay fits neatly inside the left edge of the input box.
static int gotoLabelWidth() {
    fl_font(FL_HELVETICA, 12);
    return (int)fl_width(I18n::get("gotoline.label")) + 6;
}

GoTo::GoTo(int x, int y, int w, int h)
    : Fl_Group(x, y, w, h)
    , m_lineInput(nullptr)
    , m_btnGo(nullptr)
    , m_btnClose(nullptr)
    , m_lineLabel(nullptr)
    , m_editor(nullptr) {
    begin();

    int line1Y = y;
    const int labelW = gotoLabelWidth();

    // Input box 鈥?initial width is just a placeholder; layout()
    // computes the real width dynamically from available space.
    m_lineInput = new PassThruInput(x + GAP, line1Y + (LINE_H - FIELD_H) / 2,
                                labelW + 80, FIELD_H);
    m_lineInput->labelsize(11);
    m_lineInput->textsize(11);
    m_lineInput->box(FL_BORDER_BOX);
    m_lineInput->color(fl_rgb_color(255, 255, 255));
    m_lineInput->textcolor(m_theme ? m_theme->colors().text1 : FL_BLACK);
    m_lineInput->cursor_color(m_theme ? m_theme->colors().text1 : FL_BLACK);

    // Inline label overlaid on the left side of the input box (gray,
    // no box, shown when the input is empty and unfocused).
    m_lineLabel = new Fl_Box(m_lineInput->x() + 4,
                              m_lineInput->y(),
                              labelW - 4, FIELD_H,
                              I18n::get("gotoline.label"));
    m_lineLabel->labelsize(11);
    m_lineLabel->labelcolor(fl_rgb_color(140, 140, 140));
    m_lineLabel->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    m_lineLabel->box(FL_NO_BOX);

    // Go button 鈥?positioned after the input box (layout adjusts).
    const char *goLbl = I18n::get("gotoline.go");
    int goW = (int)fl_width(goLbl) + 10;
    m_btnGo = new HoverButton(m_lineInput->x() + m_lineInput->w() + GAP,
                             line1Y + (LINE_H - FIELD_H) / 2,
                             goW, FIELD_H, goLbl);
    m_btnGo->labelsize(11);
    m_btnGo->callback(cbGo, this);

    // Close button 鈥?"X" at the far right, same style as FindReplace.
    m_btnClose = new HoverButton(x + w - 20 - GAP,
                                line1Y + (LINE_H - FIELD_H) / 2,
                                20, FIELD_H, "X");
    m_btnClose->labelsize(11);
    m_btnClose->callback(cbClose, this);
    m_btnClose->tooltip(I18n::get("find.close"));

    end();

    color(fl_rgb_color(200, 200, 200));
    box(FL_FLAT_BOX);

    layout(w);
    hide();
}

GoTo::~GoTo() = default;

void GoTo::setFontSize(int sz) {
    m_fontSize = sz;
    m_lineInput->textsize(sz);
    if (m_lineLabel) m_lineLabel->labelsize(sz);
    if (m_btnGo) m_btnGo->labelsize(sz);
    if (m_btnClose) m_btnClose->labelsize(sz);
    layout(w());
    redraw();
}

void GoTo::setTheme(const Theme *theme) {
    m_theme = theme;
    if (m_theme) {
        color(m_theme->colors().background3);
        if (m_lineLabel) m_lineLabel->labelcolor(m_theme->colors().text2);
        if (m_lineInput) { m_lineInput->color(m_theme->colors().background1); m_lineInput->textcolor(m_theme->colors().text1); m_lineInput->box(FL_BORDER_BOX); m_lineInput->cursor_color(m_theme->colors().text1); m_lineInput->selection_color(m_theme->colors().highlight2); }
        if (m_btnGo) { m_btnGo->color(m_theme->colors().background3); m_btnGo->selection_color(m_theme->colors().highlight1); if (auto *hb = dynamic_cast<HoverButton *>(m_btnGo)) hb->setPressColor(m_theme->colors().highlight2); m_btnGo->labelcolor(m_theme->colors().text1); m_btnGo->labelsize(m_fontSize); }
        if (m_btnClose) { m_btnClose->color(m_theme->colors().background3); m_btnClose->selection_color(m_theme->colors().highlight1); if (auto *hb = dynamic_cast<HoverButton *>(m_btnClose)) hb->setPressColor(m_theme->colors().highlight2); m_btnClose->labelcolor(m_theme->colors().text1); m_btnClose->labelsize(m_fontSize); }
    }
    redraw();
}

void GoTo::setEditor(Fl_Text_Editor *e) {
    m_editor = e;
}

void GoTo::activate() {
    show();
    m_lineInput->value("");
    Fl::focus(m_lineInput);
    updateHintVisibility();
    layout(w());
}

void GoTo::layout(int w) {
    const int labelW = gotoLabelWidth();

    // Go button width - use the same fit() sizing as every other Pecia
    // button (kPadX padding + kMinW floor) so it matches the toolbar/
    // Lua/AI buttons instead of a cramped label+"10".
    int goW = m_btnGo ? static_cast<HoverButton *>(m_btnGo)->fitWidth() : 48;

    // Same fixed width as FindReplace 鈥?all three input boxes
    // (Find, Replace, GoTo) are identical.
    int inputW = kInputWidth;
    if (inputW < 60) inputW = 60;

    int cx = x() + GAP;

    // Input box.
    m_lineInput->resize(cx, m_lineInput->y(), inputW, m_lineInput->h());
    cx += inputW;

    // Inline label overlaid on the left edge of the input.
    m_lineLabel->resize(m_lineInput->x() + 4, m_lineLabel->y(),
                         labelW - 4, m_lineLabel->h());

    // Go button
    cx += GAP;
    m_btnGo->resize(cx, m_btnGo->y(), goW, m_btnGo->h());

    // Close button: always at the far right, 20 px wide "X"
    m_btnClose->resize(x() + w - 20 - GAP, m_btnClose->y(), 20, m_btnClose->h());

    updateHintVisibility();
}

void GoTo::gotoLine() {
    const char *val = m_lineInput->value();
    if (!val || !*val) return;

    char *endptr = nullptr;
    long lineNum = strtol(val, &endptr, 10);
    // strtol stops at the first non-digit; require the WHOLE field to be
    // a number so "12abc" is rejected instead of silently jumping to 12.
    if (endptr == val || *endptr != '\0' || lineNum <= 0) return;

    if (m_onGo) m_onGo(lineNum);
}

void GoTo::refreshLabels() {
    m_lineLabel->label(I18n::get("gotoline.label"));
    m_btnGo->label(I18n::get("gotoline.go"));
    // Close button stays "X" 鈥?not translated

    // Reuse layout(): it already sizes the Go button with
    // HoverButton::fitWidth() (same rule as every other Pecia button).
    // Measuring with fl_width()+10 here made this path disagree with the
    // constructor/layout() and left a too-narrow button after a language
    // switch.
    layout(w());
}

void GoTo::updateHintVisibility() {
    if (!m_lineLabel || !m_lineInput) return;

    const char *v = m_lineInput->value();
    bool focused = (Fl::focus() == m_lineInput);
    if (!v || !*v) {
        if (!focused) m_lineLabel->show();
        else m_lineLabel->hide();
    } else {
        m_lineLabel->hide();
    }
}

int GoTo::handle(int event) {
    updateHintVisibility();
    // Windows 驱动只派发 FL_KEYBOARD（Fl_win32.cxx 里 WM_KEYDOWN 直接交给
    // Fl::handle(FL_KEYBOARD)），FL_KEYDOWN 是历史写法；两种都接住，否则
    // PassThruInput 放行的 Enter 会落到 Fl_Group 的导航、把焦点挪走。
    if ((event == FL_KEYBOARD || event == FL_KEYDOWN) &&
        (Fl::event_key() == FL_Enter || Fl::event_key() == FL_KP_Enter)) {
        gotoLine();
        return 1;
    }
    return Fl_Group::handle(event);
}

void GoTo::cbGo(Fl_Widget * /*w*/, void *data) {
    GoTo *self = static_cast<GoTo *>(data);
    if (self) self->gotoLine();
}

void GoTo::cbClose(Fl_Widget * /*w*/, void *data) {
    GoTo *self = static_cast<GoTo *>(data);
    if (!self) return;
    self->hide();
    if (self->m_onClose) self->m_onClose();
    // Only hand focus back to the editor when it is actually visible: in
    // preview-only mode the editor is hidden and focus must stay with the
    // preview view (same contract as tab switching).
    if (self->m_editor && self->m_editor->visible())
        Fl::focus(self->m_editor);
}


