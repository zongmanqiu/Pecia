// Document.cpp - Fl_Text_Buffer wrapper with full encoding support
#include "Document.h"

#include "core/UiBridge.h"
#include "core/I18n.h"
#include <FL/filename.H>
#include <FL/fl_string_functions.h>
#include <FL/fl_utf8.h>      // fl_fopen

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <new>          // std::bad_alloc
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// Read at most this many bytes when detecting the encoding
static const int DETECT_BUF = 8192;

// Substitute printf-style placeholders without ever passing a translated
// INI string to snprintf as its format argument. Only the numeric/string
// placeholders used by Document messages are understood.
static std::string documentMessage(const char *key,
                                   const std::vector<std::string> &values) {
    std::string text = I18n::get(key);
    size_t valueIndex = 0;
    for (size_t pos = 0; pos < text.size() && valueIndex < values.size();) {
        if (text[pos] != '%' || pos + 1 >= text.size()) { ++pos; continue; }
        if (text[pos + 1] == '%') { text.erase(pos, 1); pos += 1; continue; }
        size_t end = pos + 1;
        while (end < text.size() &&
               (text[end] == '.' || (text[end] >= '0' && text[end] <= '9') ||
                text[end] == '-' || text[end] == '+'))
            ++end;
        if (end < text.size() && (text[end] == 's' || text[end] == 'f')) {
            text.replace(pos, end - pos + 1, values[valueIndex++]);
            pos += values[valueIndex - 1].size();
        } else {
            ++pos;
        }
    }
    return text;
}

// Localized text for a Win32 error code (GetLastError()). The CRT errno is
// NOT set by Win32 API failures such as MoveFileExW, so strerrorLocalized()
// would report a stale or unrelated error - use this for those paths.
// FormatMessageW + WideCharToMultiByte(CP_UTF8): the system message text is
// UTF-16 in the local language, and Pecia's internal strings are UTF-8 -
// feeding the ANSI (FormatMessageA) text straight in produced mojibake.
static std::string win32ErrorText()
{
#if defined(_WIN32)
    wchar_t *buf = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER |
                                   FORMAT_MESSAGE_FROM_SYSTEM |
                                   FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, GetLastError(),
                                   MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
                                   (LPWSTR)&buf, 0, nullptr);
    std::string s;
    if (n > 0 && buf) {
        const int need = WideCharToMultiByte(CP_UTF8, 0, buf, (int)n,
                                             nullptr, 0, nullptr, nullptr);
        if (need > 0) {
            s.resize((size_t)need);
            WideCharToMultiByte(CP_UTF8, 0, buf, (int)n, &s[0], need,
                                nullptr, nullptr);
        }
    }
    if (buf) LocalFree(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    if (s.empty()) s = I18n::get("error.unknown");
    return s;
#else
    return std::string();
#endif
}

Document::Document()
    : m_buffer(new Fl_Text_Buffer())
    , m_encoding(Encoding::UTF8)
    , m_dirty(false)
    , m_readOnly(false)
    , m_eol(EOL::CRLF)
    , m_trimTrailing(false) {   // caller (MainWindow) sets from Config
    m_filePath[0] = '\0';
    m_buffer->add_modify_callback(modifyCallback, this);
}

Document::~Document() {
    // Remove the modify callback before destroying the buffer so no stray
    // callback can fire on a half-destroyed Document (matches the add in
    // the constructor / the editor's buffer-null pattern elsewhere).
    if (m_buffer) m_buffer->remove_modify_callback(modifyCallback, this);
    delete m_buffer;
}

// ---------------------------------------------------------------------------
// Dirty tracking
// ---------------------------------------------------------------------------

void Document::modifyCallback(int pos, int nInserted, int nDeleted,
                              int /*nRestyled*/, const char *deletedText,
                              void *cbArg) {
    Document *self = static_cast<Document *>(cbArg);
    if (!self) return;
    // Ignore zero-size notifications (e.g. tab_distance() on an empty
    // buffer fires a "restyle" callback with 0/0).
    if (!nInserted && !nDeleted) return;
    // tab_distance() fires (0, len, len, ...) with the UNCHANGED text.
    // Only mark dirty when a whole-buffer equal-length replace actually
    // changed the content (otherwise attaching an editor to a loaded
    // document makes it look dirty and triggers a spurious "Unsaved
    // Changes" prompt on every file open).
    if (pos == 0 && nInserted == nDeleted && nInserted > 0 &&
        nInserted == self->m_buffer->length() && deletedText) {
        char *cur = self->m_buffer->text();
        // Compare explicit lengths: strcmp stops at an embedded NUL and can
        // mistake a changed suffix for an unchanged restyle.
        bool same = cur && deletedText &&
            memcmp(cur, deletedText, static_cast<size_t>(nInserted)) == 0;
        free(cur);
        if (same) return;
    }
    self->setDirty(true);
    // Any real content change invalidates the cached line count (keep in
    // sync with the dirty-tracking guards above: zero-size notifications
    // and no-op whole-buffer replaces don't change line counts either).
    self->m_lineCount = -1;
    // Same guards apply: only real content changes bump the revision, so
    // the preview's "unchanged → skip" test can't be fooled by restyles.
    ++self->m_contentRev;
}

