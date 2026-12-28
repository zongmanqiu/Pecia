// FLTK scroll hot-path caches (Pecia P0).
// Locks the contract: cached row widths equal the native measurement, cache
// hits avoid recomputation, edits/font/style/tab changes invalidate correctly,
// and continuous-wrap line counts are not recomputed on pure vertical scroll.
#include "test_assert.h"

#include <FL/Fl.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Text_Display.H>

#include <climits>
#include <cstring>
#include <string>
#include <vector>

class TestDisplay : public Fl_Text_Display {
public:
    TestDisplay() : Fl_Text_Display(0, 0, 640, 360) {}

    int rawRowWidth(int row) const {
        const int len = vline_length(row);
        const int start = mLineStarts[row];
        if (start < 0 || len == 0) return 0;
        return handle_vline(GET_WIDTH, start, len, 0, 0, 0, 0, 0, 0);
    }
    int cachedWidth(int row) const { return measure_vline(row); }
    int longestWidth() const { return longest_vline(); }
    int rows() const { return mNVisibleLines; }
    int topLine() const { return mTopLineNum; }
    int wrappedLineCount() const { return mNBufferLines; }
    int preciseWrappedCount() const {
        int retPos = 0, retLines = 0, retLineStart = 0, retLineEnd = 0;
        wrapped_line_counter(buffer(), 0, buffer()->length(), INT_MAX, true, 0,
                             &retPos, &retLines, &retLineStart, &retLineEnd);
        return retLines;
    }
    unsigned long long computes() const { return mPeciaWidthComputeCount; }
    unsigned long long hits() const { return mPeciaWidthCacheHitCount; }
    unsigned long long asciiFast() const { return mPeciaAsciiFastCount; }
    unsigned long long rawRecomputes() const { return mPeciaRawLineCountRecomputeCount; }
    unsigned long long wrapRecomputes() const { return mPeciaWrapLayoutRecomputeCount; }
    int indexedLineStart(int line) const {
        int offset = -1;
        return peciaLineStartFromIndex(line, offset) ? offset : -1;
    }
    bool indexValid() const { return mPeciaLineIndexValid; }
    unsigned long long indexBuilds() const { return mPeciaLineIndexBuildCount; }
    unsigned long long indexUpdates() const { return mPeciaLineIndexUpdateCount; }
    unsigned long long indexLookups() const { return mPeciaLineIndexLookupCount; }
    unsigned long long wrapIndexBuilds() const { return mPeciaWrapIndexBuildCount; }
    unsigned long long wrapIndexLookups() const { return mPeciaWrapIndexLookupCount; }
    int lineCountForTest() const { return mNBufferLines + 1; }
    int firstChar() const { return mFirstChar; }
    int lineStart(int row) const { return mLineStarts[row]; }
    bool seesEnd(int pos) const { int x = 0, y = 0; return position_to_xy(pos, &x, &y) == 1; }
    void resetStats() {
        mPeciaWidthComputeCount = 0;
        mPeciaWidthCacheHitCount = 0;
        mPeciaAsciiFastCount = 0;
    }
};

static std::string manyLines(int count, int extra)
{
    std::string out;
    for (int i = 0; i < count; ++i) {
        out += "Line " + std::to_string(i) + ": The quick brown fox jumps over the lazy dog";
        out.append(static_cast<size_t>(extra + (i % 7) * 3), ' ');
        out += "\t0123456789 abcdefghijklmnopqrstuvwxyz\n";
    }
    return out;
}

