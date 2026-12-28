// test_encoding_core.cpp - lock-in tests for core/EncodingCore.{h,cpp}:
// UTF-8 validation, BOM/UTF-16 detection heuristics, line-ending
// normalization, and trailing-whitespace trimming. These functions handle
// the bytes of arbitrary real-world files, so boundary cases (overlong
// encodings, truncated sequences, mixed line endings) are locked here.
#include "test_assert.h"
#include "core/EncodingCore.h"
#include "core/TextStatistics.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// isValidUtf8
// ---------------------------------------------------------------------------

static void test_utf8_ascii() {
    const char *t = "plain ascii";
    CHECK(isValidUtf8((const unsigned char *)t, (int)strlen(t)));
    // empty / null inputs are trivially valid; a null buffer with a
    // non-empty length is not (it used to be reported as valid UTF-8).
    CHECK(isValidUtf8(nullptr, 0));
    CHECK(isValidUtf8((const unsigned char *)"", 0));
    CHECK(!isValidUtf8(nullptr, 1));
}

static void test_utf8_multibyte() {
    // "中文" in UTF-8: E4 B8 AD E6 96 87
    const unsigned char cn[] = {0xE4, 0xB8, 0xAD, 0xE6, 0x96, 0x87};
    CHECK(isValidUtf8(cn, 6));
    // 4-byte emoji: F0 9F 98 80
    const unsigned char emoji[] = {0xF0, 0x9F, 0x98, 0x80};
    CHECK(isValidUtf8(emoji, 4));
    // 2-byte: C3 A9 (é)
    const unsigned char e2[] = {0xC3, 0xA9};
    CHECK(isValidUtf8(e2, 2));
}

static void test_utf8_invalid() {
    // Isolated continuation byte
    const unsigned char cont[] = {0x80};
    CHECK(!isValidUtf8(cont, 1));
    // Illegal leading byte 0xFF
    const unsigned char ff[] = {0xFF};
    CHECK(!isValidUtf8(ff, 1));
    // Overlong encoding: C0 80 (would encode NUL with 2 bytes)
    const unsigned char overlong[] = {0xC0, 0x80};
    CHECK(!isValidUtf8(overlong, 2));
    // Truncated at buffer END is now tolerated (sampling window boundary,
    // see detectEncoding on partial buffers). Only truncation followed by
    // garbage, or mid-stream truncation, is invalid.
    const unsigned char trunc[] = {0xE4, 0xB8};
    CHECK(isValidUtf8(trunc, 2));   // trailing truncation: OK (window cut)
    // old #18: whole-file validation must reject a truncated trailing sequence.
    CHECK(!isValidUtf8(trunc, 2, false));
    // But truncation followed by a non-continuation byte is invalid
    const unsigned char truncBad[] = {0xE4, 0xB8, 0x41};
    CHECK(!isValidUtf8(truncBad, 3));
    // Bad continuation: E4 B8 41 ('A' is not a continuation byte)
    const unsigned char badcont[] = {0xE4, 0xB8, 0x41};
    CHECK(!isValidUtf8(badcont, 3));
    // UTF-16 surrogate encoded in UTF-8: ED A0 80 (U+D800)
    const unsigned char surrogate[] = {0xED, 0xA0, 0x80};
    CHECK(!isValidUtf8(surrogate, 3));
    // Code point above U+10FFFF: F5 80 80 80
    const unsigned char tooBig[] = {0xF5, 0x80, 0x80, 0x80};
    CHECK(!isValidUtf8(tooBig, 4));
    // 3-byte overlong: E0 80 80 (U+0000 in 3 bytes) - regression: this check
    // once sat in the 4-byte branch and let the sequence pass as valid.
    const unsigned char overlong3[] = {0xE0, 0x80, 0x80};
    CHECK(!isValidUtf8(overlong3, 3));
    // 4-byte overlong: F0 80 80 80 (U+0000 in 4 bytes)
    const unsigned char overlong4[] = {0xF0, 0x80, 0x80, 0x80};
    CHECK(!isValidUtf8(overlong4, 4));
    // Boundary must stay VALID: E0 A0 80 = U+0800, F0 90 80 80 = U+10000
    const unsigned char e0ok[] = {0xE0, 0xA0, 0x80};
    CHECK(isValidUtf8(e0ok, 3));
    const unsigned char f0ok[] = {0xF0, 0x90, 0x80, 0x80};
    CHECK(isValidUtf8(f0ok, 4));
}