int Document::lineCount() {
    if (m_lineCount < 0)
        m_lineCount = m_buffer->count_lines(0, m_buffer->length()) + 1;
    return m_lineCount;
}

void Document::setDirty(bool v) {
    m_dirty = v;
}

void Document::markClean() {
    m_dirty = false;
}

void Document::setEncoding(Encoding e) {
    if (isEncodingAvailable(e)) m_encoding = e;
}

// True when every character in the buffer can be written in `enc` without
// loss. ANSI/GB18030 go through the same conversion used by saveFile(), so
// the check cannot disagree with the actual write.
bool Document::canEncode(Encoding enc) const {
    if (!isEncodingAvailable(enc)) return false;
    char *text = m_buffer->text();
    int len = text ? (int)strlen(text) : 0;
    bool ok = true;
    if (enc == Encoding::UTF8) {
        ok = isValidUtf8((const unsigned char *)text, len);
    } else if (enc == Encoding::UTF8_BOM) {
        ok = isValidUtf8((const unsigned char *)text, len);
    } else if (enc == Encoding::UTF16_LE || enc == Encoding::UTF16_BE) {
        wchar_t *w = nullptr; int wlen = 0;
        ok = utf8ToWide(text, len, &w, &wlen);
        delete[] w;
    } else {
        int cp = encodingToCodePage(enc);
        if (cp == 0) cp = CP_ACP;
        char *out = nullptr; int outLen = 0; bool lossy = false;
        ok = utf8ToCodepage(cp, text, len, &out, &outLen, &lossy) && !lossy;
        delete[] out;
    }
    free(text);
    return ok;
}

// ---------------------------------------------------------------------------
// EOL detection - scan text and pick the dominant line-ending style.
// If no line endings are found, keep the default (CRLF for new files).
// ---------------------------------------------------------------------------
void Document::detectEOL(const char *text, int len) {
    int crlfCount = 0, lfCount = 0, crCount = 0;
    for (int i = 0; i < len; ) {
        if (text[i] == '\r') {
            if (i + 1 < len && text[i + 1] == '\n') {
                ++crlfCount;
                i += 2;
            } else {
                ++crCount;
                i += 1;
            }
        } else if (text[i] == '\n') {
            ++lfCount;
            i += 1;
        } else {
            i += 1;
        }
    }
    // Pick the dominant style (tie goes to CRLF > LF > CR).
    if (crlfCount >= lfCount && crlfCount >= crCount)
        m_eol = EOL::CRLF;
    else if (lfCount >= crCount)
        m_eol = EOL::LF;
    else
        m_eol = EOL::CR;
    // If all counts are 0 (empty file), keep the constructor default (CRLF).
}

const char *Document::encodingName() const {
    return encodingDisplayName(m_encoding);
}

// ---------------------------------------------------------------------------
// File loading with encoding conversion
// ---------------------------------------------------------------------------

bool Document::loadFile(const char *path) {
    if (!path || !path[0] || std::strlen(path) >= FL_PATH_MAX) {
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), I18n::get("error.open_failed"),
                       I18n::get("dlg.ok"));
        return false;
    }
    // Peek at the file to detect encoding. IMPORTANT: the sample must end
    // on a complete UTF-8 character. If DETECT_BUF cuts a multi-byte
    // character in half, isValidUtf8() rejects the trailing truncated
    // sequence and a perfectly valid UTF-8 file gets misdetected as
    // ANSI/GBK - which then decodes it into mojibake. So the trailing
    // partial sequence is trimmed off before detection (see below).
    FILE *fp = fl_fopen(path, "rb");
    if (!fp) {
        const std::string msg = documentMessage("error.open_failed",
            {path, I18n::strerrorLocalized(errno)});
        if (UiBridge *b = uiBridge()) b->message(I18n::get("error.title"), msg.c_str(), I18n::get("dlg.ok"));
        return false;
    }
    unsigned char buf[DETECT_BUF + 8];
    int n = (int)fread(buf, 1, DETECT_BUF, fp);

    // Trim the sample to end on a complete UTF-8 character. DETECT_BUF can
    // cut ANY multi-byte character in half - including a 4-byte character
    // straddling the boundary whose last sampled byte is a continuation
    // byte (0x80-0xBF), not a lead byte. The old extend-only logic could
    // not fix that case (its comment claimed it "cannot happen", which is
    // wrong), so a valid UTF-8 file got misdetected as GBK and opened as
    // mojibake. Trimming a few trailing bytes never affects detection: the
    // remaining prefix is the same UTF-8 byte stream.
    if (n > 0) {
        int cut = 0;           // bytes to drop from the end
        int conts = 0;         // continuation bytes seen scanning backwards
        for (int i = n - 1; i >= 0 && conts < 4 && cut < 4; --i) {
            unsigned char b = buf[i];
            if ((b & 0xC0) == 0x80) {   // continuation byte
                ++conts;
                ++cut;
                continue;
            }
            // Lead byte: the character it starts is complete iff all its
            // continuation bytes are inside the sample.
            int total = 1;
            if ((b & 0xE0) == 0xC0) total = 2;        // 110xxxxx
            else if ((b & 0xF0) == 0xE0) total = 3;   // 1110xxxx
            else if ((b & 0xF8) == 0xF0) total = 4;   // 11110xxx
            if (total > 1 && conts + 1 < total) {
                ++cut;   // drop the lead byte too (incomplete character)
            }
            break;
        }
        n -= cut;
    }
    fclose(fp);

    // BOM can be decided from the prefix. For BOM-less files the final
    // encoding is validated against the COMPLETE file in loadWithEncoding():
    // an 8 KiB ASCII prefix must not hide GBK/ANSI bytes later in the file.
    m_encoding = detectEncoding(buf, n);
    if (m_encoding == Encoding::UTF8 && n >= 3 &&
        (unsigned char)buf[0] == 0xEF && (unsigned char)buf[1] == 0xBB &&
        (unsigned char)buf[2] == 0xBF)
        m_encoding = Encoding::UTF8_BOM;
    return loadWithEncoding(path, m_encoding);
}