static void test_ascii_mono_matches_native_and_caches()
{
    const std::string text = manyLines(80, 0);
    Fl_Text_Buffer buf;
    TestDisplay d;
    d.textfont(FL_COURIER);
    d.textsize(14);
    buf.text(text.c_str());
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_NONE, 0);
    d.recalc_display();

    const int rows = d.rows();
    CHECK(rows > 5);
    CHECK_EQ(d.topLine(), 1);

    // Force a fresh width generation, then verify the first pass measures every
    // visible row once and uses the ASCII monospace fast path for all of them.
    d.textsize(14);
    d.resetStats();
    for (int r = 0; r < rows; ++r) {
        CHECK_EQ(d.cachedWidth(r), d.rawRowWidth(r));
    }
    CHECK_EQ(d.computes(), static_cast<unsigned long long>(rows));
    CHECK_EQ(d.asciiFast(), static_cast<unsigned long long>(rows));
    CHECK_EQ(d.hits(), 0ULL);

    // Second pass is all cache hits; no GDI measurement, no computation.
    d.resetStats();
    for (int r = 0; r < rows; ++r) {
        CHECK_EQ(d.cachedWidth(r), d.rawRowWidth(r));
    }
    CHECK_EQ(d.computes(), 0ULL);
    CHECK_EQ(d.hits(), static_cast<unsigned long long>(rows));

    // longest_vline() is cached for the current visible generation too.
    d.resetStats();
    const int l1 = d.longestWidth();
    const int l2 = d.longestWidth();
    CHECK(l1 > 0);
    CHECK_EQ(l1, l2);
    CHECK_EQ(d.computes(), 0ULL);
    CHECK_EQ(d.hits(), static_cast<unsigned long long>(rows));
}

static void test_vertical_scroll_reuses_overlapping_rows()
{
    const std::string text = manyLines(240, 0);
    Fl_Text_Buffer buf;
    TestDisplay d;
    d.textfont(FL_COURIER);
    d.textsize(14);
    buf.text(text.c_str());
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_NONE, 0);
    d.recalc_display();

    const int rows = d.rows();
    CHECK(rows > 5);
    CHECK_EQ(d.topLine(), 1);
    d.textsize(14);
    d.recalc_display();
    d.resetStats();

    d.scroll(d.topLine() + 3, 0);
    d.recalc_display();
    CHECK_EQ(d.topLine(), 4);
    // Only the 3 newly exposed rows need measurement; every surviving row hits.
    CHECK_EQ(d.computes(), 3ULL);
    CHECK(d.hits() >= static_cast<unsigned long long>(rows - 3));
    for (int r = 0; r < rows; ++r)
        CHECK_EQ(d.cachedWidth(r), d.rawRowWidth(r));
}

static void test_edit_invalidates_row_widths()
{
    Fl_Text_Buffer buf;
    TestDisplay d;
    d.textfont(FL_COURIER);
    d.textsize(14);
    buf.text("short line\nsecond line\nthird line\n");
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_NONE, 0);
    d.recalc_display();

    d.textsize(14);
    d.resetStats();
    const int before = d.cachedWidth(0);
    CHECK_EQ(d.computes(), 1ULL);

    // Inserting text fires the buffer modify callback -> widths invalidated.
    const std::string longer(60, 'W');
    buf.insert(0, longer.c_str());
    d.resetStats();
    const int after = d.cachedWidth(0);
    CHECK(after > before);
    CHECK_EQ(after, d.rawRowWidth(0));
    CHECK_EQ(d.computes(), 1ULL);
    CHECK_EQ(d.asciiFast(), 1ULL);
}

