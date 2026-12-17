// TextStatistics.h - UI-independent text counting helpers.
#pragma once

#include <cstddef>

struct TextStatisticsData {
    std::size_t characters = 0;       // all Unicode code points, including CR/LF
    std::size_t charactersNoSpace = 0; // code points excluding Unicode/ASCII whitespace
    std::size_t cjkCharacters = 0;
    std::size_t words = 0;             // Latin/digit runs; CJK counted separately
    std::size_t paragraphs = 0;
    std::size_t lines = 0;
    std::size_t emptyLines = 0;
    std::size_t utf8Bytes = 0;
};

// Count a UTF-8 byte range. Invalid/truncated sequences are counted as one
// replacement-sized source character per invalid byte, matching the editor's
// defensive treatment of non-UTF-8 buffers without reading past `size`.
// Returns false only for null data with size > 0 or arithmetic/input limits.
bool calculateTextStatistics(const char *text, std::size_t size,
                             TextStatisticsData &out);