static unsigned long long diskContentFingerprint(const unsigned char *data,
                                                 size_t size);

bool Document::loadWithEncoding(const char *path, Encoding enc) {
    // Read whole file into memory
    FILE *fp = fl_fopen(path, "rb");
    if (!fp) {
        const std::string msg = documentMessage("error.open_failed",
            {path, I18n::strerrorLocalized(errno)});
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), msg.c_str(), I18n::get("dlg.ok"));
        return false;
    }
    // 64-bit file size. A plain long is 32-bit on Windows, so ftell()
    // overflows to a negative value for files at/over 2 GB - the old
    // code then took the "sz < 0" branch and returned SILENTLY, so
    // opening a 2 GB+ file did nothing at all: no error, no prompt,
    // and the "too large" branch below was unreachable.
#if defined(_WIN32)
    _fseeki64(fp, 0, SEEK_END);
    long long sz = _ftelli64(fp);
    _fseeki64(fp, 0, SEEK_SET);
#else
    fseeko(fp, 0, SEEK_END);
    long long sz = ftello(fp);
    fseeko(fp, 0, SEEK_SET);
#endif
    if (sz < 0) {
        // Rare: the size could not be determined at all. Report it
        // instead of failing quietly.
        const std::string msg = documentMessage("error.open_failed",
            {path, I18n::strerrorLocalized(errno)});
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), msg.c_str(), I18n::get("dlg.ok"));
        fclose(fp);
        return false;
    }

    // Technical ceiling: Fl_Text_Buffer addresses text with 32-bit int
    // positions; anything at/over 2 GB would overflow and corrupt. Files
    // below this are allowed (opening a multi-hundred-MB file may be slow
    // or run out of RAM - that is the user's choice, warned about below).
    const long long MAX_FILE_SIZE = 2147483647LL;   // 2 GB - 1 (int position limit)
    if (sz >= MAX_FILE_SIZE) {
        double gb = sz / (1024.0 * 1024.0 * 1024.0);
        char num[32];
        snprintf(num, sizeof(num), "%.2f", gb);
        const std::string msg = documentMessage("error.too_large", {num});
        if (UiBridge *b = uiBridge()) b->message(I18n::get("error.title"), msg.c_str(), I18n::get("dlg.ok"));
        fclose(fp);
        return false;
    }

    // Large files (>100 MB): ask the user how to open. Editing multi-hundred-
    // MB files in a gap buffer is slow and can hang, so read-only viewing is
    // the recommended default; full editing is offered but explicitly warned.
    const long LARGE_FILE_THRESHOLD = 100L * 1024 * 1024;  // 100 MB
    if (sz > LARGE_FILE_THRESHOLD) {
        double mb = sz / (1024.0 * 1024.0);
        // Never feed the translation to printf as a format string: a stray
        // '%' in a translated/edited ini would be UB. Format the number
        // separately and substitute the "%.0f" placeholder literally.
        char numBuf[32];
        snprintf(numBuf, sizeof(numBuf), "%.0f", mb);
        // Substitute the "%.0f" placeholder (never as a printf format string,
        // to avoid UB on a stray '%' in a translated/edited ini). Using
        // find/replace instead of a hand-rolled char scan avoids off-by-one
        // mistakes in the placeholder length.
        std::string msgText = I18n::get("confirm.largefile.msg");
        const std::string ph = "%.0f";
        size_t at;
        while ((at = msgText.find(ph)) != std::string::npos) {
            msgText.replace(at, ph.size(), numBuf);
        }
        // Map buttons to choices:
        //   是 / Yes  (First)       -> read-only viewing (recommended)
        //   否 / No   (Second)      -> full editing
        //   取消 / Cancel (Third/Dismissed) -> do not open the file
        ConfirmChoice choice = ConfirmChoice::First;  // safe default if no UI bridge
        if (UiBridge *b = uiBridge())
            choice = b->confirm(I18n::get("confirm.largefile.title"), msgText.c_str(),
                                I18n::get("dlg.yes"), I18n::get("dlg.no"), I18n::get("dlg.cancel"));
        if (choice == ConfirmChoice::Third || choice == ConfirmChoice::Dismissed) {
            fclose(fp);
            return false;   // user cancelled opening
        }
        if (choice == ConfirmChoice::First) {
            m_readOnly = true;   // 是 — view only
        }
        // choice == Second: leave m_readOnly as-is (false) for full editing
    }

    // Allocation failure (out of memory): report it instead of crashing
    // the whole application (other tabs may hold unsaved work).
    char *raw = nullptr;
    try {
        raw = new char[sz + 1];
    } catch (const std::bad_alloc &) {
        char num[32];
        snprintf(num, sizeof(num), "%.0f", sz / (1024.0 * 1024.0));
        const std::string msg = documentMessage("error.out_of_memory", {num});
        if (UiBridge *b = uiBridge()) b->message(I18n::get("error.title"), msg.c_str(), I18n::get("dlg.ok"));
        fclose(fp);
        return false;
    }
    size_t rd = fread(raw, 1, (size_t)sz, fp);
    fclose(fp);
    // A short read means the file shrank mid-read or hit an I/O error: do
    // NOT hand the truncated bytes to the editor as if they were the whole
    // file (that would silently drop content and mark the doc clean).
    if (rd != (size_t)sz) {
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), I18n::get("error.read_failed"),
                       I18n::get("dlg.ok"));
        delete[] raw;
        return false;
    }
    raw[rd] = 0;
    // Keep the candidate fingerprint local until decoding and buffer loading
    // have fully succeeded. A failed reload must NOT re-baseline an old
    // document: otherwise its stale buffer could overwrite the bad/changed
    // file on the next save.
    unsigned long long loadedDiskFingerprint = diskContentFingerprint(
        reinterpret_cast<const unsigned char *>(raw), rd);
    if (loadedDiskFingerprint == 0) loadedDiskFingerprint = 1;

    // Fl_Text_Buffer::text(const char*) is NUL-terminated. Loading a file
    // containing U+0000 would therefore expose only the prefix while the
    // document was marked clean, and saving would destroy the rest. Reject
    // such input explicitly instead of silently truncating it.
    auto rejectBinary = [&]() {
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), I18n::get("error.decode_failed"),
                       I18n::get("dlg.ok"));
        delete[] raw;
        return false;
    };

    int utf8Start = 0;
    if (enc == Encoding::UTF8_BOM && rd >= 3 &&
        (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB &&
        (unsigned char)raw[2] == 0xBF)
        utf8Start = 3;

    // UTF-16 legitimately contains zero high bytes for ASCII characters, so
    // only byte-oriented encodings use the raw-byte NUL probe. UTF-16 is
    // checked after decoding below.
    if ((enc == Encoding::UTF8 || enc == Encoding::UTF8_BOM ||
         enc == Encoding::ANSI || enc == Encoding::GB18030) &&
        memchr(raw + utf8Start, 0, (size_t)rd - (size_t)utf8Start) != nullptr)
        return rejectBinary();

    // The prefix detector is intentionally cheap. Validate BOM-less UTF-8
    // against the entire file before trusting it; otherwise a GBK sequence
    // appearing after the first 8 KiB is fed to FLTK as raw non-UTF-8.
    if (enc == Encoding::UTF8 &&
        !isValidUtf8(reinterpret_cast<const unsigned char *>(raw), (int)rd)) {
        enc = isEncodingAvailable(Encoding::GB18030) ? Encoding::GB18030
                                                     : Encoding::ANSI;
        m_encoding = enc;
    }
    if (enc == Encoding::UTF8_BOM &&
        !isValidUtf8(reinterpret_cast<const unsigned char *>(raw + utf8Start),
                     (int)rd - utf8Start)) {
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), I18n::get("error.decode_failed"),
                       I18n::get("dlg.ok"));
        delete[] raw;
        return false;
    }

    char *utf8 = nullptr; int utf8Len = 0;

    switch (enc) {
    case Encoding::UTF8:
        m_buffer->text(raw);
        detectEOL(raw, (int)rd);
        delete[] raw;
        break;

    case Encoding::UTF8_BOM: {
        m_buffer->text(raw + utf8Start);
        detectEOL(raw + utf8Start, (int)(rd - utf8Start));
        delete[] raw;
        break;
    }

    case Encoding::UTF16_LE:
    case Encoding::UTF16_BE: {
        // Skip BOM if present (2 bytes)
        int start = 0;
        if (rd >= 2 && (unsigned char)raw[0] == 0xFF && (unsigned char)raw[1] == 0xFE) start = 2;
        if (rd >= 2 && (unsigned char)raw[0] == 0xFE && (unsigned char)raw[1] == 0xFF) start = 2;
        // A UTF-16 code unit is exactly two bytes. Silently dropping an odd
        // tail would load successfully and permanently delete it on save.
        if (((rd - static_cast<size_t>(start)) & 1u) != 0)
            return rejectBinary();
        int wlen = (int)(rd - start) / 2;
        wchar_t *w = new wchar_t[wlen + 1];
        const unsigned char *p = reinterpret_cast<const unsigned char *>(raw + start);
        if (enc == Encoding::UTF16_LE) {
            for (int i = 0; i < wlen; ++i) {
                w[i] = (wchar_t)(p[i * 2] | (p[i * 2 + 1] << 8));
            }
        } else {
            for (int i = 0; i < wlen; ++i) {
                w[i] = (wchar_t)((p[i * 2] << 8) | p[i * 2 + 1]);
            }
        }
        w[wlen] = 0;
        const bool converted = wideToUtf8(w, wlen, &utf8, &utf8Len);
        if (!converted || (utf8Len > 0 && !utf8)) {
            delete[] w;
            delete[] utf8;
            return rejectBinary();
        }
        if (utf8 && memchr(utf8, 0, static_cast<size_t>(utf8Len)) != nullptr) {
            delete[] w;
            delete[] utf8;
            return rejectBinary();   // releases raw[] and reports the error
        }
        m_buffer->text(utf8 ? utf8 : "");
        if (utf8) detectEOL(utf8, utf8Len);
        delete[] w;
        delete[] raw;
        delete[] utf8;
        break;
    }

    case Encoding::ANSI:
    case Encoding::GB18030: {
        // ANSI = system codepage (CP_ACP; GBK on Chinese Windows), exactly
        // like Notepad. GB18030 uses CP54936 when the runtime probe says it
        // is available.
        int cp = encodingToCodePage(enc);
        if (cp == 0) cp = CP_ACP;
        if (codepageToUtf8(cp, raw, (int)rd, &utf8, &utf8Len)) {
            m_buffer->text(utf8);
            detectEOL(utf8, utf8Len);
            delete[] utf8;
        } else {
            // Do not feed raw bytes into the UTF-8 text buffer: that would
            // garble the document silently. Report the decode failure.
            if (UiBridge *b = uiBridge())
                b->message(I18n::get("error.title"), I18n::get("error.decode_failed"),
                           I18n::get("dlg.ok"));
            delete[] raw;
            return false;
        }
        delete[] raw;
        break;
    }
    }

    fl_strlcpy(m_filePath, path, FL_PATH_MAX);
    m_diskFingerprint = loadedDiskFingerprint;
    // Bump the revision explicitly: m_buffer->text() above does fire the
    // modify callback, but that callback deliberately treats a whole-buffer
    // equal-length replace as "nothing changed" (see the tab_distance guard),
    // so it can swallow the load. The preview must see a freshly opened
    // document as changed regardless.
    ++m_contentRev;
    markClean();
    return true;
}