// ---------------------------------------------------------------------------
// detectEncoding
// ---------------------------------------------------------------------------

static void test_detect_bom() {
    // UTF-8 BOM: EF BB BF
    const unsigned char bom8[] = {0xEF, 0xBB, 0xBF, 'a', 'b', 'c'};
    CHECK(detectEncoding(bom8, 6) == Encoding::UTF8_BOM);
    // UTF-16 LE BOM: FF FE
    const unsigned char bom16le[] = {0xFF, 0xFE, 'a', 0, 'b', 0};
    CHECK(detectEncoding(bom16le, 6) == Encoding::UTF16_LE);
    // UTF-16 BE BOM: FE FF
    const unsigned char bom16be[] = {0xFE, 0xFF, 0, 'a', 0, 'b'};
    CHECK(detectEncoding(bom16be, 6) == Encoding::UTF16_BE);
}

static void test_detect_utf16_no_bom() {
    // >=64 bytes with NULs in even positions -> UTF16_LE heuristic
    unsigned char data[64];
    for (int i = 0; i < 64; i += 2) { data[i] = 'a'; data[i + 1] = 0; }
    CHECK(detectEncoding(data, 64) == Encoding::UTF16_LE);
    // Short sample (<64 bytes) with NULs: falls through to UTF-8 check
    // (NUL is a valid ASCII byte, so it is valid UTF-8)
    unsigned char short16[] = {'a', 0, 'b', 0};
    CHECK(detectEncoding(short16, 4) == Encoding::UTF8);
}

static void test_detect_plain_utf8() {
    // Plain UTF-8 text (no BOM) -> UTF8
    const char *t = "hello world";
    CHECK(detectEncoding((const unsigned char *)t, (int)strlen(t)) == Encoding::UTF8);
    // Chinese UTF-8 without BOM -> UTF8 (must not mis-detect as GBK)
    const unsigned char cn[] = {0xE4, 0xB8, 0xAD, 0xE6, 0x96, 0x87};
    CHECK(detectEncoding(cn, 6) == Encoding::UTF8);
}

static void test_detect_ansi_fallback() {
    // Non-UTF-8, non-BOM bytes fall back to the system ANSI codepage, just
    // like Notepad. (GBK bytes are still decoded correctly on Chinese
    // Windows because ANSI == CP936 there; they are not a separate format.)
    const unsigned char gbk[] = {0xCE, 0xC4, 0xBC, 0xFE};
    CHECK(detectEncoding(gbk, 4) == Encoding::ANSI);
    const unsigned char lone[] = {0xA1};
    CHECK(detectEncoding(lone, 1) == Encoding::ANSI);
}

