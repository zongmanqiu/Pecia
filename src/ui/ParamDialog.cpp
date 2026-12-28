// ParamDialog.cpp - adaptive modal parameter-input dialog for Lua scripts
// (and the future Lua window API). Width/height are content-driven.
#include "ui/ParamDialog.h"
#include "core/I18n.h"
#include "core/Config.h"
#include "core/Theme.h"
#include "ui/ThemeWidgets.h"
#include "ui/DialogBase.h"
#include "ui/Layout.h"
#include "core/ShortcutCore.h"

#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Input.H>
#include <FL/Fl.H>
#include <FL/Fl_Scroll.H>
#include <FL/fl_draw.H>
#include <algorithm>
#include <cstring>

static const int MARGIN = 16;
static const int GAP = 8;
static const int ROW_H = 26;      // one label+input row
static const int IN_W = 260;      // input field width
static const int kMinW = 360;     // adaptive width clamps
static const int kMaxW = 680;
static const int SCREEN_MARGIN = 24;   // keep clear of the taskbar / screen edge

namespace {
// Vertical scroll viewport with the main window's flat 10px themed scrollbar.
class ParamScroll : public Fl_Scroll {
public:
    ParamScroll(int X, int Y, int W, int H, const Theme *theme)
        : Fl_Scroll(X, Y, W, H), m_theme(theme) {
        scrollbar_size(SCROLLBAR_SIZE);
        if (theme) styleToolScrollbar(&scrollbar, FL_VERT_SLIDER, theme->colors());
    }
    void draw() FL_OVERRIDE {
        Fl_Scroll::draw();
        if (m_theme) drawToolScrollbar(&scrollbar, false, m_theme->colors());
    }
private:
    const Theme *m_theme;
};
}  // namespace

// Symmetric top/bottom gaps, same config value as the Options dialog
// (settings.ini dialog_pad), so the dialog never hugs its edges.
static int dialogPad() {
    static int pad = -1;
    if (pad < 0) {
        Config cfg(Config::ReadOnlyProbe{});
        pad = cfg.getDialogPad();
    }
    return pad;
}