// ---------------------------------------------------------------------------
// External-change detection (not a cryptographic hash)
// ---------------------------------------------------------------------------

struct DiskContentHasher {
    unsigned long long h1 = 1469598103934665603ULL;
    unsigned long long h2 = 1099511628211ULL;
    size_t total = 0;

    void append(const unsigned char *data, size_t size)
    {
        // Two independent FNV-1a lanes make accidental same-fingerprint
        // changes negligibly unlikely for an editor change detector. This is
        // explicitly NOT a security boundary against a malicious collision.
        for (size_t i = 0; i < size; ++i) {
            h1 ^= data[i];
            h1 *= 1099511628211ULL;
            h2 = (h2 ^ data[i] ^
                  (static_cast<unsigned long long>(total + i) << 17)) *
                 1469598103934665603ULL;
        }
        total += size;
    }

    unsigned long long finish() const
    {
        return h1 ^ (h2 + 0x9e3779b97f4a7c15ULL + (h1 << 6) + (h1 >> 2));
    }
};

static unsigned long long diskContentFingerprint(const unsigned char *data,
                                                 size_t size)
{
    DiskContentHasher hasher;
    hasher.append(data, size);
    return hasher.finish();
}

static bool streamFileFingerprint(const char *path, unsigned long long& out)
{
    FILE *fp = fl_fopen(path, "rb");
    if (!fp) return false;
    // Hash while reading: materializing the whole file would double peak
    // memory (hundreds of MB for the large-file samples) just to compare.
    DiskContentHasher hasher;
    unsigned char chunk[65536];
    for (;;) {
        const size_t n = fread(chunk, 1, sizeof(chunk), fp);
        if (n > 0) hasher.append(chunk, n);
        if (n < sizeof(chunk)) {
            if (ferror(fp)) { fclose(fp); return false; }
            break;
        }
    }
    fclose(fp);
    out = hasher.finish();
    return true;
}

