// Space-symbol layout contract.
//
// The old implementation asked FLTK for position_to_xy() once per visible
// space. In an unwrapped long physical row every call re-measured the prefix
// from the row start, so a row with S spaces and length L cost O(S * L).
// The layout helper must instead walk each display row once, measure each
// visible byte a bounded number of times, and still emit the exact visible
// space cells (including proportional/style widths and tabs).
#include "test_assert.h"
#include "editor/SpaceSymbolLayout.h"

#include <string>
#include <vector>

namespace {

struct Dot {
    int    offset;   // byte offset inside the display row
    double x;        // left edge in row-local pixels
    double width;    // advance of the space glyph
};

// Every callback slice must start on a code-point boundary and end after a
// complete code point; a partial UTF-8 sequence would make GDI measurement
// meaningless (and can crash it on some fonts).
static int countCodepoints(const char *s, int len)
{
    int i = 0;
    int count = 0;
    while (i < len) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        int n = 0;
        if (c < 0x80) n = 1;
        else if ((c & 0xE0) == 0xC0) n = 2;
        else if ((c & 0xF0) == 0xE0) n = 3;
        else if ((c & 0xF8) == 0xF0) n = 4;
        if (n <= 0 || i + n > len) return -1;
        for (int k = 1; k < n; ++k)
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80)
                return -1;
        i += n;
        ++count;
    }
    return count;
}

static std::string repeatUnit(const char *unit, size_t unitLen, int times)
{
    std::string out;
    out.reserve(unitLen * static_cast<size_t>(times));
    for (int i = 0; i < times; ++i) out.append(unit, unitLen);
    return out;
}

// Left viewport: stop at the right edge. A 200,000-byte row with 25,000
// spaces must measure only the ~10 spaces that are actually visible.
static void test_left_view_measures_only_visible_prefix()
{
    const std::string text = repeatUnit("abcdefg ", 8, 25000);
    CHECK_EQ(text.size(), static_cast<size_t>(200000));

    long long measured = 0;
    int calls = 0;
    std::vector<Dot> dots;
    space_symbol_layout::forEachVisibleSpace(
        text.data(), static_cast<int>(text.size()), 0.0, 80.0, 8.0,
        [](int) { return 'A'; },
        [&](const char *s, int len, int style) {
            ++calls;
            measured += len;
            CHECK_EQ(style, 'A');
            CHECK_EQ(countCodepoints(s, len), len);   // ASCII: 1 byte == 1 unit
            return static_cast<double>(len);           // 1 px per ASCII byte
        },
        [&](int offset, double x, double width) {
            dots.push_back({ offset, x, width });
        });

    CHECK_EQ(dots.size(), static_cast<size_t>(10));
    for (int i = 0; i < 10 && i < static_cast<int>(dots.size()); ++i) {
        CHECK_EQ(dots[i].offset, 7 + i * 8);
        CHECK_EQ(dots[i].x, static_cast<double>(7 + i * 8));
        CHECK_EQ(dots[i].width, 1.0);
    }
    CHECK(measured <= 160);   // visible bytes only; old per-space prefix scan measured billions
    CHECK(calls <= 32);
}

// Right-scrolled viewport: reach it with one whole-run measurement plus a
// logarithmic binary search, not by re-measuring a prefix for every space.
static void test_right_scrolled_view_is_logarithmic_not_quadratic()
{
    const std::string text = repeatUnit("abcdefg ", 8, 25000);
    long long measured = 0;
    int calls = 0;
    std::vector<Dot> dots;
    space_symbol_layout::forEachVisibleSpace(
        text.data(), static_cast<int>(text.size()), 100000.0, 100080.0, 8.0,
        [](int) { return 'A'; },
        [&](const char *s, int len, int) {
            ++calls;
            measured += len;
            CHECK_EQ(countCodepoints(s, len), len);
            return static_cast<double>(len);
        },
        [&](int offset, double x, double width) {
            dots.push_back({ offset, x, width });
        });

    CHECK_EQ(dots.size(), static_cast<size_t>(10));
    for (int i = 0; i < 10 && i < static_cast<int>(dots.size()); ++i) {
        CHECK_EQ(dots[i].offset, 100007 + i * 8);
        CHECK_EQ(dots[i].x, static_cast<double>(100007 + i * 8));
        CHECK_EQ(dots[i].width, 1.0);
    }
    // O(L log L) bytes measured; a per-space prefix scan at this offset is > 10^10 bytes.
    CHECK(measured <= static_cast<long long>(text.size()) * 16);
    CHECK(measured > 0);
    CHECK(calls <= 64);
}

// Style runs can use different fonts/widths; each cell must be positioned
// with the width of its own style, and style boundaries must not reset x.
static void test_style_widths_accumulate_across_runs()
{
    const char *text = "ab cd ef";
    const int len = 8;
    std::vector<Dot> dots;
    space_symbol_layout::forEachVisibleSpace(
        text, len, 0.0, 1000.0, 8.0,
        [](int i) { return i < 5 ? 'A' : 'B'; },
        [](const char *s, int n, int style) {
            CHECK_EQ(countCodepoints(s, n), n);
            return static_cast<double>(n) * (style == 'B' ? 20.0 : 10.0);
        },
        [&](int offset, double x, double width) {
            dots.push_back({ offset, x, width });
        });

    CHECK_EQ(dots.size(), static_cast<size_t>(2));
    if (dots.size() == 2) {
        CHECK_EQ(dots[0].offset, 2);
        CHECK_EQ(dots[0].x, 20.0);
        CHECK_EQ(dots[0].width, 10.0);
        CHECK_EQ(dots[1].offset, 5);
        CHECK_EQ(dots[1].x, 50.0);
        CHECK_EQ(dots[1].width, 20.0);
    }
}

