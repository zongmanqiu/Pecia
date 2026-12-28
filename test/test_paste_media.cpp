// test_paste_media.cpp - Editor::pasteMedia() end-to-end over the REAL
// clipboard (r042e). The feature had zero coverage since 1.1.2 and its
// skip paths were silent, which read as broken; the probe proved the core
// logic was fine, so these tests pin BOTH the working paths and the new
// status-line notices:
//   1. file (CF_HDROP)      -> true, copy lands, link inserted
//   2. bitmap (CF_DIB)      -> true, png lands, link inserted
//   3. plain text           -> false, NO notice (text must win, silently)
//   4. unsaved document     -> false + notice "paste.nosave"
//   5. read-only document   -> false + notice "paste.readonly"
// Fixtures own their Editor and destroy it in ~PmFixture. In smoke/headless
// mode the Editor destructor is safe here: no window/IME hook was ever
// attached (pasteMedia only reads the clipboard and writes files), so the
// teardown reduces to clearing highlight_data() and deleting the style
// buffer. The Document (and the text buffer it owns) is a fixture member and
// outlives the Editor destructor, which runs before member destruction.
#include "editor/Editor.h"
#include "editor/Document.h"
#include "editor/ImageAttach.h"
#include "core/SettingsProvider.h"

#include <FL/Fl.H>
#include <FL/Fl_Text_Buffer.H>

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;

static int failures = 0;
static int checks = 0;
#define CHECK(cond) do { ++checks; \
    if (!(cond)) { ++failures; \
        std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

// ---- settings stub: only the paste-media switch is on ---------------------
class PmSettings : public SettingsProvider {
public:
    bool autoIndent = false;
    bool getPasteMediaPath() const override { return true; }
    int  getTabWidth() const override { return 4; }
    bool getAutoIndent() const override { return autoIndent; }
    bool getDetectUrls() const override { return false; }
    void getFont(int &font, int &size) const override { font = FL_COURIER; size = 12; }
    bool getHighlightCurrentLine() const override { return false; }
    bool getShowWhitespace() const override { return false; }
    bool getWrap() const override { return false; }
    bool getMultiTab() const override { return true; }
    int  getLongLineMarker() const override { return 0; }
    bool getAlwaysOnTop() const override { return false; }
    bool getShowStatusbar() const override { return false; }
    bool getTrimTrailingWhitespace() const override { return false; }
    void getLang(char *buf, int len, const char *) const override {
        strncpy_s(buf, len, "en", _TRUNCATE);
    }
    void getWindow(int &, int &, int &, int &, int &) const override {}
};

// ---- clipboard writers (real clipboard, real formats) ---------------------
struct DropFilesRec {           // DROPFILES is behind an IE-level guard here
    DWORD pFiles;
    POINT pt;
    BOOL  fNC;
    BOOL  fWide;
};

static bool setHdrop(const std::wstring &path) {
    if (!OpenClipboard(nullptr)) return false;
    EmptyClipboard();
    SIZE_T bytes = sizeof(DropFilesRec) + (path.size() + 2) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!g) { CloseClipboard(); return false; }
    auto *df = static_cast<DropFilesRec *>(GlobalLock(g));
    // GlobalAlloc(GMEM_MOVEABLE) does not zero the block: pt/fNC (and any
    // padding) were uninitialized garbage handed to the clipboard consumer.
    ZeroMemory(df, sizeof(DropFilesRec));
    df->pFiles = sizeof(DropFilesRec);
    df->fWide = TRUE;
    wcscpy(reinterpret_cast<wchar_t *>(df + 1), path.c_str());
    GlobalUnlock(g);
    BOOL ok = SetClipboardData(CF_HDROP, g) != nullptr;
    CloseClipboard();
    return ok != FALSE;
}

static bool setDib(int w, int h) {
    if (!OpenClipboard(nullptr)) return false;
    EmptyClipboard();
    SIZE_T pixels = (SIZE_T)w * h * 4;
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + pixels);
    if (!g) { CloseClipboard(); return false; }
    auto *bih = static_cast<BITMAPINFOHEADER *>(GlobalLock(g));
    // Zero the fields we do not set (biXPelsPerMeter/biYPelsPerMeter/
    // biClrUsed/biClrImportant) instead of leaking uninitialized heap bits.
    ZeroMemory(bih, sizeof(BITMAPINFOHEADER));
    bih->biSize = sizeof(BITMAPINFOHEADER);
    bih->biWidth = w;
    bih->biHeight = -h;
    bih->biPlanes = 1;
    bih->biBitCount = 32;
    bih->biCompression = BI_RGB;
    bih->biSizeImage = (DWORD)pixels;
    auto *bits = reinterpret_cast<unsigned char *>(bih + 1);
    for (SIZE_T i = 0; i < pixels; i += 4) {
        bits[i] = 0x30; bits[i + 1] = 0x80; bits[i + 2] = 0xE0; bits[i + 3] = 0xFF;
    }
    GlobalUnlock(g);
    BOOL ok = SetClipboardData(CF_DIB, g) != nullptr;
    CloseClipboard();
    return ok != FALSE;
}