#if defined(_WIN32)
struct DiskFileIdentity {
    unsigned long volume = 0;
    unsigned long indexHigh = 0;
    unsigned long indexLow = 0;
};

static bool queryDiskFileIdentity(const char *path, DiskFileIdentity& id)
{
    if (!path || !path[0]) return false;
    const int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    if (n <= 0) return false;
    std::wstring wide(static_cast<size_t>(n), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, &wide[0], n) != n)
        return false;
    while (!wide.empty() && wide.back() == L'\0') wide.pop_back();
    HANDLE h = CreateFileW(wide.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok = GetFileInformationByHandle(h, &info) != 0;
    CloseHandle(h);
    if (!ok) return false;
    id.volume = info.dwVolumeSerialNumber;
    id.indexHigh = info.nFileIndexHigh;
    id.indexLow = info.nFileIndexLow;
    return true;
}

static bool absolutePathKey(const char *path, std::wstring& key)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    if (n <= 0) return false;
    std::wstring wide(static_cast<size_t>(n), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, &wide[0], n) != n)
        return false;
    while (!wide.empty() && wide.back() == L'\0') wide.pop_back();

    const DWORD capacity = GetFullPathNameW(wide.c_str(), 0, nullptr, nullptr);
    if (capacity == 0) return false;
    std::vector<wchar_t> full(capacity, L'\0');
    if (GetFullPathNameW(wide.c_str(), capacity, full.data(), nullptr) == 0)
        return false;
    key.assign(full.data());
    return true;
}