static void test_font_style_and_tab_changes_invalidate()
{
    Fl_Text_Buffer buf;
    Fl_Text_Buffer styleBuf;
    TestDisplay d;
    d.textfont(FL_COURIER);
    d.textsize(14);
    buf.text("abc\tdef ghi");
    styleBuf.text("AAAAAAAAAAA");   // same byte length as "abc\tdef ghi" (11)
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_NONE, 0);
    d.recalc_display();

    Fl_Text_Display::Style_Table_Entry smallTable[1];
    smallTable[0].color = FL_BLACK;
    smallTable[0].font = FL_COURIER;
    smallTable[0].size = 14;
    smallTable[0].attr = 0;
    smallTable[0].bgcolor = FL_WHITE;
    d.highlight_data(&styleBuf, smallTable, 1, 'A', nullptr, nullptr);
    d.resetStats();
    d.recalc_display();
    const int wSmall = d.cachedWidth(0);
    CHECK_EQ(wSmall, d.rawRowWidth(0));
    CHECK(d.computes() > 0ULL);
    CHECK(d.asciiFast() > 0ULL);

    // Style table font-size change through highlight_data() must invalidate.
    Fl_Text_Display::Style_Table_Entry largeTable[1] = { smallTable[0] };
    largeTable[0].size = 28;
    d.highlight_data(&styleBuf, largeTable, 1, 'A', nullptr, nullptr);
    d.resetStats();
    const int wLarge = d.cachedWidth(0);
    CHECK(wLarge > wSmall);
    CHECK_EQ(wLarge, d.rawRowWidth(0));
    CHECK_EQ(d.computes(), 1ULL);
    CHECK_EQ(d.asciiFast(), 1ULL);

    // Direct textsize change must invalidate the row cache as well (the active
    // style table still decides the glyph size, so check the miss counter).
    d.textsize(20);
    d.resetStats();
    const int w20 = d.cachedWidth(0);
    CHECK_EQ(w20, d.rawRowWidth(0));
    CHECK_EQ(d.computes(), 1ULL);

    // Tab distance is part of the width key; changing it invalidates rows.
    const int beforeTab = d.cachedWidth(0);
    buf.tab_distance(16);
    d.resetStats();
    const int afterTab = d.cachedWidth(0);
    CHECK(afterTab != beforeTab);
    CHECK_EQ(afterTab, d.rawRowWidth(0));
    CHECK_EQ(d.computes(), 1ULL);
}

static void test_wrap_counts_are_cached_across_vertical_scroll()
{
    Fl_Text_Buffer buf;
    TestDisplay d;
    d.textfont(FL_COURIER);
    d.textsize(14);
    const std::string text = manyLines(160, 20);
    buf.text(text.c_str());
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);
    d.recalc_display();

    CHECK(d.wrappedLineCount() > 160);   // really wrapped into multiple display rows
    const unsigned long long raw0 = d.rawRecomputes();
    const unsigned long long wrap0 = d.wrapRecomputes();
    CHECK(raw0 > 0);
    CHECK(wrap0 > 0);

    // Pure vertical scrolling keeps width/text/font unchanged: no full-buffer
    // physical line count, no whole-buffer wrapped-line recount.
    d.scroll(d.topLine() + 5, 0);
    d.recalc_display();
    CHECK_EQ(d.rawRecomputes(), raw0);
    CHECK_EQ(d.wrapRecomputes(), wrap0);

    // V-55: a text edit marks the wrapped line count dirty so the next
    // recalc_display() recomputes mNBufferLines once with count_lines(),
    // clearing CJK incremental drift. Pure scrolling after it still does none.
    buf.insert(0, "x");
    d.recalc_display();
    CHECK_EQ(d.rawRecomputes(), raw0 + 1);
    CHECK_EQ(d.wrapRecomputes(), wrap0 + 1);
    const unsigned long long wrap1 = d.wrapRecomputes();
    d.scroll(d.topLine() + 5, 0);
    d.recalc_display();
    CHECK_EQ(d.wrapRecomputes(), wrap1);

    // A real width change must still rewrap exactly once (or once per width pass).
    d.resize(0, 0, 420, 360);
    d.recalc_display();
    CHECK(d.wrapRecomputes() > wrap0);
    CHECK_EQ(d.rawRecomputes(), raw0 + 1);
}

static unsigned int nextRand(unsigned int &state)
{
    state = state * 1664525u + 1013904223u;
    return state;
}

static void checkIndexAgainstBuffer(const TestDisplay &d, Fl_Text_Buffer &buf)
{
    // mNBufferLines is newline count; valid line starts are 1..count+1.
    // Overscroll clamps into blank rows: FLTK skip_lines returns buffer end.
    const int lines = d.lineCountForTest() + 3;
    for (int line = 1; line <= lines; ++line) {
        const int expected = buf.skip_lines(0, line - 1);
        const int actual = d.indexedLineStart(line);
        CHECK_EQ(actual, expected);
        if (actual != expected) return;   // one mismatch is enough per pass
    }
}

