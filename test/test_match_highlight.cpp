// test_match_highlight.cpp - lock-in tests for ui/MatchHighlight + the
// Editor's unified style rendering. Verifies that matches get style 'D'
// at the right byte ranges, non-matches stay 'A', the empty needle marks
// nothing, URLs get 'C' (plain underline) / 'E' (underline + line
// highlight) / 'F' (underline + match bg), and clearing restores 'A'.
#include "test_assert.h"
#include "ui/MatchHighlight.h"
#include "editor/Editor.h"
#include "core/SettingsProvider.h"

#include <FL/Fl.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Editor.H>

// Target CMakeLists is out of scope for this change set; include the two
// production TUs directly so these assertions exercise FindReplace/SearchCore
// rather than a reimplementation of their search semantics.
#include "../src/core/SearchCore.cpp"
#include "../src/ui/FindReplace.cpp"

int gBarH = 32;   // normally defined by ui/Layout.cpp, not linked here

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

// Editor needs a SettingsProvider for URL detection; a null provider
// means "URL detection enabled" (updateUrlHighlight only skips when a
// provider exists AND says off).
static Editor *makeEditor(const char *text) {
    auto *ed = new Editor(0, 0, 400, 200);
    auto *buf = new Fl_Text_Buffer(64);
    buf->text(text);
    ed->buffer(buf);
    return ed;
}

// FLTK's text display does NOT own the buffer assigned via buffer(), so each
// fixture must free the buffer it created. Delete the editor first (its
// destructor clears highlight_data() against the still-live buffer), then
// delete the saved buffer pointer.
static void destroyEditor(Editor *ed) {
    Fl_Text_Buffer *buf = ed->buffer();
    delete ed;
    delete buf;
}

static void test_marks_matches() {
    Editor *ed = makeEditor("cat category scatter cat");
    MatchHighlight h;
    // Match "cat" whole-text (no whole-word filter here): positions
    // 0-2, 4-6 (inside "category"), 13-15 (inside "scatter"), 21-23.
    bool applied = h.highlightAll(ed, "cat", 3, false, false);
    CHECK(applied);
    CHECK_EQ((int)h.ranges().size(), 4);
    const char *s = ed->debugStyleString();
    CHECK_EQ((int)strlen(s), 24);
    // style 'D' at every "cat" byte, 'A' elsewhere
    CHECK(s[0] == 'D' && s[1] == 'D' && s[2] == 'D');      // cat@0
    CHECK(s[3] == 'A');                                    // ' '
    CHECK(s[4] == 'D' && s[5] == 'D' && s[6] == 'D');      // cat inside category
    CHECK(s[7] == 'A');
    CHECK(s[21] == 'D' && s[22] == 'D' && s[23] == 'D');   // cat@21
    CHECK(s[10] == 'A');                                   // plain text
    destroyEditor(ed);
}

static void test_case_sensitive() {
    Editor *ed = makeEditor("Cat cat");
    MatchHighlight h;
    bool applied = h.highlightAll(ed, "cat", 3, true);   // case-sensitive
    CHECK(applied);
    CHECK_EQ((int)h.ranges().size(), 1);
    const char *s = ed->debugStyleString();
    // "Cat"@0 must NOT match (uppercase C), "cat"@4 must
    CHECK(s[0] == 'A');
    CHECK(s[4] == 'D' && s[5] == 'D' && s[6] == 'D');
    destroyEditor(ed);
}

static void test_whole_word_matches_navigation_semantics() {
    Editor *ed = makeEditor("cat category scatter cat _cat cat2");
    MatchHighlight h;
    CHECK(h.highlightAll(ed, "cat", 3, false, true));
    CHECK_EQ((int)h.ranges().size(), 2);
    CHECK(h.ranges()[0].first == 0);
    CHECK(h.ranges()[1].first == 21);
    destroyEditor(ed);
}