static bool sameTrackedFilePath(const char *path, const char *trackedPath)
{
    if (std::strcmp(path, trackedPath) == 0) return true;

    // Compare the absolute spelling first: if the directory entry itself
    // matches, a replaced file (and therefore a new File ID) must still be
    // treated as the tracked path so its content fingerprint is checked.
    std::wstring fullA, fullB;
    const bool haveAbsolute = absolutePathKey(path, fullA) &&
                              absolutePathKey(trackedPath, fullB);
    if (haveAbsolute &&
        CompareStringOrdinal(fullA.c_str(), -1, fullB.c_str(), -1, TRUE) ==
            CSTR_EQUAL)
        return true;

    // File IDs additionally cover 8.3 names, hard links and (for CreateFile's
    // default follow behaviour) symbolic links.
    DiskFileIdentity a{}, b{};
    if (queryDiskFileIdentity(path, a) && queryDiskFileIdentity(trackedPath, b))
        return a.volume == b.volume && a.indexHigh == b.indexHigh &&
               a.indexLow == b.indexLow;
    return false;
}
#else
static bool sameTrackedFilePath(const char *path, const char *trackedPath)
{
    return std::strcmp(path, trackedPath) == 0;
}
#endif

bool Document::verifyUnchangedDiskVersion(const char *path)
{
    if (!path || !path[0] || !m_filePath[0])
        return true;  // New document or Save As: no prior version to protect.
    if (!sameTrackedFilePath(path, m_filePath))
        return true;  // Save As to a different file, not the tracked version.
    // A tracked path with an unknown baseline cannot be proven unchanged.
    // Fail closed instead of treating the zero sentinel as "no protection".
    if (m_diskFingerprint == 0) return false;
    unsigned long long current = 0;
    // An unreadable tracked file must not be treated as unchanged either.
    if (!streamFileFingerprint(path, current)) return false;
    return current == m_diskFingerprint;
}

Document::DiskState Document::diskState() const
{
    // rank2 补强（MiniDocs 412 同构）：把保存时的 fail-closed 指纹判定升级
    // 为公开四态查询，供未来「外部修改主动提示」使用。纯查询、不改保存行为；
    // 与 verifyUnchangedDiskVersion 同源（同一 m_diskFingerprint 基线 +
    // streamFileFingerprint），但独立实现以免触碰已验证的保存路径。
    if (!m_filePath[0] || m_diskFingerprint == 0)
        return DiskState::Unknown;   // 无基线：新建 / Save As
    unsigned long long current = 0;
    if (!streamFileFingerprint(m_filePath, current)) {
        DWORD attr = GetFileAttributesA(m_filePath);
        if (attr == INVALID_FILE_ATTRIBUTES) {
            DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
                return DiskState::Missing;    // 跟踪文件已消失
        }
        return DiskState::Unreadable;         // 存在但读不出指纹
    }
    return current == m_diskFingerprint ? DiskState::Unchanged : DiskState::Changed;
}

bool Document::saveFile(const char *path) {
    return saveWithEncoding(path, m_encoding);
}