// GB18030 is identified only by its 4-byte sequences (0x81-0xFE, 0x30-0x39,
// 0x81-0xFE, 0x30-0x39); 2-byte-only content is indistinguishable from ANSI
// and is handled by the system codepage on Chinese Windows, like Notepad.
// V-31: BOM-less CJK UTF-16 (no NUL bytes) must be recognised, while a GBK
// sample of the same text must stay ANSI (never mis-decoded as UTF-16).
static void test_detect_utf16_no_bom_cjk() {
    static const unsigned char u16le[] = {
        0xD9,0x8F,0x2F,0x66,0x2D,0x4E,0x87,0x65,0x4B,0x6D,0xD5,0x8B,0x87,0x65,0x2C,0x67,
        0x0C,0xFF,0x28,0x75,0x8E,0x4E,0x8C,0x9A,0xC1,0x8B,0x16,0x7F,0x01,0x78,0xC0,0x68,
        0x4B,0x6D,0x02,0x30,0x0D,0x00,0x0A,0x00
    };
    static const unsigned char u16be[] = {
        0x8F,0xD9,0x66,0x2F,0x4E,0x2D,0x65,0x87,0x6D,0x4B,0x8B,0xD5,0x65,0x87,0x67,0x2C,
        0xFF,0x0C,0x75,0x28,0x4E,0x8E,0x9A,0x8C,0x8B,0xC1,0x7F,0x16,0x78,0x01,0x68,0xC0,
        0x6D,0x4B,0x30,0x02,0x00,0x0D,0x00,0x0A
    };
    static const unsigned char gbk[] = {
        0xD5,0xE2,0xCA,0xC7,0xD6,0xD0,0xCE,0xC4,0xB2,0xE2,0xCA,0xD4,0xCE,0xC4,0xB1,0xBE,
        0xA3,0xAC,0xD3,0xC3,0xD3,0xDA,0xD1,0xE9,0xD6,0xA4,0xB1,0xE0,0xC2,0xEB,0xBC,0xEC,
        0xB2,0xE2,0xA1,0xA3,0x0D,0x0A
    };
    CHECK(detectEncoding(u16le, (int)sizeof(u16le)) == Encoding::UTF16_LE);
    CHECK(detectEncoding(u16be, (int)sizeof(u16be)) == Encoding::UTF16_BE);
    CHECK(detectEncoding(gbk, (int)sizeof(gbk)) == Encoding::ANSI);

    // ASCII-heavy UTF-16 BE without BOM (NULs at even offsets) must not be
    // mistaken for UTF-8 with embedded NULs (V-31 second half).
    unsigned char asciiBe[64];
    for (int i = 0; i < 64; i += 2) { asciiBe[i] = 0; asciiBe[i + 1] = (unsigned char)('a' + (i / 2) % 26); }
    CHECK(detectEncoding(asciiBe, 64) == Encoding::UTF16_BE);

    // V-31 short GBK prefix ("ai.generate = 生", 16 bytes): too short for the
    // BOM-less UTF-16 CJK heuristic, must stay ANSI (CP936) instead of
    // UTF16_LE mojibake.
    static const unsigned char shortGbk[] = {
        'a', 'i', '.', 'g', 'e', 'n', 'e', 'r',
        'a', 't', 'e', ' ', '=', ' ', 0xC9, 0xFA
    };
    CHECK(detectEncoding(shortGbk, (int)sizeof(shortGbk)) == Encoding::ANSI);
}

static void test_detect_gb18030_4byte() {
    const unsigned char seq[] = {0x81, 0x30, 0x81, 0x30};   // U+0080
    Encoding expected = isEncodingAvailable(Encoding::GB18030)
                            ? Encoding::GB18030 : Encoding::ANSI;
    CHECK(detectEncoding(seq, 4) == expected);
}

static void test_detect_gb18030_cn_emoji() {
    // "中文😀" in GB18030 (test_document.cpp:217): 2-byte GBK pairs plus the
    // 4-byte sequence 94 39 FC 36. Read as UTF-16 LE these bytes form
    // 0xD0D6, 0xC4CE, 0x3994, 0x36FC (Hangul + CJK Ext A), which must not
    // pass the BOM-less UTF-16 heuristic and shadow GB18030 detection.
    static const unsigned char bytes[] = {
        0xD6, 0xD0, 0xCE, 0xC4, 0x94, 0x39, 0xFC, 0x36
    };
    Encoding expected = isEncodingAvailable(Encoding::GB18030)
                            ? Encoding::GB18030 : Encoding::ANSI;
    CHECK(detectEncoding(bytes, (int)sizeof(bytes)) == expected);
}

// 20 x U+10000 in BOM-less GB18030 repeats 90 30 81 30. Read as UTF-16 LE
// those pairs become 0x3090/0x3081 (kana), so the 4-byte GB18030 check must
// run before the BOM-less UTF-16 heuristic.
static void test_detect_gb18030_u10000_vs_utf16() {
    unsigned char bytes[80];
    for (int i = 0; i < 80; i += 4) {
        bytes[i] = 0x90; bytes[i + 1] = 0x30;
        bytes[i + 2] = 0x81; bytes[i + 3] = 0x30;
    }
    Encoding expected = isEncodingAvailable(Encoding::GB18030)
                            ? Encoding::GB18030 : Encoding::ANSI;
    CHECK(detectEncoding(bytes, (int)sizeof(bytes)) == expected);
}

static void test_available_encodings() {
    std::vector<Encoding> list = availableEncodings();
    // Base five are always present.
    CHECK(list.size() >= 5);
    CHECK(list[0] == Encoding::ANSI);
    CHECK(std::find(list.begin(), list.end(), Encoding::UTF8) != list.end());
    CHECK(std::find(list.begin(), list.end(), Encoding::UTF8_BOM) != list.end());
    CHECK(std::find(list.begin(), list.end(), Encoding::UTF16_LE) != list.end());
    CHECK(std::find(list.begin(), list.end(), Encoding::UTF16_BE) != list.end());
    // GB18030 appears exactly when the code page probe says it is usable.
    bool hasGb = std::find(list.begin(), list.end(), Encoding::GB18030) != list.end();
    CHECK_EQ((int)hasGb, (int)isEncodingAvailable(Encoding::GB18030));
}