static void test_sparse_line_index_matches_buffer_across_edits()
{
    std::string doc;
    unsigned int seed = 0x51C0A7u;
    for (int i = 0; i < 420; ++i) {
        if ((i % 11) == 0) doc += "\r\n";
        else if ((i % 7) == 0) doc += "\n";
        doc += "line " + std::to_string(i) + " abcdefghijklmnopqrstuvwxyz";
        if ((i % 5) == 0) doc += " 中文😀";
        if ((i % 3) == 0) doc += "\r";   // CR inside a line is ordinary content for FLTK
        if ((i % 9) == 0) doc += "\n\n";
        doc += "\n";
    }
    Fl_Text_Buffer buf;
    TestDisplay d;
    d.textfont(FL_COURIER);
    d.textsize(14);
    buf.text(doc.c_str());
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_NONE, 0);
    d.recalc_display();

    CHECK(d.indexedLineStart(1) == 0);
    CHECK(d.indexValid());
    const unsigned long long builds0 = d.indexBuilds();
    CHECK_EQ(builds0, 1ULL);
    checkIndexAgainstBuffer(d, buf);

    static const char *const pieces[] = {
        "x", "\n", "\r\n", "\r", "中文", "😀", "\nline\n", "  words  ",
        "\n\n\n", "a\tb"
    };
    for (int step = 0; step < 100; ++step) {
        const int len = buf.length();
        const unsigned int r = nextRand(seed);
        const int op = static_cast<int>(r % 3u);
        const char *piece = pieces[nextRand(seed) % (sizeof(pieces) / sizeof(pieces[0]))];
        if (op == 0 || len == 0) {
            const int pos = static_cast<int>(nextRand(seed) % static_cast<unsigned int>(len + 1));
            buf.insert(pos, piece);
        } else {
            const int start = static_cast<int>(nextRand(seed) % static_cast<unsigned int>(len));
            const int span = 1 + static_cast<int>(nextRand(seed) % static_cast<unsigned int>(len - start));
            const int end = start + span;
            if (op == 1) buf.replace(start, end, "");
            else buf.replace(start, end, piece);
        }
        CHECK(d.indexValid());
        CHECK_EQ(d.indexBuilds(), builds0);   // incremental, never rebuilt on edits
        checkIndexAgainstBuffer(d, buf);
    }
    CHECK(d.indexUpdates() >= 100ULL - 1);   // all edits updated index (at least one per op)
    CHECK(d.indexLookups() > 1000ULL);

    // Undo/redo paths also flow through buffer modify callbacks.
    int undone = 0;
    while (buf.can_undo() && undone < 12) {
        CHECK(buf.undo() != 0);
        ++undone;
        CHECK(d.indexValid());
        CHECK_EQ(d.indexBuilds(), builds0);
        checkIndexAgainstBuffer(d, buf);
    }
    int redone = 0;
    while (buf.can_redo() && redone < 8) {
        CHECK(buf.redo() != 0);
        ++redone;
        CHECK(d.indexValid());
        CHECK_EQ(d.indexBuilds(), builds0);
        checkIndexAgainstBuffer(d, buf);
    }
    CHECK(undone > 0);
    CHECK(redone > 0);
}

static void checkWrapRowsAgainstLayout(TestDisplay &d)
{
    const int rows = d.lineCountForTest() + 3;
    for (int row = 1; row <= rows; ++row) {
        const int expected = d.skip_lines(0, row - 1, true);
        const int actual = d.indexedLineStart(row);
        CHECK_EQ(actual, expected);
        if (actual != expected) return;
    }
}