static void test_empty_needle_marks_nothing() {
    Editor *ed = makeEditor("hello world");
    MatchHighlight h;
    bool applied = h.highlightAll(ed, nullptr, 0, false);
    CHECK(applied);   // buffer small, highlight proceeds with no matches
    CHECK(h.ranges().empty());
    const char *s = ed->debugStyleString();
    CHECK_EQ((int)strlen(s), 11);
    for (int i = 0; i < 11; ++i) CHECK(s[i] == 'A');
    destroyEditor(ed);
}

static void test_url_styles() {
    // "https://a https://b" with the line highlight on (cursor at 0):
    // first URL gets 'E' (underline + line bg), the space 'B', and the
    // second URL (inside a match) gets 'F' (underline + match bg).
    Editor *ed = makeEditor("https://a https://b");
    ed->setLineHighlight(true);
    MatchHighlight h;
    CHECK(h.highlightAll(ed, "https://b", 9, false));
    const char *s = ed->debugStyleString();
    CHECK_EQ((int)strlen(s), 19);
    for (int i = 0; i < 9; ++i) CHECK(s[i] == 'E');
    CHECK(s[9] == 'B');                                  // space (current line)
    for (int i = 10; i < 19; ++i) CHECK(s[i] == 'F');
    destroyEditor(ed);
}

static void test_cursor_leaves_url_line_keeps_underline() {
    // Regression: after the cursor moves to a new line, the URL on the
    // line it left must keep its underline (updateLineHighlight used to
    // revert the whole old line to 'A', wiping URL styles for good).
    Editor *ed = makeEditor("https://a\nx");
    ed->setLineHighlight(true);   // full rebuild: URL on line 0 is 'E'
    const char *s = ed->debugStyleString();
    for (int i = 0; i < 9; ++i) CHECK(s[i] == 'E');
    CHECK(s[9] == 'A');   // the newline's own style
    CHECK(s[10] == 'A');  // 'x' is on line 1, not the current line
    // Move the cursor to line 1 and sync like typing Enter would.
    ed->insert_position(11);
    ed->updateLineHighlight();
    s = ed->debugStyleString();
    // URL is no longer on the current line: plain 'C' underline stays.
    for (int i = 0; i < 9; ++i) CHECK(s[i] == 'C');
    CHECK(s[9] == 'A');
    CHECK(s[10] == 'B');
    destroyEditor(ed);
}

static void test_clear_restores_styles() {
    Editor *ed = makeEditor("cat");
    MatchHighlight h;
    CHECK(h.highlightAll(ed, "cat", 3, false));
    CHECK(h.active());
    CHECK(ed->debugStyleString()[0] == 'D');
    h.clear(ed);
    CHECK(!h.active());
    CHECK(ed->debugStyleString()[0] == 'A');
    destroyEditor(ed);
}

struct EditCapture {
    int pos = -1;
    int inserted = 0;
    int deleted = 0;
};

static void captureEdit(int pos, int nInserted, int nDeleted,
                        int, const char *, void *arg)
{
    auto *capture = static_cast<EditCapture *>(arg);
    capture->pos = pos;
    capture->inserted = nInserted;
    capture->deleted = nDeleted;
}