ParamDialog::ParamDialog(const char *title,
                         const std::vector<LuaParam> &params,
                         const Theme *theme, int uiFontSize)
    : DialogBase(400, 0, title, theme, uiFontSize, ModalDialog), m_theme(theme) {
    begin();
    initShell(title);

    const int rows = (int)params.size();
    const int pad = dialogPad();
    const int fs = uiFontSize ? uiFontSize : 14;

    // Adaptive width: longest label + input + margins (clamped).
    fl_font(FL_HELVETICA, fs);
    int maxLbl = 0;
    for (const LuaParam &prm : params) {
        const char *lbl = prm.description.empty() ? prm.name.c_str()
                                                  : prm.description.c_str();
        maxLbl = std::max(maxLbl, (int)fl_width(lbl));
    }
    int winW = 2 * MARGIN + maxLbl + GAP + IN_W;
    winW = std::max(kMinW, std::min(kMaxW, winW));

    // Adaptive height, clamped to the work area so a script with many
    // parameters cannot push the title bar or OK button off screen.
    const int contentH = rows * ROW_H + (rows > 1 ? (rows - 1) * GAP : 0);
    const int naturalH = TITLE_H + pad + contentH + pad + gBarH;
    const int workH = [] {
        int x = 0, y = 0, w = 0, h = 0;
        Fl::screen_work_area(x, y, w, h);
        return h;
    }();
    const int availH = (workH > 0 ? workH : Fl::h()) - 2 * SCREEN_MARGIN;
    const int minWinH = TITLE_H + 2 * pad + ROW_H + gBarH;
    const int winH = std::min(naturalH, std::max(minWinH, availH));
    const int visibleContentH = winH - TITLE_H - 2 * pad - gBarH;
    const bool scrollable = contentH > visibleContentH;
    size(winW, winH);

    // Scroll only when the rows exceed the clamped height; ordinary dialogs
    // keep the exact original geometry with no viewport or scrollbar.
    const int y0 = TITLE_H + pad;
    const int contentW = scrollable ? winW - SCROLLBAR_SIZE : winW;
    const int lblW = contentW - 2 * MARGIN - IN_W - GAP;
    ParamScroll *scroll = nullptr;
    if (scrollable) {
        scroll = new ParamScroll(0, y0, winW, visibleContentH, theme);
        scroll->type(Fl_Scroll::VERTICAL);
        scroll->box(FL_FLAT_BOX);
        scroll->color(theme ? theme->colors().background1 : FL_WHITE);
    }

    // Parameter rows: label + input (default pre-filled), top-down.
    int y = y0;
    for (const LuaParam &prm : params) {
        std::string label = prm.description.empty() ? prm.name : prm.description;

        Fl_Box *lbl = nullptr;
        if (!prm.isCheckbox) {
            // Checkbox rows carry their own label (find-bar Match Case
            // style) - the left label box would duplicate the text.
            lbl = new Fl_Box(MARGIN, y, lblW, ROW_H, nullptr);
            // Fl_Widget only stores the label POINTER - copy_label() so
            // the label survives the loop-local std::string (dangling
            // pointer showed garbage once the heap layout shifted).
            lbl->copy_label(label.c_str());
            lbl->box(FL_NO_BOX);
            lbl->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
            lbl->labelsize(fs);
            lbl->labelcolor(theme ? theme->colors().text1 : FL_BLACK);
        }

        if (prm.isCheckbox) {
            // Boolean switch: checkbox identical to the find bar's
            // "Match Case" (FL_NO_BOX + FL_BORDER_BOX down box + theme
            // colors), label to the right of the box. Checked state is
            // independent of declaration order: checked = the on/true
            // option, unchecked = the off/false option.
            std::string onV, offV;
            for (const auto &c : prm.choices) {
                if (c == "on" || c == "true") { if (onV.empty()) onV = c; }
                if (c == "off" || c == "false") { if (offV.empty()) offV = c; }
            }
            Fl_Check_Button *cb = new Fl_Check_Button(MARGIN + lblW + GAP, y,
                                                      IN_W, ROW_H, nullptr);
            // Fl_Widget stores the label POINTER only - copy_label() so
            // the text survives the loop-local std::string (same dangling
            // pointer bug the Fl_Box rows had).
            cb->copy_label(label.c_str());
            cb->box(FL_NO_BOX);
            cb->down_box(FL_BORDER_BOX);
            cb->color(theme ? theme->colors().background1 : FL_WHITE);
            cb->selection_color(theme ? theme->colors().highlight2 : FL_SELECTION_COLOR);
            cb->labelsize(fs);
            cb->labelcolor(theme ? theme->colors().text1 : FL_BLACK);
            // Default checked only when the declared default IS the on/true
            // option (so `case=off|on` renders unchecked by default).
            cb->value(!onV.empty() && prm.defValue == onV ? 1 : 0);
            m_checks.push_back(cb);
            m_params.push_back(prm);
        } else if (!prm.choices.empty()) {
            // Dropdown: choices from the --!param declaration, pre-selected
            // to the default (first option). Same style as the Options
            // dialog's Tab width / Auto save choices.
            SettingsChoice *ch = new SettingsChoice(MARGIN + lblW + GAP, y, IN_W, ROW_H, nullptr);
            ch->box(FL_BORDER_BOX);
            ch->down_box(FL_BORDER_BOX);
            ch->textsize(fs);
            ch->color(theme ? theme->colors().background1 : FL_WHITE);
            ch->selection_color(theme ? theme->colors().highlight2 : FL_SELECTION_COLOR);
            ch->textcolor(theme ? theme->colors().text1 : FL_BLACK);
            int defIdx = 0;
            for (size_t k = 0; k < prm.choices.size(); ++k) {
                const std::string &choiceLabel =
                    (k < prm.choiceLabels.size() && !prm.choiceLabels[k].empty())
                        ? prm.choiceLabels[k] : prm.choices[k];
                ch->add(choiceLabel.c_str());
                if (prm.choices[k] == prm.defValue) defIdx = (int)k;
            }
            ch->value(defIdx);
            // Fl_Choice ignores Enter entirely (it only reacts to Space and
            // clicks); its callback would fire on a mouse selection. Keep
            // it inert here and route Enter from ParamDialog::handle to
            // cbKey, which treats the last dropdown like the last input.
            ch->when(FL_NO_EVENT);
            ch->callback(cbKey, this);
            m_choices.push_back(ch);
            m_params.push_back(prm);
        } else {
            // Unified themed input: theme background/text/caret/selection
            // (same look as the main editor and every other Pecia input).
            ThemeColors tc;
            if (m_theme) tc = m_theme->colors();
            // else keep ThemeColors defaults (light) as fallback.
            ThemedInput *in = new ThemedInput(MARGIN + lblW + GAP, y, IN_W, ROW_H, tc, nullptr);
            in->textsize(fs);
            in->value(prm.defValue.c_str());
            in->when(FL_WHEN_ENTER_KEY);   // Enter in an input -> callback
            in->callback(cbKey, this);
            m_inputs.push_back(in);
            m_params.push_back(prm);
        }

        y += ROW_H + GAP;
    }
    if (scroll) {
        // Bottom spacer gives the scroll range the same pad gap as the
        // non-scrolling layout when scrolled all the way down.
        new Fl_Box(FL_NO_BOX, 0, y0 + contentH, 0, pad, nullptr);
        scroll->end();
    }

    // Bottom button bar (chrome, gBarH tall): OK only; the title bar X
    // doubles as cancel.
    Fl_Color chromeCol = theme ? theme->colors().background2 : FL_BACKGROUND2_COLOR;
    Fl_Color btnFg = theme ? theme->colors().text1 : FL_BLACK;
    int btnBarY = winH - gBarH;
    Fl_Group *btnBar = new Fl_Group(0, btnBarY, winW, gBarH);
    btnBar->box(FL_FLAT_BOX);
    btnBar->color(chromeCol);

    int btnY = btnBarY + (gBarH - gBtnH) / 2;
    m_ok = new HoverButton(0, btnY, 0, gBtnH, I18n::get("settings.ok"));
    m_ok->color(chromeCol);
    m_ok->selection_color(theme ? theme->colors().highlight1 : FL_SELECTION_COLOR);
    if (auto *hb = dynamic_cast<HoverButton *>(m_ok))
        hb->setPressColor(theme ? theme->colors().highlight2 : 0);
    m_ok->labelcolor(btnFg);
    m_ok->labelsize(uiFontSize);
    m_ok->callback(cbBtn, this);

    // Auto-width right-aligned single OK button (the title bar X is cancel).
    fitButtonRow({m_ok}, winW, btnBarY + gBarH / 2, MARGIN, GAP);

    btnBar->end();
    end();
    finalizeShell();
    // m025: a parameter dialog is shown ON A SCRIPT'S BEHALF, so it is part
    // of the surface an external agent must be able to see and drive.
    enableInspection("param");

    // Focus the first input, select its default text for easy overwrite.
    if (!m_inputs.empty()) {
        m_inputs[0]->take_focus();
        m_inputs[0]->insert_position(0, m_inputs[0]->size());   // 1.4.0 API
    } else if (!m_choices.empty()) {
        m_choices[0]->take_focus();
    } else if (!m_checks.empty()) {
        m_checks[0]->take_focus();
    }
}