static void test_wrap_display_row_index_matches_layout_and_invalidates()
{
    Fl_Text_Buffer buf;
    TestDisplay d;
    d.textfont(FL_COURIER);
    d.textsize(14);
    const std::string text = manyLines(120, 20);
    buf.text(text.c_str());
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);
    d.recalc_display();

    CHECK(d.indexedLineStart(1) == 0);
    CHECK_EQ(d.wrapIndexBuilds(), 1ULL);
    CHECK(d.wrapIndexLookups() > 0ULL);
    checkWrapRowsAgainstLayout(d);
    CHECK_EQ(d.wrapIndexBuilds(), 1ULL);   // pure lookups reuse checkpoints

    // V-60: an edit invalidates the wrapped-row index; the next lookup rebuilds
    // it on demand (bounded by target line) and rows match the wrap layout.
    // Do not assert a fixed build count: that used to lock in full rebuilds.
    unsigned long long builds = d.wrapIndexBuilds();
    buf.insert(0, "edited\nline ");
    d.recalc_display();
    d.indexedLineStart(1);
    CHECK(d.wrapIndexBuilds() > builds);
    checkWrapRowsAgainstLayout(d);

    // Width change invalidates too and rebuilt rows match FLTK's wrap layout.
    builds = d.wrapIndexBuilds();
    d.resize(0, 0, 420, 360);
    d.recalc_display();
    d.indexedLineStart(1);
    CHECK(d.wrapIndexBuilds() > builds);
    checkWrapRowsAgainstLayout(d);

    // Font/style-table changes also invalidate through the layout caches.
    builds = d.wrapIndexBuilds();
    d.textsize(16);
    d.recalc_display();
    d.indexedLineStart(1);
    CHECK(d.wrapIndexBuilds() > builds);
    checkWrapRowsAgainstLayout(d);
}

// V-55: editing a CJK wrapped document must not let mNBufferLines drift
// away from count_lines() across keystrokes, and scrolling to the bottom
// must reach the document end. Pure scrolling still does zero recomputes.
static void test_cjk_wrap_edit_keeps_line_count_drift_free()
{
    Fl_Text_Buffer buf;
    TestDisplay d;
    d.textfont(FL_COURIER);
    d.textsize(14);
    std::string text;
    for (int i = 0; i < 160; ++i)
        text += "中文测试，标点与英文 mixed words 一起折行显示，保证宽度足够触发多行 " + std::to_string(i) + "\n";
    buf.text(text.c_str());
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);
    d.recalc_display();

    const unsigned long long recomputesBefore = d.wrapRecomputes();
    for (int s = 0; s < 20; ++s) {
        d.scroll(s * 3, 0);
        d.recalc_display();
    }
    CHECK_EQ(d.wrapRecomputes(), recomputesBefore);   // pure scroll: 0 recomputes

    for (int step = 0; step < 120; ++step) {
        const int pos = (step * 97) % buf.length();
        if (step % 3 == 0 && pos + 6 <= buf.length())
            buf.remove(pos, pos + 6);
        else
            buf.insert(pos, "中文测试，");
        d.recalc_display();
        if (step % 10 == 9) {
            const int expected = d.count_lines(0, buf.length(), true);
            const int diff = d.wrappedLineCount() - expected;
            CHECK(diff <= 3 && diff >= -3);
        }
    }
    d.scroll(999999, 0);
    d.recalc_display();
    CHECK(d.seesEnd(buf.length()));
}

// V-55 二次缺陷: >16 KB 的折行缓冲在脏标记后不得用 estimate_lines() 估算
// mNBufferLines; CJK/CRLF/Tab 混排编辑后估算行数少于真实折行数, 滚到底时
// 文档末尾不可见。纯滚动仍不得触发重算。
static void test_large_cjk_wrap_edit_reaches_end()
{
    Fl_Text_Buffer buf;
    TestDisplay d;
    d.textfont(FL_COURIER);
    d.textsize(14);
    d.resize(0, 0, 200, 360);
    std::string text;
    for (int i = 0; i < 600; ++i) {
        std::string line = "\t中文测试，标点与英文\t mixed";
        while (line.size() < 32) line += "\xE4\xB8\xAD";
        line += "\r\n";
        text += line;
    }
    buf.text(text.c_str());
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_AT_BOUNDS, 0);
    d.recalc_display();
    CHECK(buf.length() > 16384);

    const unsigned long long wrap0 = d.wrapRecomputes();
    d.scroll(d.topLine() + 5, 0);
    d.recalc_display();
    CHECK_EQ(d.wrapRecomputes(), wrap0);   // pure scroll: 0 recomputes

    for (int s = 0; s < 30; ++s) {
        int pos = (s * 613) % buf.length();
        while (pos > 0 && (buf.byte_at(pos) & 0xC0) == 0x80) --pos;
        buf.insert(pos, s % 3 ? "中文" : "X");
        d.recalc_display();
    }
    CHECK_EQ(d.wrappedLineCount(), d.preciseWrappedCount());
    d.scroll(999999, 0);
    d.recalc_display();
    CHECK(d.seesEnd(buf.length()));
}