// A valid UTF-8 file whose sample buffer cuts a multi-byte character in
// half must still be detected as UTF-8, NOT as ANSI/GBK. This is the
// c1.md regression: DETECT_BUF=8192 landed inside "模" (E6 A8 A1),
// the truncated prefix failed isValidUtf8, and the file was GBK-decoded
// into mojibake. The caller (Document::loadFile) now extends the sample
// to a character boundary; detectEncoding itself must tolerate a trailing
// truncated sequence the same way.
static void test_detect_truncated_utf8_prefix() {
    // "模" = E6 A8 A1. Cut after the lead byte: E6 alone.
    const unsigned char cut1[] = {'a', 0xE6};
    CHECK(detectEncoding(cut1, 2) == Encoding::UTF8);
    // Cut after lead + one continuation: E6 A8.
    const unsigned char cut2[] = {'a', 0xE6, 0xA8};
    CHECK(detectEncoding(cut2, 3) == Encoding::UTF8);
    // A genuinely invalid sequence (bad continuation byte) must not be
    // accepted as UTF-8; it falls through to ANSI.
    const unsigned char bad[] = {'a', 0xE6, 0x41};
    CHECK(detectEncoding(bad, 3) == Encoding::ANSI);
}

// ---------------------------------------------------------------------------
// GB18030 conversion (only when the code page is available)
// ---------------------------------------------------------------------------

#if defined(_WIN32)

static void test_gb18030_roundtrip() {
    if (!isEncodingAvailable(Encoding::GB18030)) return;
    // "中文" UTF-8 -> GB18030 -> UTF-8. The 2-byte GB18030 part is
    // GBK-compatible, so the bytes are D6 D0 CE C4.
    const char *utf8 = "\xE4\xB8\xAD\xE6\x96\x87";
    char *gb = nullptr; int gLen = 0; bool lossy = false;
    if (!utf8ToCodepage(54936, utf8, 6, &gb, &gLen, &lossy)) {
        CHECK(false);
        return;
    }
    CHECK(!lossy);
    CHECK_EQ(gLen, 4);
    char *back = nullptr; int bLen = 0;
    if (!codepageToUtf8(54936, gb, gLen, &back, &bLen)) {
        CHECK(false);
        delete[] gb;
        return;
    }
    CHECK_EQ(bLen, 6);
    CHECK(memcmp(back, utf8, 6) == 0);
    delete[] gb;
    delete[] back;
}

#endif // _WIN32


// ---------------------------------------------------------------------------
// normalizeLineEndings
// ---------------------------------------------------------------------------

static void test_eol_lf_to_crlf() {
    const char *src = "line1\nline2\n";
    char *out = nullptr;
    int outLen = 0;
    normalizeLineEndings(src, (int)strlen(src), EOL::CRLF, &out, &outLen);
    CHECK(out != nullptr);
    CHECK_EQ(outLen, 14);
    CHECK(strcmp(out, "line1\r\nline2\r\n") == 0);
    delete[] out;
}

static void test_eol_crlf_to_lf() {
    const char *src = "line1\r\nline2\r\n";
    char *out = nullptr;
    int outLen = 0;
    normalizeLineEndings(src, (int)strlen(src), EOL::LF, &out, &outLen);
    CHECK(out != nullptr);
    CHECK_EQ(outLen, 12);
    CHECK(strcmp(out, "line1\nline2\n") == 0);
    delete[] out;
}

static void test_eol_already_normalized() {
    // LF text normalized to LF: no allocation needed
    const char *src = "line1\nline2\n";
    char *out = (char *)0x1;   // sentinel: must stay untouched
    int outLen = -1;
    normalizeLineEndings(src, (int)strlen(src), EOL::LF, &out, &outLen);
    CHECK(out == nullptr);
    CHECK_EQ(outLen, 0);
}

