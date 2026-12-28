// test_undo_guard.cpp - regression tests for the undo-to-empty hang.
//
// Root cause (verified via crash dump + disassembly, FLTK 1.4.5):
//   Fl_Text_Buffer::count_lines()/line_start()/next_char() hang when a
//   position argument exceeds the buffer length: next_char(pos) returns
//   pos itself once pos >= length, so the caller's `while (pos < end)`
//   loop never advances and spins forever.
//   Trigger: undo/redo invokes the modify callback while the cursor is
//   still stale (e.g. pos=4 on an empty buffer), then updateStatusBar()
//   calls count_lines(0, pos) -> infinite loop -> GUI freeze.
//
// The fix lives in Pecia code (MainWindow::cbModify / updateStatusBar /
// Editor::updateLineHighlight / draw): clamp every position to
// [0, buffer->length()] before calling FLTK position scans.
//
// These tests run the dangerous calls on a worker thread with a timeout,
// so a regression fails the suite instead of hanging it.
#include <FL/Fl_Text_Buffer.H>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                  \
        }                                                                  \
    } while (0)

#define CHECK_EQ(a, b)                                                      \
    do {                                                                    \
        long long va = (long long)(a), vb = (long long)(b);                 \
        if (va != vb) {                                                     \
            fprintf(stderr, "FAIL %s:%d: %s == %s (%lld vs %lld)\n",         \
                    __FILE__, __LINE__, #a, #b, va, vb);                    \
            ++g_failures;                                                   \
        }                                                                   \
    } while (0)

static int g_failures = 0;

// Run fn on a worker thread; return true iff it finishes within ms.
// A hanging thread is detached (the test process exits anyway, and CTest
// enforces its own timeout as a backstop). Both the callable and the done
// flag are held by shared_ptr captured BY VALUE into the thread: a detached
// worker therefore never references this function's stack frame, even if it
// finishes after we have returned. Callers that pass a lambda capturing local
// state must likewise give that state shared ownership (see test 1 below).
static bool runWithTimeout(std::function<void()> fn, int ms) {
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto work = std::make_shared<std::function<void()>>(std::move(fn));
    std::thread t([work, done] {
        (*work)();
        *done = true;
    });
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (!done->load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (done->load()) {
        t.join();
        return true;
    }
    t.detach();
    return false;
}

// 1. Demonstrate the upstream FLTK 1.4.5 hang: count_displayed_characters(
//    0, 4) on an empty buffer never returns (next_char returns pos itself
//    once pos >= length, so the while loop never advances). count_lines()
//    has its own bounds-protected byte scan and is safe - the hang is in
//    count_displayed_characters(), which updateStatusBar() calls.
static void test_fltk_hang_exists() {
    // Under AddressSanitizer this intentionally-triggered FLTK defect
    // (byte_at on an empty buffer dereferences nullptr) aborts the whole
    // process before later tests can run - skip it there.
    if (getenv("PECIA_SKIP_HANG_TEST")) {
        fprintf(stderr, "hang-test skipped (ASan build)\n");
        return;
    }
    // This call HANGS by design, so its worker is detached and outlives this
    // function. Give the buffer shared ownership and capture it by value:
    // otherwise the detached thread would keep touching this stack object
    // after return (use-after-free).
    auto buf = std::make_shared<Fl_Text_Buffer>(64);
    CHECK_EQ(buf->length(), 0);
    bool finished = runWithTimeout(
        [buf] { volatile int r = buf->count_displayed_characters(0, 4); (void)r; }, 300);
    // Expected: HANGS (finished == false). FLTK 1.4.5 never returns.
    CHECK(!finished);
    if (finished) {
        fprintf(stderr, "note: FLTK count_displayed_characters no longer hangs "
                        "(upstream fix?) - revisit this test and the clamp rationale\n");
    }
}

// 2. The Pecia fix: clamp the stale cursor to the buffer length before
//    scanning. With the clamp, the exact same calls return instantly.
static void test_clamped_calls_safe_on_empty() {
    Fl_Text_Buffer buf(64);          // empty
    int pos = 4;                     // stale cursor after undo
    int blen = buf.length();         // 0
    if (pos > blen) pos = blen;      // <-- the fix (same logic as updateStatusBar)

    bool finished = runWithTimeout([&] {
        int line = buf.count_lines(0, pos) + 1;
        int lineStart = buf.line_start(pos);
        int col = buf.count_displayed_characters(lineStart, pos) + 1;
        CHECK(line == 1);
        CHECK(lineStart == 0);
        CHECK(col == 1);
    }, 2000);
    CHECK(finished);
}

// 3. Same guard for the line-highlight path (Editor::updateLineHighlight /
//    draw clamp pos before line_start/line_end).
static void test_clamped_line_calls_safe_on_empty() {
    Fl_Text_Buffer buf(64);
    int pos = 4;
    int len = buf.length();
    if (pos < 0) pos = 0;
    if (pos > len) pos = len;

    bool finished = runWithTimeout([&] {
        int lineStart = buf.line_start(pos);
        int lineEnd = buf.line_end(pos);
        if (lineEnd > len) lineEnd = len;
        CHECK(lineStart == 0);
        CHECK(lineEnd == 0);
    }, 2000);
    CHECK(finished);
}

// 4. Normal text keeps working (no regression from the clamp).
static void test_clamp_does_not_affect_normal_buffer() {
    Fl_Text_Buffer buf(64);
    buf.text("hello\nworld");
    int len = buf.length();
    int pos = 5;                       // after "hello"
    if (pos > len) pos = len;          // no-op here
    bool finished = runWithTimeout([&] {
        // FLTK semantics: count_lines stops before endPos (exclusive),
        // counting only complete newlines in the half-open range.
        CHECK(buf.count_lines(0, pos) == 0);     // "hello" - no newline yet
        CHECK(buf.count_lines(0, len) == 1);     // one newline in whole buffer
        CHECK(buf.line_start(pos) == 0);
        CHECK(buf.line_end(pos) == 5);
    }, 2000);
    CHECK(finished);
}

// 5. The clamp has to exist in the SHIPPING code, not just in this file.
//
// Tests 2-4 prove the clamp *would* work; they re-implement it locally because
// MainWindow cannot be linked here. That leaves the obvious hole: delete the
// guard from production and every test above still passes. So read the two
// real call sites and assert the guard is still there and still ahead of the
// scan. Coarse by design - it pins "the clamp was not removed", not its shape.
static std::string readSource(const char *rel) {
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) return {};
    // Tests run from build/, so build/.. is the repo root and main/ is beside it.
    std::filesystem::path mainDir =
        std::filesystem::path(exe).parent_path().parent_path() / "main";
    std::ifstream f(mainDir / rel, std::ios::binary);
    if (!f) return {};
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static void test_production_keeps_the_clamp() {
    // updateStatusBar(): the clamp must precede the call that hangs.
    const std::string mw = readSource("src/ui/MainWindow_files.cpp");
    CHECK(!mw.empty());
    if (!mw.empty()) {
        const size_t scan = mw.find("count_displayed_characters");
        CHECK(scan != std::string::npos);
        // rfind searches backwards from `scan`: the guard must be above it.
        CHECK(mw.rfind("if (pos > blen) pos = blen;", scan) != std::string::npos);
    }

    // Editor::draw / updateLineHighlight: line_start/line_end take `pos`, so the
    // clamps must be in that file at all. (Two distinct guards: `len` for the
    // highlight path, `blen` for the draw path.)
    const std::string ed = readSource("src/editor/Editor.cpp");
    CHECK(!ed.empty());
    if (!ed.empty()) {
        CHECK(ed.find("if (pos > len) pos = len;") != std::string::npos);
        CHECK(ed.find("if (pos > blen) pos = blen;") != std::string::npos);
    }
}

// 6. A grouped transaction must redo atomically as well as undo atomically.
//    Undo pushes one generated redo action per primitive event. Those events
//    must inherit the original group flag; otherwise redo() stops after the
//    first event and leaves the transaction half re-applied.
static void test_grouped_transaction_redo_is_atomic() {
    Fl_Text_Buffer buf;
    buf.text("one two three");
    buf.undo_begin();
    buf.replace(0, 3, "111");
    buf.replace(4, 7, "222");
    buf.replace(8, 13, "333");
    buf.undo_end();

    CHECK(buf.text() != nullptr && std::strcmp(buf.text(), "111 222 333") == 0);
    CHECK(buf.undo());
    char *text = buf.text();
    CHECK(text != nullptr && std::strcmp(text, "one two three") == 0);
    free(text);

    CHECK(buf.redo());
    text = buf.text();
    CHECK(text != nullptr && std::strcmp(text, "111 222 333") == 0);
    free(text);

    // The regenerated undo transaction must remain grouped too.
    CHECK(buf.undo());
    text = buf.text();
    CHECK(text != nullptr && std::strcmp(text, "one two three") == 0);
    free(text);
}

// V-56/V-57: adjacent transactions, redo boundaries and yankcut must be
// separated by transaction id, not by a boolean group flag.
static bool bufEquals(Fl_Text_Buffer &b, const char *s) {
    char *t = b.text();
    bool same = t && std::strcmp(t, s) == 0;
    free(t);
    return same;
}

static void test_cross_transaction_undo_boundaries() {
    // 1. Two adjacent transactions: one undo() reverts only the second.
    {
        Fl_Text_Buffer b;
        b.text("cat dog cat");
        b.undo_begin(); b.replace(0, 3, "pig"); b.undo_end();   // "pig dog cat"
        b.undo_begin(); b.replace(8, 11, "dog"); b.undo_end();  // "pig dog dog"
        CHECK(bufEquals(b, "pig dog dog"));
        CHECK(b.undo());
        CHECK(bufEquals(b, "pig dog cat"));
        CHECK(b.undo());
        CHECK(bufEquals(b, "cat dog cat"));
    }
    // 2. Group G + plain P: first redo() must not eat P.
    {
        Fl_Text_Buffer b;
        b.text("0123456789");
        b.undo_begin(); b.replace(2, 3, "A"); b.replace(6, 7, "B"); b.undo_end();
        b.insert(0, "P");
        CHECK(bufEquals(b, "P01A345B789"));
        CHECK(b.undo());
        CHECK(bufEquals(b, "01A345B789"));
        CHECK(b.undo());
        CHECK(bufEquals(b, "0123456789"));
        CHECK(b.redo());
        CHECK(bufEquals(b, "01A345B789"));
        CHECK(b.redo());
        CHECK(bufEquals(b, "P01A345B789"));
    }
    // 3. V-57 direction A: pre-transaction remove + in-transaction insert.
    {
        Fl_Text_Buffer b;
        b.text("0123456789");
        b.remove(5, 8);                       // "0123489"
        b.undo_begin();
        b.insert(5, "ABC");
        b.insert(0, "Z");
        b.undo_end();
        CHECK(b.undo());
        CHECK(bufEquals(b, "0123489"));
    }
    // 4. V-57 direction B: in-transaction remove + post-transaction typing.
    {
        Fl_Text_Buffer b;
        b.text("0123456789");
        b.undo_begin(); b.remove(5, 8); b.undo_end();  // "0123489"
        b.insert(5, "x");                              // "01234x89"
        CHECK(b.undo());
        CHECK(bufEquals(b, "0123489"));
    }
    // 5. Nested undo_begin/undo_end stays one transaction.
    {
        Fl_Text_Buffer b;
        b.text("ab");
        b.undo_begin(); b.insert(2, "c");
        b.undo_begin(); b.insert(3, "d"); b.undo_end();
        b.undo_end();
        CHECK(bufEquals(b, "abcd"));
        CHECK(b.undo());
        CHECK(bufEquals(b, "ab"));
        CHECK(b.redo());
        CHECK(bufEquals(b, "abcd"));
    }
}

int main() {
    test_fltk_hang_exists();
    test_clamped_calls_safe_on_empty();
    test_clamped_line_calls_safe_on_empty();
    test_clamp_does_not_affect_normal_buffer();
    test_production_keeps_the_clamp();
    test_grouped_transaction_redo_is_atomic();
    test_cross_transaction_undo_boundaries();
    fprintf(stderr, "%s\n", g_failures == 0 ? "ALL PASS" : "FAILURES");
    return g_failures == 0 ? 0 : 1;
}