ParamDialog::~ParamDialog() = default;

int ParamDialog::handle(int event) {
    // OK shortcut (Window > Button > OK). Checked on FL_KEYDOWN so it
    // wins over the input fields' Enter handling.
    if (event == FL_KEYDOWN) {
        int key = Fl::event_key();
        // Enter on the last dropdown submits like Enter in the last input.
        // Fl_Choice does not consume Enter, so the key reaches the dialog;
        // send it through cbKey so both field kinds share one submit path.
        if ((key == FL_Enter || key == FL_KP_Enter) &&
            !m_choices.empty() && Fl::focus() == m_choices.back()) {
            cbKey(m_choices.back(), this);
            return 1;
        }
        if (dialogOkShortcutMatches(key, Fl::event_state())) {
            cbBtn(m_ok, this);
            return 1;
        }
    }
    return DialogBase::handle(event);
}

bool ParamDialog::run() {
    // Center on screen.
    position((Fl::w() - w()) / 2, (Fl::h() - h()) / 2);
    m_result = 0;
    show();
    while (shown()) Fl::wait();
    return m_result != 0;
}

void ParamDialog::collectAndOk(ParamDialog *self) {
    self->m_values.clear();
    size_t ci = 0, ii = 0, ki = 0;
    for (const LuaParam &prm : self->m_params) {
        if (prm.isCheckbox) {
            // Checked = the on/true option, unchecked = off/false
            // (order-independent, so scripts always see on/off or
            // true/false semantics).
            int want = self->m_checks[ki]->value() ? 0 : 1;  // 0 = prefer on/true
            int sel = -1;
            for (size_t k = 0; k < prm.choices.size(); ++k) {
                bool isOn = (prm.choices[k] == "on" || prm.choices[k] == "true");
                if (want == 0 && isOn) { sel = (int)k; break; }
                if (want == 1 && !isOn) { sel = (int)k; break; }
            }
            if (sel >= 0)
                self->m_values.push_back(prm.choices[(size_t)sel]);
            else
                self->m_values.push_back("");
            ++ki;
        } else if (!prm.choices.empty()) {
            // Return the RAW option value (choices[k]), not the
            // translated display label - scripts match on values.
            int sel = self->m_choices[ci]->value();
            if (sel >= 0 && sel < (int)prm.choices.size())
                self->m_values.push_back(prm.choices[(size_t)sel]);
            else
                self->m_values.push_back("");
            ++ci;
        } else {
            const char *v = self->m_inputs[ii]->value();
            self->m_values.push_back(v ? v : "");
            ++ii;
        }
    }
    self->m_result = 1;
    self->hide();
}

void ParamDialog::cbBtn(Fl_Widget *w, void *data) {
    auto *self = static_cast<ParamDialog *>(data);
    if (w == self->m_ok) {
        collectAndOk(self);
    } else {
        self->m_result = 0;   // cancel (X / other)
        self->hide();
    }
}

void ParamDialog::cbKey(Fl_Widget *w, void *data) {
    // Enter in the LAST field acts like OK. Both vectors may be empty
    // (pure checkbox dialog), so guard .back() before comparing.
    auto *self = static_cast<ParamDialog *>(data);
    const bool lastInput = !self->m_inputs.empty() && w == self->m_inputs.back();
    const bool lastChoice = !self->m_choices.empty() && w == self->m_choices.back();
    if (!lastInput && !lastChoice) return;
    collectAndOk(self);
}