// Literal tabs in loaded files are rendered on FLTK's tab stops; dots after
// them must use that same x coordinate instead of a plain glyph advance.
static void test_tab_stops_match_fltk_advance()
{
    const char *text = "a\tb c\td  e";
    const int len = 10;
    std::vector<Dot> dots;
    space_symbol_layout::forEachVisibleSpace(
        text, len, 0.0, 100.0, 8.0,
        [](int) { return 'A'; },
        [](const char *s, int n, int) {
            CHECK_EQ(countCodepoints(s, n), n);
            return static_cast<double>(n);
        },
        [&](int offset, double x, double width) {
            dots.push_back({ offset, x, width });
        });

    CHECK_EQ(dots.size(), static_cast<size_t>(3));
    if (dots.size() == 3) {
        CHECK_EQ(dots[0].offset, 3);
        CHECK_EQ(dots[0].x, 9.0);
        CHECK_EQ(dots[0].width, 1.0);
        CHECK_EQ(dots[1].offset, 7);
        CHECK_EQ(dots[1].x, 17.0);
        CHECK_EQ(dots[1].width, 1.0);
        CHECK_EQ(dots[2].offset, 8);
        CHECK_EQ(dots[2].x, 18.0);
        CHECK_EQ(dots[2].width, 1.0);
    }
}

// Binary search into a far-right viewport must only measure complete UTF-8
// code points. countCodepoints() inside the measure callback asserts that.
static void test_utf8_binary_search_never_splits_codepoints()
{
    const char unit[] = "a\xE4\xB8\xAD\xF0\x9F\x98\x80 ";   // a + CJK + emoji + space (9 bytes)
    CHECK_EQ(sizeof(unit) - 1, static_cast<size_t>(9));
    const std::string text = repeatUnit(unit, 9, 5000);
    CHECK_EQ(text.size(), static_cast<size_t>(45000));

    std::vector<Dot> dots;
    long long measured = 0;
    space_symbol_layout::forEachVisibleSpace(
        text.data(), static_cast<int>(text.size()), 24000.0, 24012.0, 8.0,
        [](int) { return 'A'; },
        [&](const char *s, int len, int) {
            measured += len;
            CHECK(countCodepoints(s, len) > 0);
            // Width model: ASCII 1px, 3-byte CJK 2px, 4-byte emoji 2px.
            double w = 0.0;
            for (int i = 0; i < len; ) {
                const unsigned char c = static_cast<unsigned char>(s[i]);
                if (c < 0x80) { w += 1.0; ++i; }
                else if ((c & 0xF0) == 0xE0) { w += 2.0; i += 3; }
                else if ((c & 0xF8) == 0xF0) { w += 2.0; i += 4; }
                else { CHECK(false); break; }
            }
            return w;
        },
        [&](int offset, double x, double width) {
            dots.push_back({ offset, x, width });
        });

    CHECK(measured > 0);
    CHECK_EQ(dots.size(), static_cast<size_t>(2));
    if (dots.size() == 2) {
        // Unit k starts at x = 6k; its space is the 9th byte at x = 6k + 5.
        CHECK_EQ(dots[0].offset, 4000 * 9 + 8);
        CHECK_EQ(dots[0].x, 24005.0);
        CHECK_EQ(dots[0].width, 1.0);
        CHECK_EQ(dots[1].offset, 4001 * 9 + 8);
        CHECK_EQ(dots[1].x, 24011.0);
        CHECK_EQ(dots[1].width, 1.0);
    }
}

static void test_viewport_outside_row_emits_nothing()
{
    int dots = 0;
    long long measured = 0;
    const char *text = "   ";
    auto measure = [&](const char *, int len, int) {
        measured += len;
        return static_cast<double>(len);
    };
    auto emit = [&](int, double, double) { ++dots; };

    space_symbol_layout::forEachVisibleSpace(
        text, 0, 0.0, 100.0, 8.0, [](int) { return 'A'; }, measure, emit);
    space_symbol_layout::forEachVisibleSpace(
        nullptr, 3, 0.0, 100.0, 8.0, [](int) { return 'A'; }, measure, emit);
    space_symbol_layout::forEachVisibleSpace(
        text, 3, 100.0, 100.0, 8.0, [](int) { return 'A'; }, measure, emit);
    CHECK_EQ(dots, 0);
    CHECK_EQ(measured, 0);

    // Entire row lies left of the viewport: measure it once, emit nothing.
    space_symbol_layout::forEachVisibleSpace(
        text, 3, 100.0, 200.0, 8.0, [](int) { return 'A'; }, measure, emit);
    CHECK_EQ(dots, 0);
    CHECK_EQ(measured, 3);
}

}   // namespace

int main()
{
    test_left_view_measures_only_visible_prefix();
    test_right_scrolled_view_is_logarithmic_not_quadratic();
    test_style_widths_accumulate_across_runs();
    test_tab_stops_match_fltk_advance();
    test_utf8_binary_search_never_splits_codepoints();
    test_viewport_outside_row_emits_nothing();

    int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n", test::checkCount(), fails);
    return fails ? 1 : 0;
}
