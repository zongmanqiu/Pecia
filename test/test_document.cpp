// test_document.cpp - file-level integration tests for editor/Document:
// write a real file in a legacy encoding, loadFile() must detect the
// encoding, decode to UTF-8 in the buffer, and saveFile() must write
// bytes back that match the original file (round-trip byte identity).
// These tests exercise the whole chain that unit tests cannot reach:
// detectEncoding() + codepageToUtf8() + loadWithEncoding() + EOL
// detection + saveWithEncoding() + utf8ToCodepage().
//
// Note: Document::loadFile reports errors through UiBridge; with no
// bridge installed (uiBridge() == nullptr) those calls are no-ops, so
// error paths are testable without a GUI.
#include "test_assert.h"
#include "editor/Document.h"
#include "core/EncodingCore.h"
#include "core/UiBridge.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace fs = std::filesystem;

static fs::path g_scratch;

static void makeScratch() {
    // PID-qualified so concurrent CTest/build trees cannot delete each
    // other's fixtures. No remove_all of a shared predictable directory.
    unsigned long pid = 0;
#if defined(_WIN32)
    pid = GetCurrentProcessId();
#endif
    g_scratch = fs::temp_directory_path() /
        ("pecia_doc_test_" + std::to_string(pid));
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    fs::create_directories(g_scratch, ec);
    CHECK(!ec);
}

static fs::path writeFile(const char *name, const void *bytes, size_t len) {
    fs::path p = g_scratch / name;
    FILE *f = nullptr;
    fopen_s(&f, p.string().c_str(), "wb");
    if (!f) return {};
    fwrite(bytes, 1, len, f);
    fclose(f);
    return p;
}

static std::string readAll(const fs::path &p) {
    FILE *f = nullptr;
    fopen_s(&f, p.string().c_str(), "rb");
    if (!f) return {};
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::string s((size_t)sz, '\0');
    if (sz > 0) fread(&s[0], 1, (size_t)sz, f);
    fclose(f);
    return s;
}

// ---------------------------------------------------------------------------
// Round-trip: write bytes -> loadFile -> saveFile -> identical bytes
// ---------------------------------------------------------------------------