static bool setText(const wchar_t *text) {
    if (!OpenClipboard(nullptr)) return false;
    EmptyClipboard();
    SIZE_T bytes = (wcslen(text) + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!g) { CloseClipboard(); return false; }
    memcpy(GlobalLock(g), text, bytes);
    GlobalUnlock(g);
    BOOL ok = SetClipboardData(CF_UNICODETEXT, g) != nullptr;
    CloseClipboard();
    return ok != FALSE;
}

// ---- fixture: one editor wired to one saved document ----------------------
struct PmFixture {
    PmSettings settings;
    Editor *ed;
    Document doc;
    std::string dir;

    explicit PmFixture(bool saved) {
        char tmp[MAX_PATH];
        GetTempPathA(MAX_PATH, tmp);
        dir = std::string(tmp) + "pm_test_" +
            std::to_string(GetCurrentProcessId()) + "_" +
            std::to_string(GetTickCount64());
        std::error_code ec;
        fs::create_directories(fs::path(image_attach::widen(dir)), ec);
        ed = new Editor(0, 0, 400, 200, &settings);
        if (saved) {
            std::string p = dir + "\\doc.md";
            { std::ofstream f(p.c_str(), std::ios::binary); f << "# t\n"; }
            doc.loadFile(p.c_str());
        }
        ed->setDoc(&doc);
        ed->buffer(doc.buffer());
    }

    // Safe headless destruction: run before members are torn down so `doc`
    // (and the buffer the Editor points at) is still alive during teardown.
    ~PmFixture() { delete ed; }