// V-58: deleting the newline right before a physical-line checkpoint must
// drop that checkpoint instead of keeping a mid-line offset forever.
static void test_checkpoint_merge_newline_boundary()
{
    Fl_Text_Buffer buf;
    TestDisplay d;
    d.textfont(FL_COURIER);
    d.textsize(14);
    std::string text;
    for (int i = 0; i < 600; ++i)
        text += "LINE_" + std::to_string(i) + "_xxxxxxxxxxx\n";
    buf.text(text.c_str());
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_NONE, 0);
    d.recalc_display();

    const int cpOff = d.indexedLineStart(257);
    if (cpOff > 0 && cpOff <= buf.length()) {
        buf.remove(cpOff - 1, cpOff);   // merge line 257 into 256
        d.recalc_display();
        d.scroll(256, 0);
        d.recalc_display();
        CHECK_EQ(d.topLine(), 256);
        const int start = d.firstChar();
        CHECK(start == 0 || buf.byte_at(start - 1) == '\n');
        CHECK_EQ(d.lineStart(0), start);
    }
}

// V-59: small 1-line scrolls must reuse mLineStarts[] instead of consulting
// the checkpoint index on every event.
static void test_small_scroll_skips_checkpoint_index()
{
    Fl_Text_Buffer buf;
    TestDisplay d;
    d.textfont(FL_COURIER);
    d.textsize(14);
    buf.text(manyLines(240, 0).c_str());
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_NONE, 0);
    d.recalc_display();
    d.scroll(100, 0);
    d.recalc_display();

    const unsigned long long before = d.indexLookups();
    for (int s = 0; s < 10; ++s) {
        d.scroll(d.topLine() + 1, 0);
        d.recalc_display();
    }
    CHECK_EQ(d.indexLookups(), before);
}

// V-62: fonts whose native string_width gives CR one cell (Cascadia Mono)
// must not use the ASCII fast path that skips CR, or CRLF width is 1 cell short.
static void test_crlf_matches_native_when_cr_has_width()
{
    const int numFonts = static_cast<int>(Fl::set_fonts(nullptr));
    int cascadia = 0;
    for (int i = 0; i < numFonts; ++i) {
        const char *name = Fl::get_font_name(i);
        if (name && std::strcmp(name, "Cascadia Mono") == 0) { cascadia = i; break; }
    }
    if (!cascadia) return;   // font not installed on this machine
    Fl_Text_Buffer buf;
    TestDisplay d;
    d.textfont(cascadia);
    d.textsize(14);
    std::string text;
    for (int i = 0; i < 100; ++i) text += "abcdefghij\r\n";
    buf.text(text.c_str());
    d.buffer(&buf);
    d.wrap_mode(Fl_Text_Display::WRAP_NONE, 0);
    d.recalc_display();
    for (int r = 0; r < d.rows(); ++r)
        CHECK_EQ(d.cachedWidth(r), d.rawRowWidth(r));
}

int main()
{
    test_ascii_mono_matches_native_and_caches();
    test_vertical_scroll_reuses_overlapping_rows();
    test_edit_invalidates_row_widths();
    test_font_style_and_tab_changes_invalidate();
    test_wrap_counts_are_cached_across_vertical_scroll();
    test_sparse_line_index_matches_buffer_across_edits();
    test_wrap_display_row_index_matches_layout_and_invalidates();
    test_cjk_wrap_edit_keeps_line_count_drift_free();
    test_large_cjk_wrap_edit_reaches_end();
    test_checkpoint_merge_newline_boundary();
    test_small_scroll_skips_checkpoint_index();
    test_crlf_matches_native_when_cr_has_width();

    const int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n", test::checkCount(), fails);
    return fails ? 1 : 0;
}