#if defined(_WIN32)
// Encode a wide string in `cp`; empty when the code page cannot represent it.
static std::string codepageBytes(int cp, const wchar_t *w) {
    int n = WideCharToMultiByte(cp, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s((size_t)n - 1, '\0');
    WideCharToMultiByte(cp, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}
#endif

static void test_ansi_roundtrip_file() {
#if defined(_WIN32)
    // ANSI is the system codepage. Use a non-ASCII character that this
    // machine can represent; skip on an ACP that cannot (rare).
    const int acp = (int)GetACP();
    const std::string bytes = codepageBytes(acp, L"\u00E9!");
    if (bytes.empty()) return;
    // Skip on an ACP where these bytes happen to be valid UTF-8 (é alone
    // can be a truncated sequence and pass the sampling-window check).
    if (isValidUtf8((const unsigned char *)bytes.data(), (int)bytes.size())) return;
    fs::path p = writeFile("t1.txt", bytes.data(), bytes.size());

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    CHECK(doc.encoding() == Encoding::ANSI);
    CHECK(!doc.isDirty());

    fs::path out = g_scratch / "t1_out.txt";
    CHECK(doc.saveFile(out.string().c_str()));
    std::string saved = readAll(out);
    CHECK(saved == bytes);
#endif
}

static void test_utf8_roundtrip_file() {
    // UTF-8 without BOM, multi-byte + ASCII + CRLF
    const char *utf8 = "hello \xE4\xB8\xAD\xE6\x96\x87\r\nworld";
    fs::path p = writeFile("t2.txt", utf8, (size_t)strlen(utf8));

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    CHECK(doc.encoding() == Encoding::UTF8);
    CHECK_EQ(doc.buffer()->length(), (int)strlen(utf8));
    char *t = doc.buffer()->text();
    CHECK(t && strcmp(t, utf8) == 0);
    free(t);
    CHECK(doc.eol() == EOL::CRLF);   // CRLF detected

    fs::path out = g_scratch / "t2_out.txt";
    CHECK(doc.saveFile(out.string().c_str()));
    std::string saved = readAll(out);
    CHECK(saved == utf8);
}

static void test_utf8_bom_roundtrip_file() {
    // UTF-8 with BOM: EF BB BF + content
    const unsigned char bom[] = {0xEF, 0xBB, 0xBF, 'a', 'b', 'c'};
    fs::path p = writeFile("t3.txt", bom, sizeof(bom));

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    CHECK(doc.encoding() == Encoding::UTF8_BOM);
    // BOM stripped from buffer
    CHECK_EQ(doc.buffer()->length(), 3);
    char *t = doc.buffer()->text();
    CHECK(t && strcmp(t, "abc") == 0);
    free(t);

    fs::path out = g_scratch / "t3_out.txt";
    CHECK(doc.saveFile(out.string().c_str()));
    std::string saved = readAll(out);
    CHECK(saved.size() == sizeof(bom));
    CHECK(memcmp(saved.data(), bom, sizeof(bom)) == 0);   // BOM preserved
}

static void test_utf16le_roundtrip_file() {
    // UTF-16 LE with BOM: FF FE + "ab" (61 00 62 00)
    const unsigned char bom16[] = {0xFF, 0xFE, 0x61, 0x00, 0x62, 0x00};
    fs::path p = writeFile("t4.txt", bom16, sizeof(bom16));

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    CHECK(doc.encoding() == Encoding::UTF16_LE);
    CHECK_EQ(doc.buffer()->length(), 2);   // "ab"
    char *t = doc.buffer()->text();
    CHECK(t && strcmp(t, "ab") == 0);
    free(t);

    fs::path out = g_scratch / "t4_out.txt";
    CHECK(doc.saveFile(out.string().c_str()));
    std::string saved = readAll(out);
    CHECK(saved.size() == sizeof(bom16));
    CHECK(memcmp(saved.data(), bom16, sizeof(bom16)) == 0);
}

static void test_utf16be_roundtrip_file() {
    // UTF-16 BE with BOM: FE FF + "ab" (00 61 00 62)
    const unsigned char bom16[] = {0xFE, 0xFF, 0x00, 0x61, 0x00, 0x62};
    fs::path p = writeFile("t5.txt", bom16, sizeof(bom16));

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    CHECK(doc.encoding() == Encoding::UTF16_BE);
    CHECK_EQ(doc.buffer()->length(), 2);
    char *t = doc.buffer()->text();
    CHECK(t && strcmp(t, "ab") == 0);
    free(t);

    fs::path out = g_scratch / "t5_out.txt";
    CHECK(doc.saveFile(out.string().c_str()));
    std::string saved = readAll(out);
    CHECK(saved.size() == sizeof(bom16));
    CHECK(memcmp(saved.data(), bom16, sizeof(bom16)) == 0);
}

// V-64: UTF-16 save packs code units into 64KB blocks; cover the 32768-unit
// block boundary with 40000 CJK chars (80000 UTF-16 bytes) in both byte orders.
static void test_utf16_block_boundary_roundtrip() {
    const int n = 40000;
    for (int be = 0; be < 2; ++be) {
        std::string raw;
        raw += be ? "\xFE\xFF" : "\xFF\xFE";
        for (int i = 0; i < n; ++i) {
            if (be) { raw += '\x4E'; raw += '\x2D'; }
            else    { raw += '\x2D'; raw += '\x4E'; }
        }
        const char *name = be ? "t_utf16be_big.txt" : "t_utf16le_big.txt";
        fs::path p = writeFile(name, raw.data(), raw.size());
        Document doc;
        CHECK(doc.loadFile(p.string().c_str()));
        CHECK(doc.encoding() == (be ? Encoding::UTF16_BE : Encoding::UTF16_LE));
        CHECK_EQ(doc.buffer()->length(), n * 3);
        fs::path out = g_scratch / (std::string(name) + ".out");
        CHECK(doc.saveFile(out.string().c_str()));
        CHECK(readAll(out) == raw);
    }
}

static void test_gb18030_roundtrip_file() {
#if defined(_WIN32)
    if (!isEncodingAvailable(Encoding::GB18030)) return;
    // Include an emoji so the file contains a 4-byte GB18030 sequence,
    // which is what makes detection distinguish it from ANSI.
    const wchar_t sample[] = { 0x4E2D, 0x6587, 0xD83D, 0xDE00, 0 };
    const std::string bytes = codepageBytes(54936, sample);
    if (bytes.empty()) return;
    fs::path p = writeFile("t6.txt", bytes.data(), bytes.size());

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    CHECK(doc.encoding() == Encoding::GB18030);
    const char *utf8exp = "\xE4\xB8\xAD\xE6\x96\x87\xF0\x9F\x98\x80";
    char *t = doc.buffer()->text();
    CHECK(t && strcmp(t, utf8exp) == 0);
    free(t);

    fs::path out = g_scratch / "t6_out.txt";
    CHECK(doc.saveFile(out.string().c_str()));
    std::string saved = readAll(out);
    CHECK(saved == bytes);
#endif
}

// 20 x U+10000 in BOM-less GB18030 (90 30 81 30 x20) must not be misread as
// UTF-16 LE kana and overwritten with a BOM-prefixed UTF-16 file on save.
static void test_gb18030_u10000_no_corruption() {
    std::string bytes;
    std::string expectedUtf8;
    for (int i = 0; i < 20; ++i) {
        bytes += "\x90\x30\x81\x30";
        expectedUtf8 += "\xF0\x90\x80\x80";
    }
    fs::path p = writeFile("u10000_gb18030.txt", bytes.data(), bytes.size());
    CHECK(!p.empty());

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    CHECK(doc.encoding() == Encoding::GB18030);
    char *t = doc.buffer()->text();
    CHECK(t != nullptr);
    if (t) CHECK(std::string(t) == expectedUtf8);
    free(t);
    CHECK(doc.saveFile());
    CHECK(readAll(p) == bytes);
}

// 16 x U+9FA5 in BOM-less UTF-16 (A5 9F x16 = LE, 9F A5 x16 = BE, 32 bytes)
// ends with four continuation-looking bytes. Trimming them for UTF-8 detection
// leaves 28 bytes (< 16 code units) and must not disable the UTF-16 heuristic.
static void test_utf16_no_bom_cjk_short_file() {
    const char *names[2] = { "utf16le_no_bom_cjk.txt", "utf16be_no_bom_cjk.txt" };
    const char *pairs[2] = { "\xA5\x9F", "\x9F\xA5" };
    const Encoding expectedEnc[2] = { Encoding::UTF16_LE, Encoding::UTF16_BE };
    for (int variant = 0; variant < 2; ++variant) {
        std::string bytes;
        std::string expectedUtf8;
        for (int i = 0; i < 16; ++i) {
            bytes += pairs[variant];
            expectedUtf8 += "\xE9\xBE\xA5";
        }
        fs::path p = writeFile(names[variant], bytes.data(), bytes.size());
        CHECK(!p.empty());

        Document doc;
        CHECK(doc.loadFile(p.string().c_str()));
        CHECK(doc.encoding() == expectedEnc[variant]);
        char *t = doc.buffer()->text();
        CHECK(t != nullptr);
        if (t) CHECK(std::string(t) == expectedUtf8);
        free(t);
    }
}

// ---------------------------------------------------------------------------
// Error paths
// ---------------------------------------------------------------------------

static void test_nul_file_rejected_without_touching_source() {
    const std::string bytes = std::string("before\0AFTER_NUL_MUST_SURVIVE", 29);
    fs::path p = writeFile("nul.txt", bytes.data(), bytes.size());
    Document doc;
    CHECK(!doc.loadFile(p.string().c_str()));
    CHECK(doc.buffer()->length() == 0);
    CHECK(readAll(p) == bytes);

    // Explicit-length buffer text containing NUL must also be unsaveable.
    Document synthetic;
    synthetic.buffer()->insert(0, "a\0b", 3);
    const fs::path out = g_scratch / "nul_save.txt";
    CHECK(!synthetic.saveFile(out.string().c_str()));
    CHECK(!fs::exists(out));

#if defined(_WIN32)
    // UTF-16 ASCII always contains zero high bytes; it must not be rejected
    // as binary merely by the byte-oriented NUL probe.
    const std::wstring utf16 = L"AB";
    std::string le;
    le.push_back('\xFF'); le.push_back('\xFE');
    for (wchar_t ch : utf16) {
        le.push_back(static_cast<char>(ch & 0xFF));
        le.push_back(static_cast<char>((ch >> 8) & 0xFF));
    }
    const fs::path wide = writeFile("utf16_ok.txt", le.data(), le.size());
    Document wideDoc;
    CHECK(wideDoc.loadFile(wide.string().c_str()));
    char *wideText = wideDoc.buffer()->text();
    CHECK(wideText != nullptr && std::strcmp(wideText, "AB") == 0);
    free(wideText);

    // A decoded U+0000 must still be rejected before the buffer truncates it.
    std::string withNul = le;
    withNul.push_back('\0');
    withNul.push_back('\0');
    const fs::path badWide = writeFile("utf16_nul.txt", withNul.data(), withNul.size());
    Document badDoc;
    CHECK(!badDoc.loadFile(badWide.string().c_str()));
    CHECK(readAll(badWide) == withNul);
#endif
}

static void test_utf16_odd_tail_is_rejected() {
#if defined(_WIN32)
    const std::string bytes("\xFF\xFE\x41\x00\x42", 5);
    const fs::path p = writeFile("utf16_odd_tail.txt", bytes.data(), bytes.size());
    Document doc;
    CHECK(!doc.loadFile(p.string().c_str()));
    CHECK(doc.buffer()->length() == 0);
    CHECK(readAll(p) == bytes);
#endif
}

// V-61: unpaired UTF-16 surrogates must be rejected, not silently replaced
// with U+FFFD (which a save would then write back). Valid pairs still load.
static void test_utf16_unpaired_surrogate_rejected() {
#if defined(_WIN32)
    // LE BOM + lone high surrogate 0xD800 + 'A' (0x0041)
    const std::string bad("\xFF\xFE\x00\xD8\x41\x00", 6);
    fs::path p = writeFile("utf16_lone_surrogate.txt", bad.data(), bad.size());
    Document doc;
    CHECK(!doc.loadFile(p.string().c_str()));
    CHECK(readAll(p) == bad);

    // LE BOM + valid surrogate pair for U+1F600 (D83D DE00 -> 3D D8 00 DE)
    const std::string good("\xFF\xFE\x3D\xD8\x00\xDE", 6);
    fs::path p2 = writeFile("utf16_valid_pair.txt", good.data(), good.size());
    Document doc2;
    CHECK(doc2.loadFile(p2.string().c_str()));
    CHECK(doc2.buffer()->length() == 4);   // U+1F600 is 4 UTF-8 bytes
#endif
}

static void test_external_disk_change_blocks_stale_save() {
    const char original[] = "original";
    const fs::path p = writeFile("external_change.txt", original,
                                 sizeof(original) - 1);
    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    doc.buffer()->insert(doc.buffer()->length(), "-unsaved");
    CHECK(doc.isDirty());

    {
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        out << "OTHER-PROCESS-NEWER";
    }
    CHECK(!doc.saveFile());
    CHECK(readAll(p) == "OTHER-PROCESS-NEWER");
    CHECK(doc.isDirty());

    // A failed reload of a subsequently corrupted file must not rebaseline
    // the old in-memory document. The stale-save guard still compares the
    // failed file's bytes and refuses to overwrite them.
    {
        const std::string bad = std::string("bad\0NUL", 7);
        FILE *bf = nullptr;
        fopen_s(&bf, p.string().c_str(), "wb");
        CHECK(bf != nullptr);
        if (bf) { fwrite(bad.data(), 1, bad.size(), bf); fclose(bf); }
    }
    CHECK(!doc.loadFile(p.string().c_str()));
    CHECK(!doc.saveFile());
    CHECK(readAll(p).size() == 7);

    // Restore the newer disk content explicitly, then prove a successful
    // reload establishes a fresh save baseline.
    {
        std::ofstream restore(p, std::ios::binary | std::ios::trunc);
        restore << "OTHER-PROCESS-NEWER";
    }
    CHECK(doc.loadFile(p.string().c_str()));
    CHECK(!doc.isDirty());
    doc.buffer()->insert(doc.buffer()->length(), "-reloaded-edit");
    CHECK(doc.saveFile());
    CHECK(readAll(p) == "OTHER-PROCESS-NEWER-reloaded-edit");
}

static void test_path_alias_and_missing_tracked_file_fail_closed() {
#if defined(_WIN32)
    const std::string original = "alias-original";
    const fs::path p = writeFile("alias_path.txt", original.data(), original.size());
    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    doc.buffer()->append("-edit");

    auto replaceDisk = [&](const std::string& bytes) {
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    };
    replaceDisk("ALIAS-EXTERNAL");

    // A relative spelling of the already-open file is still the same tracked
    // file and must not bypass the external-content guard.
    const fs::path oldCwd = fs::current_path();
    std::error_code ec;
    fs::current_path(g_scratch, ec);
    CHECK(!ec);
    CHECK(!doc.saveFile("alias_path.txt"));
    fs::current_path(oldCwd, ec);
    CHECK(!ec);
    CHECK(readAll(p) == "ALIAS-EXTERNAL");

    // Upper-case the ASCII components while leaving non-ASCII path characters
    // untouched. File ID / path comparison must treat this as the same file.
    std::wstring upper = p.wstring();
    for (wchar_t& ch : upper)
        if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
    const fs::path alias(upper);
    CHECK(!doc.saveFile(alias.string().c_str()));
    CHECK(readAll(p) == "ALIAS-EXTERNAL");
    CHECK(doc.isDirty());

    // Once the disk version matches again, saving through the alias succeeds
    // and the freshly computed write baseline protects the following save.
    replaceDisk(original);
    CHECK(doc.saveFile(alias.string().c_str()));
    CHECK(readAll(p) == "alias-original-edit");
    replaceDisk("ALIAS-AFTER-SAVE");
    doc.buffer()->append("-second");
    CHECK(!doc.saveFile());
    CHECK(readAll(p) == "ALIAS-AFTER-SAVE");

    // A delete+replace may give the same name a new File ID. It is still the
    // tracked directory entry and its changed content must block the save.
    const std::string replaced = "REPLACED-FILE-ID";
    fs::remove(p, ec);
    CHECK(!ec);
    {
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        out.write(replaced.data(), static_cast<std::streamsize>(replaced.size()));
    }
    CHECK(!doc.saveFile());
    CHECK(readAll(p) == replaced);

    // A missing/unreadable tracked file is not "unchanged" and must not be
    // recreated by a stale buffer save.
    fs::remove(p, ec);
    CHECK(!ec);
    CHECK(!doc.saveFile());
    CHECK(!fs::exists(p));
#endif
}

static void test_equal_length_replace_after_nul_marks_dirty_and_revision() {
    Document doc;
    const std::string before = std::string("a\0BEFORE", 8);
    const std::string after  = std::string("a\0AFTER!", 8);
    doc.buffer()->insert(0, before.data(), static_cast<int>(before.size()));
    doc.markClean();
    const unsigned long long rev = doc.contentRev();

    doc.buffer()->replace(0, static_cast<int>(before.size()),
                          after.data(), static_cast<int>(after.size()));
    CHECK(doc.isDirty());
    CHECK(doc.contentRev() == rev + 1);

    // Replacing with identical bytes must remain a no-op for revision and
    // dirty state (the latter was explicitly clean before the replace).
    doc.markClean();
    const unsigned long long unchangedRev = doc.contentRev();
    doc.buffer()->replace(0, static_cast<int>(after.size()),
                          after.data(), static_cast<int>(after.size()));
    CHECK(!doc.isDirty());
    CHECK(doc.contentRev() == unchangedRev);
}

static void test_late_ansi_after_8k_prefix() {
#if defined(_WIN32)
    const std::string chinese = codepageBytes((int)GetACP(), L"\u4E2D\u6587");
    if (chinese.empty() || isValidUtf8((const unsigned char *)chinese.data(),
                                       (int)chinese.size())) return;
    std::string bytes(9000, 'a');
    bytes += "\r\n";
    bytes += chinese;
    fs::path p = writeFile("late_ansi.txt", bytes.data(), bytes.size());
    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    CHECK(doc.encoding() == Encoding::ANSI ||
          doc.encoding() == Encoding::GB18030);
    char *text = doc.buffer()->text();
    CHECK(text != nullptr);
    if (text) {
        const std::string expected = "\xE4\xB8\xAD\xE6\x96\x87";
        CHECK(std::string(text).find(expected) != std::string::npos);
        free(text);
    }
#endif
}

static void test_missing_file() {
    Document doc;
    fs::path missing = g_scratch / "nope.txt";
    CHECK(!doc.loadFile(missing.string().c_str()));   // no crash, returns false
    CHECK(doc.buffer()->length() == 0);
}

static void test_encoding_change_resaves() {
    // Load an ANSI file, switch to UTF-8, save -> the file must be UTF-8.
#if defined(_WIN32)
    const std::string bytes = codepageBytes((int)GetACP(), L"\u00E9!");
    if (bytes.empty()) return;
    if (isValidUtf8((const unsigned char *)bytes.data(), (int)bytes.size())) return;
    fs::path p = writeFile("t7.txt", bytes.data(), bytes.size());

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    char *text = doc.buffer()->text();
    CHECK(text != nullptr);
    const std::string expected = text ? text : "";
    free(text);

    doc.setEncoding(Encoding::UTF8);
    fs::path out = g_scratch / "t7_out.txt";
    CHECK(doc.saveFile(out.string().c_str()));
    CHECK(readAll(out) == expected);
#endif
}

static void test_can_encode() {
    Document doc;
    doc.buffer()->text("\xF0\x9F\x98\x80");   // U+1F600 emoji
    CHECK(doc.canEncode(Encoding::UTF8));
    CHECK(doc.canEncode(Encoding::UTF8_BOM));
    CHECK(doc.canEncode(Encoding::UTF16_LE));
    CHECK(doc.canEncode(Encoding::UTF16_BE));
    CHECK(!doc.canEncode(Encoding::ANSI));      // no ANSI codepage has emoji
    if (isEncodingAvailable(Encoding::GB18030))
        CHECK(doc.canEncode(Encoding::GB18030));
}

// ---------------------------------------------------------------------------
// B3 regression: a >= 2 GB file must be refused WITH A PROMPT, not silently.
// ftell() returns a 32-bit long on Windows and overflows to a negative
// value for such files; the old code then took the "sz < 0" branch and
// returned false without showing anything, so the user saw no reaction
// at all and the "too large" branch was unreachable.
// ---------------------------------------------------------------------------

// Records what the core layer asked the UI to show.
class RecordingBridge : public UiBridge {
public:
    int messageCount = 0;
    std::string lastTitle, lastMsg;
    void message(const char *title, const char *msg, const char *button) override {
        (void)button;
        ++messageCount;
        lastTitle = title ? title : "";
        lastMsg = msg ? msg : "";
    }
    ConfirmChoice confirm(const char *title, const char *msg,
                          const char *b0, const char *b1,
                          const char *b2) override {
        (void)title; (void)msg; (void)b0; (void)b1; (void)b2;
        return ConfirmChoice::Dismissed;   // act like the user cancelled
    }
};

// Create a file with a given LOGICAL size but ~zero disk usage (sparse).
static bool makeSparseFile(const fs::path &p, long long logicalSize) {
#if defined(_WIN32)
    HANDLE h = CreateFileW(p.wstring().c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD got = 0;
    FILE_SET_SPARSE_BUFFER sb;
    sb.SetSparse = TRUE;
    DeviceIoControl(h, FSCTL_SET_SPARSE, &sb, sizeof(sb), nullptr, 0, &got, nullptr);
    LARGE_INTEGER sz;
    sz.QuadPart = logicalSize;
    if (!SetFilePointerEx(h, sz, nullptr, FILE_BEGIN) || !SetEndOfFile(h)) {
        CloseHandle(h);
        return false;
    }
    CloseHandle(h);
    return true;
#else
    (void)p;
    (void)logicalSize;
    return false;   // test body is #if'd out on other platforms
#endif
}

static void test_over_2gb_refused_with_prompt() {
#if defined(_WIN32)
    fs::path p = g_scratch / "over_2gb.bin";
    fs::remove(p);
    CHECK(makeSparseFile(p, 2306867200LL));   // 2.2 GB logical, ~0 bytes on disk

    RecordingBridge bridge;
    setUiBridge(&bridge);

    Document doc;
    const bool opened = doc.loadFile(p.string().c_str());

    setUiBridge(nullptr);

    CHECK(!opened);                    // refused...
    CHECK(bridge.messageCount == 1);   // ...with exactly one error dialog
    CHECK(!bridge.lastTitle.empty());
    CHECK(!bridge.lastMsg.empty());    // and it is a real message, not an empty shell
    fs::remove(p);
#endif
}

static void test_under_2gb_not_refused() {
#if defined(_WIN32)
    // ~1.86 GB: below the ceiling, so it must reach the >100 MB confirm
    // (which our fake bridge dismisses) - NOT the "too large" error.
    fs::path p = g_scratch / "under_2gb.bin";
    fs::remove(p);
    CHECK(makeSparseFile(p, 2000000000LL));

    RecordingBridge bridge;
    setUiBridge(&bridge);

    Document doc;
    doc.loadFile(p.string().c_str());

    setUiBridge(nullptr);

    CHECK(bridge.messageCount == 0);   // no error dialog for a sub-2 GB file
    fs::remove(p);
#endif
}

// ---------------------------------------------------------------------------
// F1 regression: saving onto a target that carries the read-only attribute
// fails (the atomic MoveFileExW replace gets ERROR_ACCESS_DENIED) and must
// REPORT it. The old code deleted the temp file and returned false without
// showing anything, so the document stayed dirty and the user had no idea
// the save had failed.
// ---------------------------------------------------------------------------

static void setReadOnlyAttr(const fs::path &p, bool on) {
#if defined(_WIN32)
    SetFileAttributesW(p.wstring().c_str(),
                       on ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL);
#else
    (void)p;
    (void)on;
#endif
}

static void test_save_to_readonly_target_fails_loudly() {
#if defined(_WIN32)
    fs::path p = g_scratch / "readonly_target.md";
    fs::remove(p);
    {
        FILE *f = nullptr;
        fopen_s(&f, p.string().c_str(), "wb");
        CHECK(f != nullptr);
        if (f) { fputs("# read-only target\r\n", f); fclose(f); }
    }
    setReadOnlyAttr(p, true);

    RecordingBridge bridge;
    setUiBridge(&bridge);

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));   // opens fine: the attribute is not m_readOnly
    doc.buffer()->append("edited\r\n");
    CHECK(doc.isDirty());
    const bool saved = doc.saveFile(p.string().c_str());

    setUiBridge(nullptr);

    CHECK(!saved);                      // the save failed...
    CHECK(bridge.messageCount == 1);    // ...and said so - NOT silently
    CHECK(!bridge.lastMsg.empty());

    setReadOnlyAttr(p, false);
    fs::remove(p);
#endif
}

static void test_disk_state_four_values() {
    // rank2 (MiniDocs 412) 补强：把磁盘变更检测的四态语义暴露为公开查询，
    // 为「外部修改主动提示」打地基。四态：Unchanged/Changed/Missing/
    // Unreadable/Unknown，与 412 响应带回磁盘现状同构。
    const std::string original = "disk-state-original";
    const fs::path p = writeFile("disk_state.txt", original.data(), original.size());

    Document fresh;
    CHECK(fresh.diskState() == Document::DiskState::Unknown);  // 无基线

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    CHECK(doc.diskState() == Document::DiskState::Unchanged);  // 基线匹配

    {
        std::ofstream out(p, std::ios::binary | std::ios::trunc);
        out << "disk-state-CHANGED-by-external";
    }
    CHECK(doc.diskState() == Document::DiskState::Changed);    // 指纹不同

    fs::remove(p);
    CHECK(doc.diskState() == Document::DiskState::Missing);    // 跟踪文件消失
}

static void test_save_writable_target_no_dialog() {
    // A normal save must not pop any dialog (guards against over-eager
    // error reporting on the success path).
    fs::path p = g_scratch / "writable_target.md";
    fs::remove(p);
    {
        FILE *f = nullptr;
        fopen_s(&f, p.string().c_str(), "wb");
        CHECK(f != nullptr);
        if (f) { fputs("# writable target\r\n", f); fclose(f); }
    }

    RecordingBridge bridge;
    setUiBridge(&bridge);

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    doc.buffer()->append("edited\r\n");
    CHECK(doc.saveFile(p.string().c_str()));

    setUiBridge(nullptr);

    CHECK(bridge.messageCount == 0);   // success => silence
    fs::remove(p);
}

// V-28: replacing an existing file must preserve its hidden attribute.
static void test_save_preserves_hidden_attribute() {
#if defined(_WIN32)
    const fs::path p = writeFile("hidden_attr.md", "orig", 4);
    CHECK(!p.empty());
    CHECK(SetFileAttributesW(p.wstring().c_str(), FILE_ATTRIBUTE_HIDDEN) != 0);

    Document doc;
    CHECK(doc.loadFile(p.string().c_str()));
    doc.buffer()->append("-edit");
    CHECK(doc.saveFile());
    CHECK(readAll(p) == "orig-edit");

    const DWORD attrs = GetFileAttributesW(p.wstring().c_str());
    CHECK(attrs != INVALID_FILE_ATTRIBUTES);
    CHECK((attrs & FILE_ATTRIBUTE_HIDDEN) != 0);

    SetFileAttributesW(p.wstring().c_str(), FILE_ATTRIBUTE_NORMAL);
    fs::remove(p);
#endif
}

// V-28: saving through a symbolic link must update the target file and keep
// the link itself (CreateSymbolicLinkW may be denied without Developer Mode;
// the test simply skips in that case).
static void test_save_through_symlink_updates_target() {
#if defined(_WIN32)
    const fs::path target = g_scratch / "symlink_target.md";
    const fs::path link = g_scratch / "symlink_link.md";
    {
        FILE *f = nullptr;
        fopen_s(&f, target.string().c_str(), "wb");
        CHECK(f != nullptr);
        if (!f) return;
        fputs("orig", f);
        fclose(f);
    }
    if (!CreateSymbolicLinkW(link.wstring().c_str(), target.wstring().c_str(), 0)) {
        fs::remove(target);
        return;   // privilege not available: skip
    }

    Document doc;
    CHECK(doc.loadFile(link.string().c_str()));
    doc.buffer()->append("-edit");
    CHECK(doc.saveFile());

    CHECK(readAll(target) == "orig-edit");
    const DWORD attrs = GetFileAttributesW(link.wstring().c_str());
    CHECK(attrs != INVALID_FILE_ATTRIBUTES);
    CHECK((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0);

    fs::remove(link);
    fs::remove(target);
#endif
}

// ---------------------------------------------------------------------------

static void run_all() {
    makeScratch();
    test_ansi_roundtrip_file();
    test_utf8_roundtrip_file();
    test_utf8_bom_roundtrip_file();
    test_utf16le_roundtrip_file();
    test_utf16be_roundtrip_file();
    test_utf16_block_boundary_roundtrip();
    test_gb18030_roundtrip_file();
    test_gb18030_u10000_no_corruption();
    test_utf16_no_bom_cjk_short_file();
    test_nul_file_rejected_without_touching_source();
    test_utf16_odd_tail_is_rejected();
    test_utf16_unpaired_surrogate_rejected();
    test_external_disk_change_blocks_stale_save();
    test_disk_state_four_values();
    test_path_alias_and_missing_tracked_file_fail_closed();
    test_equal_length_replace_after_nul_marks_dirty_and_revision();
    test_late_ansi_after_8k_prefix();
    test_missing_file();
    test_encoding_change_resaves();
    test_can_encode();
    test_over_2gb_refused_with_prompt();
    test_under_2gb_not_refused();
    test_save_to_readonly_target_fails_loudly();
    test_save_writable_target_no_dialog();
    test_save_preserves_hidden_attribute();
    test_save_through_symlink_updates_target();
}

int main() {
    run_all();
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    if (ec) std::fprintf(stderr, "test_document scratch cleanup failed: %s\n", ec.message().c_str());
    int fails = test::failCount();
    if (ec) ++fails;
    std::fprintf(stderr, "%d checks, %d failures\n",
                 test::checkCount(), fails);
    return fails ? 1 : 0;
}