static void test_eol_mixed() {
    // Mixed \r\n, \n, \r -> all become CRLF
    const char *src = "a\r\nb\nc\rd";
    char *out = nullptr;
    int outLen = 0;
    normalizeLineEndings(src, (int)strlen(src), EOL::CRLF, &out, &outLen);
    CHECK(strcmp(out, "a\r\nb\r\nc\r\nd") == 0);
    delete[] out;

    // -> all become CR (classic Mac)
    normalizeLineEndings(src, (int)strlen(src), EOL::CR, &out, &outLen);
    CHECK(strcmp(out, "a\rb\rc\rd") == 0);
    delete[] out;
}

// ---------------------------------------------------------------------------
// trimTrailingWhitespace
// ---------------------------------------------------------------------------

static void test_trim_basic() {
    char buf[] = "hello   \nworld\t\nno trail\n";
    int newLen = trimTrailingWhitespace(buf, (int)strlen(buf));
    CHECK(strcmp(buf, "hello\nworld\nno trail\n") == 0);
    CHECK_EQ(newLen, (int)strlen("hello\nworld\nno trail\n"));
}

static void test_trim_all_spaces_line() {
    char buf[] = "   \n\t\nx\n";
    int newLen = trimTrailingWhitespace(buf, (int)strlen(buf));
    CHECK(strcmp(buf, "\n\nx\n") == 0);
    CHECK_EQ(newLen, 4);
}

static void test_trim_no_change() {
    char buf[] = "no trailing\nspaces here\n";
    int newLen = trimTrailingWhitespace(buf, (int)strlen(buf));
    CHECK(strcmp(buf, "no trailing\nspaces here\n") == 0);
    CHECK_EQ(newLen, (int)strlen("no trailing\nspaces here\n"));
}

static void test_trim_no_final_newline() {
    char buf[] = "line with spaces   ";
    int newLen = trimTrailingWhitespace(buf, (int)strlen(buf));
    CHECK(strcmp(buf, "line with spaces") == 0);
    CHECK_EQ(newLen, (int)strlen("line with spaces"));
}

static void test_trim_crlf_and_mixed_eol() {
    char crlf[] = "one   \r\ntwo\t\r\nthree\r\n";
    int n = trimTrailingWhitespace(crlf, (int)strlen(crlf));
    CHECK(strcmp(crlf, "one\r\ntwo\r\nthree\r\n") == 0);
    CHECK_EQ(n, (int)strlen("one\r\ntwo\r\nthree\r\n"));

    char mixed[] = "a  \r\nb \nc\t\r\nd   ";
    n = trimTrailingWhitespace(mixed, (int)strlen(mixed));
    CHECK(strcmp(mixed, "a\r\nb\nc\r\nd") == 0);
    CHECK_EQ(n, (int)strlen("a\r\nb\nc\r\nd"));

    char blank[] = "   \r\n\t\r\nx";
    n = trimTrailingWhitespace(blank, (int)strlen(blank));
    CHECK(strcmp(blank, "\r\n\r\nx") == 0);
}

// ---------------------------------------------------------------------------
// trimLeadingBlank / trimEndingBlank / expandTabsToSpaces (save formatting)
// ---------------------------------------------------------------------------

static void test_leading_blank() {
    char buf[] = "  \n\t\nhello\nworld\n";
    int newLen = trimLeadingBlank(buf, (int)strlen(buf));
    CHECK(strcmp(buf, "hello\nworld\n") == 0);
    CHECK_EQ(newLen, (int)strlen("hello\nworld\n"));
}

static void test_leading_blank_none() {
    char buf[] = "hello";
    int newLen = trimLeadingBlank(buf, (int)strlen(buf));
    CHECK(strcmp(buf, "hello") == 0);
    CHECK_EQ(newLen, 5);
}

static void test_ending_blank() {
    char buf[] = "hello\nworld\n  \n\t\n\n";
    int newLen = trimEndingBlank(buf, (int)strlen(buf));
    CHECK(strcmp(buf, "hello\nworld") == 0);
    CHECK_EQ(newLen, (int)strlen("hello\nworld"));
}

static void test_ending_blank_none() {
    char buf[] = "hello";
    int newLen = trimEndingBlank(buf, (int)strlen(buf));
    CHECK(strcmp(buf, "hello") == 0);
    CHECK_EQ(newLen, 5);
}

static void test_expand_tabs() {
    const char *src = "a\tb\n\t\n";
    char *out = nullptr;
    int outLen = 0;
    expandTabsToSpaces(src, (int)strlen(src), 4, &out, &outLen);
    CHECK(out != nullptr);
    CHECK(strcmp(out, "a    b\n    \n") == 0);
    CHECK_EQ(outLen, (int)strlen("a    b\n    \n"));
    delete[] out;
}