static void test_incremental_edit_preserves_styles()
{
    {
        Editor *ed = makeEditor("https://a x");
        ed->setLineHighlight(true);
        Fl_Text_Buffer *buf = ed->buffer();
        buf->insert(8, "b", 1);
        ed->insert_position(9);
        ed->syncLineHighlightBuffer(8, 1, 0);
        const char *s = ed->debugStyleString();
        CHECK_EQ(ed->debugStyleLength(), 12);
        for (int i = 0; i < 10; ++i) CHECK(s[i] == 'E');
        CHECK(s[10] == 'B');
        destroyEditor(ed);
    }
    {
        Editor *ed = makeEditor("aa\nbb\ncc");
        ed->setLineHighlight(true);
        Fl_Text_Buffer *buf = ed->buffer();
        buf->insert(1, "X\nhttps://z", 11);
        ed->insert_position(2);
        ed->syncLineHighlightBuffer(1, 11, 0);
        CHECK_EQ(ed->debugStyleLength(), 19);
        const char *s = ed->debugStyleString();
        CHECK(s[0] == 'B' && s[1] == 'B');
        CHECK(s[2] == 'A');
        for (int i = 3; i < 12; ++i) CHECK(s[i] == 'C');
        destroyEditor(ed);
    }
    {
        Editor *ed = makeEditor("aa\nbb");
        ed->setLineHighlight(true);
        Fl_Text_Buffer *buf = ed->buffer();
        buf->remove(2, 3);
        ed->insert_position(2);
        ed->syncLineHighlightBuffer(2, 0, 1);
        CHECK_EQ(ed->debugStyleLength(), 4);
        for (int i = 0; i < 4; ++i) CHECK(ed->debugStyleString()[i] == 'B');
        destroyEditor(ed);
    }
    {
        Editor *ed = makeEditor("ab\ncd");
        ed->setLineHighlight(true);
        Fl_Text_Buffer *buf = ed->buffer();
        EditCapture capture;
        buf->add_modify_callback(captureEdit, &capture);
        buf->insert(1, "\xE4\xB8\xAD", 3);
        ed->insert_position(capture.pos + capture.inserted);
        ed->syncLineHighlightBuffer(capture.pos, capture.inserted, capture.deleted);
        CHECK_EQ(ed->debugStyleLength(), 8);
        buf->undo();
        ed->insert_position(capture.pos + capture.inserted);
        ed->syncLineHighlightBuffer(capture.pos, capture.inserted, capture.deleted);
        CHECK_EQ(ed->debugStyleLength(), 5);
        buf->redo();
        ed->insert_position(capture.pos + capture.inserted);
        ed->syncLineHighlightBuffer(capture.pos, capture.inserted, capture.deleted);
        CHECK_EQ(ed->debugStyleLength(), 8);
        buf->remove_modify_callback(captureEdit, &capture);
        destroyEditor(ed);
    }
    {
        Editor *ed = makeEditor("https://a\nx\nq");
        ed->setLineHighlight(true);
        Fl_Text_Buffer *buf = ed->buffer();
        buf->insert(12, "z", 1);
        ed->insert_position(13);
        ed->syncLineHighlightBuffer(12, 1, 0);
        const char *s = ed->debugStyleString();
        for (int i = 0; i < 9; ++i) CHECK(s[i] == 'C');
        CHECK(s[9] == 'A' && s[10] == 'A' && s[11] == 'A');
        CHECK(s[12] == 'B' && s[13] == 'B');
        destroyEditor(ed);
    }
    {
        Editor *ed = makeEditor("https://a x");
        ed->refreshUrlHighlight();
        Fl_Text_Buffer *buf = ed->buffer();
        buf->insert(8, "b", 1);
        ed->insert_position(9);
        ed->refreshUrlHighlight(8, 1, 0);
        const char *s = ed->debugStyleString();
        for (int i = 0; i < 10; ++i) CHECK(s[i] == 'C');
        CHECK(s[10] == 'A' && s[11] == 'A');
        destroyEditor(ed);
    }
}

static std::string sizedText(size_t bytes);

namespace {
class StyleTestSettings : public SettingsProvider {
public:
    bool detectUrls = true;
    bool autoIndent = false;
    int tabWidth = 4;

