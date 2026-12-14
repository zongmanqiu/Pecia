// MatchHighlight.cpp - search-match highlight manager implementation.
// See MatchHighlight.h. The match-marking loop uses searchForward via a
// callback so the find bar (which owns the FLTK search semantics) does
// not need to be coupled into this class.
#include "ui/MatchHighlight.h"

#include "editor/Editor.h"

#include <FL/Fl_Text_Buffer.H>

#include <cstdlib>
#include <cstring>

namespace {
// Same ASCII word definition as FindReplace/SearchCore. This tiny predicate
// stays local because the match-highlight test target intentionally does not
// link SearchCore.cpp; do not widen it independently of search semantics.
bool highlightWordChar(char c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || c == '_';
}

bool highlightWholeWordOk(const char *text, int len, int found, int needleLen) {
    return text && found >= 0 && needleLen > 0 && found + needleLen <= len &&
           (found == 0 || !highlightWordChar(text[found - 1])) &&
           (found + needleLen == len ||
            !highlightWordChar(text[found + needleLen]));
}
} // namespace

bool MatchHighlight::highlightAll(Editor *editor, const char *needle,
                                  int needleLen, bool matchCase, bool wholeWord) {
    if (!editor) return false;
    Fl_Text_Buffer *buf = editor->buffer();
    if (!buf) return false;
    int len = buf->length();
    if (len <= 0) return false;

    // Large files: no highlight AND no counting (both require full-file
    // work: an equal-size style buffer, or a full scan per match - either
    // freezes the UI for seconds on hundreds of MB). Find Next/Prev still
    // work normally.
    if (len > kLargeFindHighlightLimitBytes) {
        return false;
    }

    // Collect every match as a half-open byte range. search_forward
    // returns matches in buffer order, so the ranges are already sorted.
    m_ranges.clear();
    // Entrance validation: needleLen must be positive and agree with the
    // string. A zero length makes `pos = found + needleLen` stay on the
    // same match forever; a wrong length paints ranges past the buffer.
    // An empty/inconsistent needle is simply "no matches" (same result as
    // the empty-needle case the tests rely on).
    if (needle && *needle && needleLen > 0 &&
        needleLen == (int)std::strlen(needle)) {
        char *fullText = wholeWord ? buf->text() : nullptr;
        const int searchLen = wholeWord ? buf->length() : 0;
        int pos = 0;
        int found = 0;
        while (buf->search_forward(pos, needle, &found, matchCase ? 1 : 0) != 0) {
            if (!wholeWord || highlightWholeWordOk(fullText, searchLen, found, needleLen))
                m_ranges.emplace_back(found, found + needleLen);
            pos = found + needleLen;
            if (pos >= len) break;
        }
        if (fullText) std::free(fullText);
    }

    // The Editor owns the style buffer and repaints matches (style 'D')
    // together with the current-line and URL highlights in one layer.
    editor->setMatchRanges(m_ranges);
    m_active = true;
    return true;
}

void MatchHighlight::clear(Editor *editor) {
    if (!editor) return;
    editor->clearMatchRanges();
    m_ranges.clear();
    m_active = false;
}
