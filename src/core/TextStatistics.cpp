#include "core/TextStatistics.h"

#include <cstdint>

namespace {

bool isAsciiWord(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '\'';
}

bool isAsciiSpace(unsigned char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '\f' || c == '\v';
}

bool isCjk(uint32_t cp)
{
    return (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x20000 && cp <= 0x2A6DF) ||
           (cp >= 0x3000 && cp <= 0x303F) ||
           (cp >= 0xFF00 && cp <= 0xFFEF) ||
           (cp >= 0x2E80 && cp <= 0x2EFF) ||
           (cp >= 0x31C0 && cp <= 0x31EF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0xAC00 && cp <= 0xD7AF) ||
           (cp >= 0x3040 && cp <= 0x309F) ||
           (cp >= 0x30A0 && cp <= 0x30FF);
}

struct Decoded {
    uint32_t cp = 0;
    std::size_t length = 1;
    bool valid = false;
};

Decoded decodeOne(const unsigned char *s, std::size_t n)
{
    Decoded d;
    if (n == 0) return d;
    const unsigned char c = s[0];
    if (c < 0x80) {
        d.cp = c;
        d.valid = true;
        return d;
    }
    std::size_t need = 0;
    uint32_t cp = 0;
    uint32_t minCp = 0;
    if (c >= 0xC2 && c <= 0xDF) { need = 2; cp = c & 0x1F; minCp = 0x80; }
    else if (c >= 0xE0 && c <= 0xEF) { need = 3; cp = c & 0x0F; minCp = 0x800; }
    else if (c >= 0xF0 && c <= 0xF4) { need = 4; cp = c & 0x07; minCp = 0x10000; }
    else return d;
    if (need > n) return d;
    for (std::size_t i = 1; i < need; ++i) {
        if ((s[i] & 0xC0) != 0x80) return d;
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    if (cp < minCp || cp > 0x10FFFF ||
        (cp >= 0xD800 && cp <= 0xDFFF) ||
        (need == 3 && c == 0xE0 && s[1] < 0xA0) ||
        (need == 4 && c == 0xF0 && s[1] < 0x90) ||
        (need == 4 && c == 0xF4 && s[1] > 0x8F))
        return d;
    d.cp = cp;
    d.length = need;
    d.valid = true;
    return d;
}

bool isUnicodeSpace(uint32_t cp)
{
    if (cp < 0x80) return isAsciiSpace(static_cast<unsigned char>(cp));
    return cp == 0x00A0 || cp == 0x1680 ||
           (cp >= 0x2000 && cp <= 0x200A) ||
           cp == 0x2028 || cp == 0x2029 || cp == 0x202F ||
           cp == 0x205F || cp == 0x3000;
}

} // namespace

bool calculateTextStatistics(const char *text, std::size_t size,
                             TextStatisticsData &out)
{
    out = TextStatisticsData{};
    if (!text && size != 0) return false;
    out.utf8Bytes = size;

    const auto *bytes = reinterpret_cast<const unsigned char *>(text);
    bool inWord = false;
    bool lineHasContent = false;
    bool paragraphHasContent = false;
    bool endedWithLineBreak = false;

    auto finishLine = [&]() {
        ++out.lines;
        if (!lineHasContent) {
            ++out.emptyLines;
            if (paragraphHasContent) {
                ++out.paragraphs;
                paragraphHasContent = false;
            }
        }
        lineHasContent = false;
        endedWithLineBreak = true;
    };

    std::size_t i = 0;
    while (i < size) {
        Decoded d = decodeOne(bytes + i, size - i);
        const uint32_t cp = d.valid ? d.cp : bytes[i];
        const std::size_t advance = d.valid ? d.length : 1;
        endedWithLineBreak = false;

        if (cp == '\r') {
            const bool crlf = i + advance < size && bytes[i + advance] == '\n';
            // Characters are code points, so CR and LF each count even though
            // the pair is only one line separator for the line/paragraph rows.
            out.characters += crlf ? 2 : 1;
            if (crlf) i += advance; // skip LF so CRLF is one separator
            finishLine();
            inWord = false;
            i += advance;
            continue;
        }
        if (cp == '\n') {
            ++out.characters;
            finishLine();
            inWord = false;
            i += advance;
            continue;
        }

        ++out.characters;
        if (!isUnicodeSpace(cp)) {
            ++out.charactersNoSpace;
            lineHasContent = true;
            paragraphHasContent = true;
        }
        if (isCjk(cp)) ++out.cjkCharacters;

        if (cp < 0x80 && isAsciiWord(static_cast<char>(cp))) {
            if (!inWord) ++out.words;
            inWord = true;
        } else {
            inWord = false;
        }
        i += advance;
    }

    if (size == 0) {
        out.lines = 1;
        out.emptyLines = 1;
    } else if (!endedWithLineBreak) {
        ++out.lines;
        if (!lineHasContent) ++out.emptyLines;
    }
    if (paragraphHasContent) ++out.paragraphs;
    return true;
}