    int getTabWidth() const override { return tabWidth; }
    bool getAutoIndent() const override { return autoIndent; }
    bool getDetectUrls() const override { return detectUrls; }
    void getFont(int &font, int &size) const override { font = FL_COURIER; size = 12; }
    bool getHighlightCurrentLine() const override { return false; }
    bool getShowWhitespace() const override { return false; }
    bool getWrap() const override { return false; }
    bool getMultiTab() const override { return true; }
    int getLongLineMarker() const override { return 0; }
    bool getAlwaysOnTop() const override { return false; }
    bool getShowStatusbar() const override { return false; }
    bool getTrimTrailingWhitespace() const override { return false; }
    void getLang(char *buf, int len, const char *) const override {
        if (len > 0) buf[0] = '\0';
    }
    void getWindow(int &x, int &y, int &w, int &h, int &flags) const override {
        x = y = flags = 0; w = 800; h = 600;
    }
};
} // namespace

static void test_style_buffer_tracks_every_edit_path()
{
    StyleTestSettings settings;
    for (int mode = 0; mode < 2; ++mode) {
        settings.detectUrls = mode == 0;
        Editor *ed = new Editor(0, 0, 400, 200, &settings);
        Fl_Text_Buffer *buf = new Fl_Text_Buffer(64);
        buf->text("aa\nbb");
        ed->buffer(buf);
        ed->setLineHighlight(true);
        ed->setLineHighlight(false);
        CHECK_EQ(ed->debugStyleLength(), buf->length());

        for (int i = 0; i < 20; ++i) {
            const int pos = 1 + (i % 3);
            buf->insert(pos, "x", 1);
            ed->insert_position(pos + 1);
            ed->refreshUrlHighlight(pos, 1, 0);
            CHECK_EQ(ed->debugStyleLength(), buf->length());
            ed->syncLineHighlightBuffer(pos, 1, 0);
            CHECK_EQ(ed->debugStyleLength(), buf->length());
        }
        for (int i = 0; i < 10; ++i) {
            const int pos = 1;
            buf->remove(pos, pos + 1);
            ed->insert_position(pos);
            ed->refreshUrlHighlight(pos, 0, 1);
            CHECK_EQ(ed->debugStyleLength(), buf->length());
            ed->syncLineHighlightBuffer(pos, 0, 1);
            CHECK_EQ(ed->debugStyleLength(), buf->length());
        }
        destroyEditor(ed);
    }

    // Crossing the URL scan limit must not leave the pre-threshold style
    // buffer at its old length when the incremental path declines.
    Editor *ed = makeEditor(sizedText((2u << 20) - 8).c_str());
    ed->setLineHighlight(true);
    Fl_Text_Buffer *buf = ed->buffer();
    const int pos = buf->length() - 2;
    buf->insert(pos, "0123456789abcdef", 16);
    ed->insert_position(pos + 16);
    ed->syncLineHighlightBuffer(pos, 16, 0);
    CHECK_EQ(ed->debugStyleLength(), buf->length());
    destroyEditor(ed);
}

struct ShiftTabModifyCapture {
    Editor *ed = nullptr;
};

static void shiftTabModifyCallback(int pos, int nInserted, int nDeleted,
                                   int, const char *, void *arg)
{
    auto *capture = static_cast<ShiftTabModifyCapture *>(arg);
    // MainWindow::cbModify returns early during the Shift+Tab dedent loop.
    if (capture->ed->isShiftTab()) return;
    capture->ed->syncLineHighlightBuffer(pos, nInserted, nDeleted);
}

class ShiftTabTestEditor : public Editor {
public:
    using Editor::Editor;
    using Editor::handle;
};