static void test_expand_tabs_width1() {
    const char *src = "a\tb";
    char *out = nullptr;
    int outLen = 0;
    expandTabsToSpaces(src, (int)strlen(src), 1, &out, &outLen);
    CHECK(strcmp(out, "a b") == 0);
    delete[] out;
}

static void test_expand_tabs_none() {
    const char *src = "no tabs here";
    char *out = nullptr;
    int outLen = 0;
    expandTabsToSpaces(src, (int)strlen(src), 4, &out, &outLen);
    CHECK(out != nullptr);
    CHECK(strcmp(out, "no tabs here") == 0);
    delete[] out;
}

static void test_length_guards_fail_closed() {
    char *out = reinterpret_cast<char *>(0x1);
    int outLen = -1;
    CHECK(!expandTabsToSpaces(nullptr, -1, 8, &out, &outLen));
    CHECK(out == nullptr);
    CHECK_EQ(outLen, 0);
    CHECK(!normalizeLineEndings(nullptr, -1, EOL::CRLF, &out, &outLen));
    CHECK(out == nullptr);
    CHECK_EQ(outLen, 0);

    // A small int source cannot express negative lengths; the size_t API
    // still rejects null pointers for non-empty input before reading.
    size_t wideLen = 99;
    CHECK(!expandTabsToSpacesSize(nullptr, 1, 8, &out, &wideLen));
    CHECK(out == nullptr);
    CHECK_EQ(wideLen, static_cast<size_t>(0));
    CHECK(!normalizeLineEndingsSize(nullptr, 1, EOL::CRLF, &out, &wideLen));
    CHECK(out == nullptr);
    CHECK_EQ(wideLen, static_cast<size_t>(0));

    const char smallTabs[] = "\t\t";
    CHECK(expandTabsToSpacesSize(smallTabs, 2, 16, &out, &wideLen));
    CHECK(out != nullptr);
    CHECK_EQ(wideLen, static_cast<size_t>(32));
    delete[] out;
    out = nullptr;

    // srcLen itself is the initial output count. These calls fail on the
    // first counted tab before any allocation, so the tiny buffer is never
    // accessed at the bogus length.
    const size_t maxSize = (std::numeric_limits<size_t>::max)();
    CHECK(!expandTabsToSpacesSize(smallTabs, maxSize, 16, &out, &wideLen));
    CHECK(out == nullptr);
    CHECK_EQ(wideLen, static_cast<size_t>(0));
}

// ---------------------------------------------------------------------------
// Hidden path (run with PECIA_FORCE_NO_GB18030=1)
// ---------------------------------------------------------------------------
// When the code page is not usable, GB18030 must disappear from the choices
// entirely - not greyed out, not an empty slot - and a 4-byte GB18030
// sequence must fall back to ANSI. This suite is the only place that can
// see that path on a machine where CP54936 does work, so it is a separate
// ctest entry (same binary, different environment) rather than a branch
// inside run_all().
static void run_hidden_gb18030() {
    CHECK(!isEncodingAvailable(Encoding::GB18030));

    std::vector<Encoding> list = availableEncodings();
    CHECK_EQ((int)list.size(), 5);
    CHECK(std::find(list.begin(), list.end(), Encoding::GB18030) == list.end());
    // The five base encodings keep Notepad's order.
    CHECK(list[0] == Encoding::ANSI);
    CHECK(list[1] == Encoding::UTF8);
    CHECK(list[2] == Encoding::UTF8_BOM);
    CHECK(list[3] == Encoding::UTF16_LE);
    CHECK(list[4] == Encoding::UTF16_BE);

    // Without the code page the 4-byte signature is not evidence of GB18030.
    const unsigned char seq[] = { 0x81, 0x30, 0x81, 0x30 };
    CHECK(detectEncoding(seq, 4) == Encoding::ANSI);
}

// ---------------------------------------------------------------------------
// Codepage conversions (Windows: UTF-8 <-> wide <-> GBK round trips)
// ---------------------------------------------------------------------------

#if defined(_WIN32)