bool Document::saveFile() {
    if (!m_filePath[0]) return false;
    return saveFile(m_filePath);
}

bool Document::saveWithEncoding(const char *path, Encoding enc) {
    if (!path || !path[0] || std::strlen(path) >= FL_PATH_MAX) {
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), I18n::get("error.save_failed"),
                       I18n::get("dlg.ok"));
        return false;
    }
    if (!verifyUnchangedDiskVersion(path)) {
        const std::string msg = documentMessage("error.save_failed",
            {path, "the file was changed by another program; reload it before saving"});
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), msg.c_str(), I18n::get("dlg.ok"));
        return false;
    }
    const int bufferLen = m_buffer->length();
    char *bufferText = m_buffer->text_range(0, bufferLen);
    const char *text = bufferText;
    int textLen = bufferLen;
    if (!bufferText || memchr(bufferText, 0, (size_t)bufferLen) != nullptr) {
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), I18n::get("error.encode_failed"),
                       I18n::get("dlg.ok"));
        free(bufferText);
        return false;
    }

    // Save-time formatting pipeline: copy the text, then apply (in order)
    // per-line trailing trim -> leading blank trim -> ending blank trim
    // -> tab expansion -> EOL normalization. All steps are pure text
    // transforms; the live buffer is untouched.
    char *trimBuf = nullptr;
    const char *src = text;
    int srcLen = textLen;
    if (m_trimTrailing || m_trimLeadingBlank || m_trimEndingBlank) {
        trimBuf = new char[textLen + 1];
        memcpy(trimBuf, text, textLen);
        trimBuf[textLen] = '\0';
        src = trimBuf;
        srcLen = textLen;
        if (m_trimTrailing)
            srcLen = trimTrailingWhitespace(trimBuf, srcLen);
        if (m_trimLeadingBlank)
            srcLen = trimLeadingBlank(trimBuf, srcLen);
        if (m_trimEndingBlank)
            srcLen = trimEndingBlank(trimBuf, srcLen);
    }

    // Tab expansion (grows the buffer, so it needs its own allocation).
    char *expanded = nullptr;
    int expandedLen = 0;
    if (m_expandTabs &&
        !expandTabsToSpaces(src, srcLen, m_tabWidth, &expanded, &expandedLen)) {
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), I18n::get("error.encode_failed"),
                       I18n::get("dlg.ok"));
        free(bufferText);
        delete[] trimBuf;
        return false;
    }
    if (expanded) {
        src = expanded;
        srcLen = expandedLen;
    }

    // Normalize line endings before encoding conversion. A failed growth
    // calculation must abort the save rather than silently skip the requested
    // conversion and write the original bytes under a different EOL setting.
    char *normalized = nullptr;
    int normalizedLen = 0;
    if (!normalizeLineEndings(src, srcLen, m_eol, &normalized, &normalizedLen)) {
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), I18n::get("error.encode_failed"),
                       I18n::get("dlg.ok"));
        free(bufferText);
        delete[] expanded;
        delete[] trimBuf;
        return false;
    }

    const char *writeData = normalized ? normalized : src;
    int writeLen = normalized ? normalizedLen : srcLen;

    // Atomic replace: write to a same-directory temp file first, then
    // rename it over the real path once fully flushed. A crash / power
    // loss / disk-full mid-write then leaves the original file intact
    // instead of a truncated half-written one (the old direct "wb" write
    // destroyed the user's copy). Same directory => same volume => the
    // rename is atomic on every platform.
    static unsigned long saveSequence = 0;
    const unsigned long pid =
#if defined(_WIN32)
        (unsigned long)GetCurrentProcessId();
#else
        0;