static void test_shift_tab_clears_stale_find_all_ranges()
{
    StyleTestSettings settings;
    settings.tabWidth = 4;
    auto *ed = new ShiftTabTestEditor(0, 0, 400, 200, &settings);
    Fl_Text_Buffer *buf = new Fl_Text_Buffer(64);
    buf->text("    cat category");
    ed->buffer(buf);
    ed->setLineHighlight(true);
    MatchHighlight h;
    CHECK(h.highlightAll(ed, "cat", 3, false));
    CHECK(ed->hasMatchRanges());
    CHECK_EQ(ed->debugStyleLength(), buf->length());

    ShiftTabModifyCapture capture{ed};
    buf->add_modify_callback(shiftTabModifyCallback, &capture);
    const int savedKey = Fl::e_keysym;
    const int savedState = Fl::e_state;
    Fl::e_keysym = FL_Tab;
    Fl::e_state = FL_SHIFT;
    ed->insert_position(4);
    const int handled = ed->handle(FL_KEYBOARD);
    Fl::e_keysym = savedKey;
    Fl::e_state = savedState;
    buf->remove_modify_callback(shiftTabModifyCallback, &capture);

    CHECK_EQ(handled, 1);
    CHECK_EQ(buf->length(), 12);
    CHECK(!ed->hasMatchRanges());
    CHECK_EQ(ed->debugStyleLength(), buf->length());
    const char *s = ed->debugStyleString();
    for (int i = 0; i < buf->length(); ++i) CHECK(s[i] != 'D');
    destroyEditor(ed);
}

static void test_cursor_style_work_is_localized()
{
    Editor *ed = makeEditor(sizedText(2u << 20).c_str());
    ed->setLineHighlight(true);
    ed->insert_position(0);
    ed->updateLineHighlight();
    ed->insert_position(1 << 20);
    ed->resetDebugStyleWork();
    ed->updateLineHighlight();
    const Editor::StyleWork work = ed->debugStyleWork();
    std::fprintf(stderr, "cursor style work: fill=%llu copy=%llu scan=%llu\n",
                 work.filledBytes, work.copiedBytes, work.scannedBytes);
    CHECK(work.filledBytes + work.copiedBytes + work.scannedBytes <= 8 * 1024);
    destroyEditor(ed);
}

static FindReplace *makeFindReplace(Editor *ed, const char *find,
                                    const char *repl = "")
{
    auto *fr = new FindReplace(0, 0, 800, 64);
    fr->setEditor(ed);
    Fl_Input *inputs[2] = { nullptr, nullptr };
    int n = 0;
    for (int i = 0; i < fr->children() && n < 2; ++i) {
        if (auto *in = dynamic_cast<Fl_Input *>(fr->child(i)))
            if (!dynamic_cast<CenteredOutput *>(in))
                inputs[n++] = in;
    }
    CHECK_EQ(n, 2);
    inputs[0]->value(find);
    inputs[1]->value(repl);
    return fr;
}

// P1: replaceAll must use the same Unicode case folding as findNext /
// countMatches / highlightAll (FLTK fl_tolower), not the ASCII-only raw scan.
static void test_replace_all_matches_unicode_case_folding()
{
    {
        Editor *ed = makeEditor("caf\xC3\x89 caf\xC3\xA9");
        MatchHighlight h;
        CHECK(h.highlightAll(ed, "caf\xC3\xA9", 5, false, false));
        CHECK_EQ((int)h.ranges().size(), 2);
        h.clear(ed);
        FindReplace *fr = makeFindReplace(ed, "caf\xC3\xA9", "X");
        fr->replaceAll();
        CHECK_EQ(std::string(ed->buffer()->text()), std::string("X X"));
        delete fr;
        destroyEditor(ed);
    }
    {
        Editor *ed = makeEditor("\xD0\x9F\xD0\xA0\xD0\x98\xD0\x92\xD0\x95\xD0\xA2"
                                " \xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82");
        const char *needle = "\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2\xD0\xB5\xD1\x82";
        MatchHighlight h;
        CHECK(h.highlightAll(ed, needle, (int)std::strlen(needle), false, false));
        CHECK_EQ((int)h.ranges().size(), 2);
        h.clear(ed);
        FindReplace *fr = makeFindReplace(ed, needle, "X");
        fr->replaceAll();
        CHECK_EQ(std::string(ed->buffer()->text()), std::string("X X"));
        delete fr;
        destroyEditor(ed);
    }
}