static void test_wide_roundtrip() {
    // "中" in UTF-8: E4 B8 AD
    const char *cn = "\xE4\xB8\xAD";
    wchar_t *w = nullptr;
    int wlen = 0;
    CHECK(utf8ToWide(cn, 3, &w, &wlen));
    CHECK(w != nullptr);
    CHECK_EQ(wlen, 1);
    CHECK_EQ((int)w[0], 0x4E2D);   // U+4E2D = 中

    char *back = nullptr;
    int backLen = 0;
    CHECK(wideToUtf8(w, wlen, &back, &backLen));
    CHECK_EQ(backLen, 3);
    CHECK(memcmp(back, cn, 3) == 0);
    delete[] w;
    delete[] back;
}

static void test_conversion_empty() {
    wchar_t *w = (wchar_t *)0x1;
    int wlen = -1;
    CHECK(utf8ToWide(nullptr, 0, &w, &wlen));
    CHECK(w == nullptr);
    CHECK_EQ(wlen, 0);
}

#endif // _WIN32

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

static void test_text_statistics_unicode_and_eol() {
    TextStatisticsData s;
    const std::string cn = "你好ABC";
    CHECK(calculateTextStatistics(cn.data(), cn.size(), s));
    CHECK_EQ(s.characters, static_cast<std::size_t>(5));
    CHECK_EQ(s.utf8Bytes, static_cast<std::size_t>(9));
    CHECK_EQ(s.cjkCharacters, static_cast<std::size_t>(2));
    CHECK_EQ(s.words, static_cast<std::size_t>(1));
    CHECK_EQ(s.lines, static_cast<std::size_t>(1));

    const std::string emoji = "a\xF0\x9F\x98\x80";
    CHECK(calculateTextStatistics(emoji.data(), emoji.size(), s));
    CHECK_EQ(s.characters, static_cast<std::size_t>(2));
    CHECK_EQ(s.utf8Bytes, static_cast<std::size_t>(5));

    CHECK(calculateTextStatistics("a\r\nb\rc\n", 7, s));
    CHECK_EQ(s.characters, static_cast<std::size_t>(7));
    CHECK_EQ(s.charactersNoSpace, static_cast<std::size_t>(3));
    CHECK_EQ(s.lines, static_cast<std::size_t>(3));
    CHECK_EQ(s.emptyLines, static_cast<std::size_t>(0));
    CHECK(calculateTextStatistics("a\n\nb", 4, s));
    CHECK_EQ(s.lines, static_cast<std::size_t>(3));
    CHECK_EQ(s.emptyLines, static_cast<std::size_t>(1));
    CHECK(calculateTextStatistics("", 0, s));
    CHECK_EQ(s.lines, static_cast<std::size_t>(1));
    CHECK_EQ(s.emptyLines, static_cast<std::size_t>(1));
    CHECK(calculateTextStatistics("a\n", 2, s));
    CHECK_EQ(s.lines, static_cast<std::size_t>(1));

    CHECK(!calculateTextStatistics(nullptr, 1, s));
}

static void run_all() {
    test_utf8_ascii();
    test_utf8_multibyte();
    test_utf8_invalid();
    test_detect_bom();
    test_detect_utf16_no_bom();
    test_detect_plain_utf8();
    test_detect_ansi_fallback();
    test_detect_utf16_no_bom_cjk();
    test_detect_gb18030_4byte();
    test_detect_gb18030_cn_emoji();
    test_detect_gb18030_u10000_vs_utf16();
    test_available_encodings();
    test_detect_truncated_utf8_prefix();
    test_eol_lf_to_crlf();
    test_eol_crlf_to_lf();
    test_eol_already_normalized();
    test_eol_mixed();
    test_trim_basic();
    test_trim_all_spaces_line();
    test_trim_no_change();
    test_trim_no_final_newline();
    test_trim_crlf_and_mixed_eol();
    test_leading_blank();
    test_leading_blank_none();
    test_ending_blank();
    test_ending_blank_none();
    test_expand_tabs();
    test_expand_tabs_width1();
    test_expand_tabs_none();
    test_length_guards_fail_closed();
    test_text_statistics_unicode_and_eol();
#if defined(_WIN32)
    test_wide_roundtrip();
    test_gb18030_roundtrip();
    test_conversion_empty();
#endif
}

int main() {
    const char *forceHidden = std::getenv("PECIA_FORCE_NO_GB18030");
    if (forceHidden && forceHidden[0] == '1') {
        run_hidden_gb18030();
    } else {
        run_all();
    }
    int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n",
                 test::checkCount(), fails);
    return fails ? 1 : 0;
}