#endif
    const std::string tmpPath = std::string(path) + ".pecia_tmp." +
                                std::to_string(pid) + "." +
                                std::to_string(++saveSequence);

    FILE *fp = fl_fopen(tmpPath.c_str(), "wb");
    if (!fp) {
        const std::string msg = documentMessage("error.save_failed",
            {path, I18n::strerrorLocalized(errno)});
        if (UiBridge *b = uiBridge())
            b->message(I18n::get("error.title"), msg.c_str(), I18n::get("dlg.ok"));
        ::free((void*)bufferText);
        delete[] expanded;
        delete[] normalized;
        delete[] trimBuf;
        return false;
    }

    // Check every write: on disk-full / device errors fwrite silently
    // succeeds-or-short-writes; without checking we would mark the file
    // clean and lose the user's data on the next close. Hash exactly the
    // bytes successfully handed to the stream so a successful save can set
    // its baseline without another privileged/risky read of the target.
    DiskContentHasher writtenContent;
    auto writeAll = [&](const void *buf, size_t n) -> bool {
        if (fp == nullptr || fwrite(buf, 1, n, fp) != n) return false;
        writtenContent.append(static_cast<const unsigned char *>(buf), n);
        return true;
    };

    bool ok = true;
    switch (enc) {
    case Encoding::UTF8:
        ok = writeAll(writeData, (size_t)writeLen);
        break;

    case Encoding::UTF8_BOM: {
        const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
        ok = writeAll(bom, 3) && writeAll(writeData, (size_t)writeLen);
        break;
    }

    case Encoding::UTF16_LE: {
        const unsigned char bom[2] = { 0xFF, 0xFE };
        ok = writeAll(bom, 2);
        wchar_t *w = nullptr; int wlen = 0;
        if (utf8ToWide(writeData, writeLen, &w, &wlen)) {
            for (int i = 0; i < wlen && ok; ++i) {
                unsigned char lo = w[i] & 0xFF;
                unsigned char hi = (w[i] >> 8) & 0xFF;
                ok = writeAll(&lo, 1) && writeAll(&hi, 1);
            }
            delete[] w;
        } else { ok = false; }
        break;
    }

    case Encoding::UTF16_BE: {
        const unsigned char bom[2] = { 0xFE, 0xFF };
        ok = writeAll(bom, 2);
        wchar_t *w = nullptr; int wlen = 0;
        if (utf8ToWide(writeData, writeLen, &w, &wlen)) {
            for (int i = 0; i < wlen && ok; ++i) {
                unsigned char lo = w[i] & 0xFF;
                unsigned char hi = (w[i] >> 8) & 0xFF;
                ok = writeAll(&hi, 1) && writeAll(&lo, 1);
            }
            delete[] w;
        } else { ok = false; }
        break;
    }

    case Encoding::ANSI:
    case Encoding::GB18030: {
        int cp = encodingToCodePage(enc);
        if (cp == 0) cp = CP_ACP;
        char *out = nullptr; int outLen = 0;
        bool lossy = false;
        if (utf8ToCodepage(cp, writeData, writeLen, &out, &outLen, &lossy)) {
            if (lossy) {
                // Safety net: the UI should have offered "Save as UTF-8"
                // before we got here. Never write '?' substitutions.
                ok = false;
                if (UiBridge *b = uiBridge())
                    b->message(I18n::get("error.title"), I18n::get("error.lossy_save"),
                               I18n::get("dlg.ok"));
            } else {
                ok = writeAll(out, (size_t)outLen);
            }
            delete[] out;
        } else {
            ok = false;
            if (UiBridge *b = uiBridge())
                b->message(I18n::get("error.title"), I18n::get("error.encode_failed"),
                           I18n::get("dlg.ok"));
        }
        break;
    }
    }

    // Flush then close, and treat a failed flush/close as a failed save.
    if (fflush(fp) != 0) ok = false;
    if (fclose(fp) != 0) ok = false;
    fp = nullptr;

    // Swap the temp file into place (or clean it up on any failure).
    if (ok) {
#if defined(_WIN32)
        // MOVEFILE_WRITE_THROUGH: 数据落盘后才返回，掉电也不会两份皆失。
        int pn = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
        int tn = MultiByteToWideChar(CP_UTF8, 0, tmpPath.c_str(), -1, nullptr, 0);
        bool renamed = false;
        if (pn > 0 && tn > 0) {
            std::wstring pw(pn, L'\0'), tw(tn, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, path, -1, &pw[0], pn);
            MultiByteToWideChar(CP_UTF8, 0, tmpPath.c_str(), -1, &tw[0], tn);
            while (!pw.empty() && pw.back() == L'\0') pw.pop_back();
            while (!tw.empty() && tw.back() == L'\0') tw.pop_back();
            renamed = MoveFileExW(tw.c_str(), pw.c_str(),
                                  MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
            if (!renamed) {
                DeleteFileW(tw.c_str());
                // The atomic replace failed - most commonly the target
                // carries the read-only attribute (ERROR_ACCESS_DENIED),
                // or the file is locked by another process. The temp file
                // is gone and the original is untouched, so no data is
                // lost, but returning false SILENTLY makes a failed save
                // look like a successful one: the document stays dirty and
                // the user never learns why. Report it, exactly like the
                // temp-file failure above.
                const std::string msg = documentMessage("error.save_failed",
                    {path, win32ErrorText()});
                if (UiBridge *b = uiBridge())
                    b->message(I18n::get("error.title"), msg.c_str(), I18n::get("dlg.ok"));
            }
        }
        ok = renamed;
#else
        if (rename(tmpPath.c_str(), path) != 0) {
            remove(tmpPath.c_str());
            ok = false;
        }
#endif
    } else {
        remove(tmpPath.c_str());
    }

    ::free((void*)bufferText);
    delete[] expanded;
    delete[] normalized;
    delete[] trimBuf;

    if (ok) {
        fl_strlcpy(m_filePath, path, FL_PATH_MAX);
        m_diskFingerprint = writtenContent.finish();
        if (m_diskFingerprint == 0) m_diskFingerprint = 1;
        markClean();
    }
    return ok;
}