// P2: findPrev leaves cursor at the match start with the match selected;
// the following findNext must advance from the selection end, not re-match it.
static void test_prev_then_next_advances_past_current_match()
{
    Editor *ed = makeEditor("cat dog cat bird cat");
    FindReplace *fr = makeFindReplace(ed, "cat");
    ed->insert_position(5);
    fr->findPrev();
    int s = -1, e = -1;
    CHECK(ed->buffer()->selection_position(&s, &e));
    CHECK_EQ(s, 0);
    CHECK_EQ(e, 3);
    CHECK_EQ(ed->insert_position(), 0);
    fr->findNext();
    CHECK(ed->buffer()->selection_position(&s, &e));
    CHECK_EQ(s, 8);
    CHECK_EQ(e, 11);
    delete fr;
    destroyEditor(ed);
}

static std::string sizedText(size_t bytes)
{
    std::string out;
    out.reserve(bytes);
    const std::string line(63, 'x');
    while (out.size() < bytes) {
        out += line;
        out += '\n';
    }
    out.resize(bytes);
    return out;
}

static void test_edit_style_work_is_localized()
{
    const size_t sizes[] = {1u << 20, (2u << 20) + 1, 16u << 20};
    std::vector<double> perEdit;
    for (size_t bytes : sizes) {
        Editor *ed = makeEditor(sizedText(bytes).c_str());
        ed->setLineHighlight(true);
        Fl_Text_Buffer *buf = ed->buffer();
        const int pos = static_cast<int>(bytes / 2);
        buf->insert(pos, "q", 1);
        ed->insert_position(pos + 1);
        ed->syncLineHighlightBuffer(pos, 1, 0);
        buf->remove(pos, pos + 1);
        ed->insert_position(pos);
        ed->syncLineHighlightBuffer(pos, 0, 1);

        ed->resetDebugStyleWork();
        std::vector<double> elapsed;
        elapsed.reserve(100);
        for (int i = 0; i < 100; ++i) {
            const auto begin = std::chrono::steady_clock::now();
            buf->insert(pos, "q", 1);
            ed->insert_position(pos + 1);
            ed->syncLineHighlightBuffer(pos, 1, 0);
            buf->remove(pos, pos + 1);
            ed->insert_position(pos);
            ed->syncLineHighlightBuffer(pos, 0, 1);
            const auto end = std::chrono::steady_clock::now();
            elapsed.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
        }
        const Editor::StyleWork work = ed->debugStyleWork();
        const unsigned long long total = work.filledBytes + work.copiedBytes + work.scannedBytes;
        const unsigned long long budget = 200ull * (4ull * 1024 + 4ull * 64);
        std::fprintf(stderr, "style work %zu MiB: fill=%llu copy=%llu scan=%llu\n",
                     bytes >> 20, work.filledBytes, work.copiedBytes, work.scannedBytes);
        CHECK(ed->debugStyleLength() == static_cast<int>(bytes));
        CHECK(total <= budget);
        std::sort(elapsed.begin(), elapsed.end());
        perEdit.push_back(elapsed[94]);
        std::fprintf(stderr, "style p95 %zu MiB: %.3f ms\n",
                     bytes >> 20, elapsed[94]);
        destroyEditor(ed);
    }
    CHECK(perEdit[2] <= perEdit[0] * 1.5 + 1.0);
    CHECK(perEdit[2] <= 16.0);
}

int main() {
    test_marks_matches();
    test_case_sensitive();
    test_whole_word_matches_navigation_semantics();
    test_empty_needle_marks_nothing();
    test_url_styles();
    test_cursor_leaves_url_line_keeps_underline();
    test_clear_restores_styles();
    test_incremental_edit_preserves_styles();
    test_style_buffer_tracks_every_edit_path();
    test_shift_tab_clears_stale_find_all_ranges();
    test_cursor_style_work_is_localized();
    test_edit_style_work_is_localized();
    test_replace_all_matches_unicode_case_folding();
    test_prev_then_next_advances_past_current_match();
    int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n",
                 test::checkCount(), fails);
    return fails ? 1 : 0;
}
