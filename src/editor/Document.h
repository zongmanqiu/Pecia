// Document.h - wraps Fl_Text_Buffer with file I/O, encoding detection/conversion, dirty tracking
#pragma once

#include "core/EncodingCore.h"   // Encoding, EOL, detectEncoding, etc.
#include <FL/Fl_Text_Buffer.H>

#ifndef FL_PATH_MAX
#define FL_PATH_MAX 2048
#endif

// Document
//   Owns one Fl_Text_Buffer and tracks its file path, encoding, and
//   modified state. Used by MainWindow as the model behind each editor.
class Document {
public:
    // Result of comparing the tracked disk file against the baseline captured
    // at load/last-save time. Mirrors the four-way outcome a 412-style
    // optimistic-concurrency response carries, so a future UI can surface a
    // proactive "file changed externally" hint instead of only refusing at
    // save time. Unknown means there is no baseline (new document / Save As).
    enum class DiskState {
        Unchanged,   // fingerprint matches the baseline
        Changed,     // tracked file exists but its content differs
        Missing,     // tracked file no longer exists
        Unreadable,  // tracked file exists but its fingerprint cannot be read
        Unknown      // no baseline (m_diskFingerprint == 0)
    };

    Document();
    ~Document();

    // File I/O. loadFile() auto-detects the encoding and converts to UTF-8
    // internally. saveFile(path) writes out using the current encoding
    // (settable via setEncoding()).
    bool loadFile(const char *path);
    bool saveFile(const char *path);
    // Save to `path` using `enc`; m_encoding is updated to `enc` only when the
    // write succeeds, so a failed Save As never leaves the in-memory document
    // claiming the new encoding while the old file on disk is still intact
    // (V-29).
    bool saveFile(const char *path, Encoding enc);
    bool saveFile();                 // save to current path (Save As if none)

    // State
    bool isDirty() const { return m_dirty; }
    void markClean();
    const char *filePath() const { return m_filePath; }
    // Four-way disk state of the tracked file vs. our save baseline. Pure
    // query: no UI, no mutation. External-change detection only.
    DiskState diskState() const;
    Encoding encoding() const { return m_encoding; }
    const char *encodingName() const;     // human-readable ("UTF-8", "UTF-8 with BOM", ...)
    void setEncoding(Encoding e);         // change encoding for next save

    // True when every character in the buffer can be represented in `enc`
    // without loss (and the code page is available). The UI must call this
    // before saving to a legacy/ANSI encoding and offer "Save as UTF-8"
    // instead of silently writing '?'.
    bool canEncode(Encoding enc) const;

    // Buffer access
    Fl_Text_Buffer *buffer() const { return m_buffer; }

    // Line-ending style auto-detected on load. New files default to CRLF.
    EOL eol() const { return m_eol; }
    void setEol(EOL value) { m_eol = value; }

    // Trailing-whitespace trimming on save. Set externally (from Config)
    // whenever the document is created or the preference changes.
    bool trimTrailing() const { return m_trimTrailing; }
    void setTrimTrailing(bool on) { m_trimTrailing = on; }

    // Save-time formatting (set from Config alongside trimTrailing).
    void setSaveFormat(bool trimLeadingBlank, bool trimEndingBlank,
                       bool expandTabs, int tabWidth) {
        m_trimLeadingBlank = trimLeadingBlank;
        m_trimEndingBlank = trimEndingBlank;
        m_expandTabs = expandTabs;
        m_tabWidth = tabWidth > 0 ? tabWidth : 4;
    }

    // Read-only flag (large-file mode or external set).
    bool isReadOnly() const { return m_readOnly; }
    void setReadOnly(bool on) { m_readOnly = on; }

    // 编辑锁：由"仅预览"这类 UI 模式置位，与 isReadOnly 分开 —— 后者表示
    // 文件本身不可写（保存会被拒），前者只锁编辑，保存/另存为仍针对原文
    // 照常可用（2026-11-01 用户定）。所有会写 buffer 的入口统一查
    // isEditable()，新增入口也必须查，否则就是绕过能力锁。
    bool isEditLocked() const { return m_editLocked; }
    void setEditLocked(bool on) { m_editLocked = on; }
    bool isEditable() const { return !m_readOnly && !m_editLocked; }

    // Detect encoding from the first few bytes of a file (see
    // core/EncodingCore.h - detectEncoding()).

    // Dirty callback target (called by Fl_Text_Buffer)
    static void modifyCallback(int pos, int nInserted, int nDeleted,
                               int nRestyled, const char *deletedText,
                               void *cbArg);

    // Total line count (logical '\n' lines + 1), cached: a full-buffer
    // count_lines() costs ~50 ms on a 50 MB file, and callers like the
    // line-number gutter width calculation would otherwise rescan the
    // whole buffer on every font-size change. The cache is invalidated
    // by the buffer's own modify callback (modifyCallback below).
    int lineCount();

    // Monotonic content revision, bumped on every real content change
    // (same triggers that invalidate m_lineCount, plus loadWithEncoding).
    // The markdown preview uses it to decide "did the text change since
    // the last render?" in O(1). It used to keep a full copy of the
    // rendered text (m_lastRenderedMd) and string-compare it, which meant
    // three whole-document allocations per refresh tick — ~150 MB of
    // alloc+copy every 5 s on a 50 MB file, on the UI thread.
    unsigned long long contentRev() const { return m_contentRev; }

private:
    Fl_Text_Buffer *m_buffer;
    char            m_filePath[FL_PATH_MAX];
    Encoding        m_encoding;
    bool            m_dirty;
    bool            m_readOnly;
    bool            m_editLocked = false;   // 仅预览等 UI 模式的编辑锁（见 isEditable）
    EOL             m_eol;
    bool            m_trimTrailing;
    bool            m_trimLeadingBlank = false;
    bool            m_trimEndingBlank = false;
    bool            m_expandTabs = false;
    int             m_tabWidth = 4;
    int             m_lineCount = -1;   // cached count_lines(0,len)+1; -1 = dirty
    unsigned long long m_contentRev = 1;  // 起步为 1：0 表示"从未渲染过"
    // Content fingerprint of the disk version loaded or last written by this
    // document. Zero means no baseline (new document / Save As), not an empty
    // file. Once a loaded file has a baseline, an unreadable tracked path is
    // rejected rather than treated as unchanged. Used only for external-change
    // detection, never as a signature.
    unsigned long long m_diskFingerprint = 0;

    void setDirty(bool v);

    // Detect dominant line-ending style from a UTF-8 text block.
    void detectEOL(const char *text, int len);

    // Load file content with a specific encoding into m_buffer
    bool loadWithEncoding(const char *path, Encoding enc);
    bool saveWithEncoding(const char *path, Encoding enc);
    bool verifyUnchangedDiskVersion(const char *path);
};