    void clearClipboard() {
        if (OpenClipboard(nullptr)) { EmptyClipboard(); CloseClipboard(); }
    }
};

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    // This test clears and overwrites the REAL clipboard without restoring it,
    // and never deletes its %TEMP%\pm_test_* fixtures. Gate it behind an
    // explicit opt-in so the default build gate does not destroy the user's
    // clipboard. Return 77 (CTest SKIP_RETURN_CODE) rather than 0 so a skipped
    // test is reported honestly as Skipped, never as a false Passed.
    if (!std::getenv("PECIA_PASTE_MEDIA_GATE")) {
        std::printf("PECIA-PASTE-MEDIA-SKIP: set PECIA_PASTE_MEDIA_GATE=1 to run the real-clipboard test\n");
        return 77;
    }
    // This test owns and clears the REAL clipboard. A CTest RUN_SERIAL label
    // cannot coordinate two independent CTest trees or manual test runs.
    HANDLE clipboardLock = CreateMutexW(nullptr, FALSE,
        L"Local\\Pecia.test_paste_media.clipboard");
    if (!clipboardLock) {
        std::printf("FAIL: cannot create clipboard mutex (%lu)\n", GetLastError());
        return 1;
    }
    const DWORD wait = WaitForSingleObject(clipboardLock, 30000);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED) {
        std::printf("FAIL: clipboard mutex wait=%lu error=%lu\n",
                    wait, GetLastError());
        CloseHandle(clipboardLock);
        return 1;
    }
    Fl::lock();
    PmFixture base(true);
    std::string srcFile = base.dir + "\\src_file.txt";
    { std::ofstream f(srcFile.c_str(), std::ios::binary); f << "x"; }

    // ---- 1. file ----
    base.clearClipboard();
    CHECK(setHdrop(image_attach::widen(srcFile)));
    CHECK(base.ed->pasteMedia());
    CHECK(fs::exists(fs::path(image_attach::widen(base.dir + "\\doc\\src_file.txt"))));
    CHECK(strstr(base.doc.buffer()->text(), "doc/src_file.txt") != nullptr);

    // ---- 2. bitmap ----
    base.clearClipboard();
    CHECK(setDib(4, 3));
    CHECK(base.ed->pasteMedia());
    bool png = false;
    for (auto &e : fs::directory_iterator(fs::path(image_attach::widen(base.dir + "\\doc"))))
        if (e.path().extension() == L".png") png = true;
    CHECK(png);

    // ---- 3. text wins, silently ----
    base.clearClipboard();
    CHECK(setText(L"words"));
    CHECK(!base.ed->pasteMedia());

    // ---- 4. unsaved document -> false + paste.nosave ----
    {
        PmFixture unsaved(false);
        unsaved.clearClipboard();
        CHECK(setHdrop(image_attach::widen(srcFile)));
        std::string got;
        unsaved.ed->setPasteNotice([&got](const char *key) { got = key; });
        CHECK(!unsaved.ed->pasteMedia());
        CHECK(got == "paste.nosave");
    }

    // ---- 5. locked document -> false + paste.readonly ----
    {
        PmFixture ro(true);
        ro.doc.setEditLocked(true);   // isEditable() = !readOnly && !editLocked
        ro.clearClipboard();
        CHECK(setHdrop(image_attach::widen(srcFile)));
        std::string got;
        ro.ed->setPasteNotice([&got](const char *key) { got = key; });
        CHECK(!ro.ed->pasteMedia());
        CHECK(got == "paste.readonly");
    }

    // ---- 6. read-only Enter / auto-indent must not mutate the buffer ----
    {
        PmFixture ro(true);
        ro.doc.setReadOnly(true);
        ro.settings.autoIndent = true;
        ro.doc.buffer()->text("  body");
        ro.ed->insert_position(ro.doc.buffer()->length());
        const std::string before = ro.doc.buffer()->text();
        Fl::e_keysym = FL_Enter;
        Fl::e_state = 0;
        Fl::e_text = const_cast<char *>("\r");
        Fl::e_length = 1;
        static_cast<Fl_Text_Editor *>(ro.ed)->handle(FL_KEYBOARD);
        Fl::e_keysym = FL_KP_Enter;
        static_cast<Fl_Text_Editor *>(ro.ed)->handle(FL_KEYBOARD);
        Fl::e_keysym = 0;
        Fl::e_text = nullptr;
        Fl::e_length = 0;
        char *afterText = ro.doc.buffer()->text();
        const std::string after = afterText ? afterText : "";
        if (afterText) free(afterText);
        CHECK(after == before);
        ro.doc.markClean();   // fixture setup loaded text; isolate edit dirtiness
        CHECK(!ro.doc.isDirty());
        Fl::e_keysym = FL_Enter;
        Fl::e_state = 0;
        static_cast<Fl_Text_Editor *>(ro.ed)->handle(FL_KEYBOARD);
        CHECK(!ro.doc.isDirty());
        Fl::e_keysym = 0;
    }

    // ---- 7. same size, different bytes must not reuse attachment ----
    {
        PmFixture attach(true);
        const fs::path assetDir = fs::path(image_attach::widen(attach.dir + "\\doc"));
        std::error_code ec;
        fs::remove_all(assetDir, ec);
        const fs::path srcA = fs::path(image_attach::widen(attach.dir)) / "a" / "same.txt";
        const fs::path srcB = fs::path(image_attach::widen(attach.dir)) / "b" / "same.txt";
        fs::create_directories(srcA.parent_path(), ec);
        fs::create_directories(srcB.parent_path(), ec);
        { std::ofstream f(srcA, std::ios::binary | std::ios::trunc); f << "AAAA"; }
        { std::ofstream f(srcB, std::ios::binary | std::ios::trunc); f << "BBBB"; }

        attach.clearClipboard();
        CHECK(setHdrop(srcA.wstring()));
        CHECK(attach.ed->pasteMedia());
        attach.clearClipboard();
        CHECK(setHdrop(srcB.wstring()));
        CHECK(attach.ed->pasteMedia());

        const fs::path first = assetDir / "same.txt";
        const fs::path second = assetDir / "same-1.txt";
        CHECK(fs::exists(first, ec));
        CHECK(fs::exists(second, ec));
        std::ifstream inA(first, std::ios::binary);
        std::ifstream inB(second, std::ios::binary);
        const std::string gotA((std::istreambuf_iterator<char>(inA)),
                               std::istreambuf_iterator<char>());
        const std::string gotB((std::istreambuf_iterator<char>(inB)),
                               std::istreambuf_iterator<char>());
        CHECK(gotA == "AAAA");
        CHECK(gotB == "BBBB");
    }

    std::printf("%d checks, %d failures\n", checks, failures);
    ReleaseMutex(clipboardLock);
    CloseHandle(clipboardLock);
    return failures ? 1 : 0;
}
