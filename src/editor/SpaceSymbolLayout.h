// SpaceSymbolLayout.h - pure layout walker for whitespace-dot overlays.
//
// Why this exists: FLTK's position_to_xy() re-measures the prefix from the
// display row's start on every call. Asking it once per space made an
// unwrapped long physical row cost O(spaces * row length): a 93 KB JSON line
// with 10k spaces froze Pecia's first paint for minutes. This walker moves
// through one display row left-to-right instead: it skips everything left of
// the viewport with a single measurement, binary-searches the left boundary
// only when a style run crosses it, and stops at the right boundary.
// Measurement and drawing stay at the call site (tests can supply fakes).
#pragma once

namespace space_symbol_layout {

// Walks the spaces of one display row whose byte range is [0, len).
//   viewLeft/viewRight: visible horizontal band in row-local pixels (x = 0
//                       at the row start, before horizontal scrolling).
//   tabWidth:           pixels per tab stop (matches FLTK's col_to_x).
//   styleAt(index):     style byte for text[index].
//   measure(ptr, len, style): advance width of a complete UTF-8 slice.
//   onSpace(offset, x, width): called for each space cell overlapping the
//                       viewport; offset is relative to the row start.
template <class StyleAt, class Measure, class OnSpace>
void forEachVisibleSpace(const char *text, int len,
                         double viewLeft, double viewRight, double tabWidth,
                         StyleAt &&styleAt, Measure &&measure, OnSpace &&onSpace)
{
    if (!text || len <= 0 || !(viewRight > viewLeft)) return;

    int i = 0;
    double x = 0.0;
    while (i < len) {
        if (x >= viewRight) break;

        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\t') {
            const double w = tabWidth > 0.0
                ? static_cast<double>(static_cast<int>(x / tabWidth) + 1) * tabWidth - x
                : measure(text + i, 1, styleAt(i));
            x += w;
            ++i;
            continue;
        }
        if (c == '\n' || c == '\r') {
            ++i;
            continue;
        }

        // Keep each measurement inside one style run and away from tabs:
        // the caller measures a slice in a single font/style.
        const int segStart = i;
        const int style = styleAt(segStart);
        int j = segStart + 1;
        while (j < len) {
            const unsigned char cj = static_cast<unsigned char>(text[j]);
            if (cj == '\t' || cj == '\n' || cj == '\r') break;
            if (styleAt(j) != style) break;
            ++j;
        }

        int cur = segStart;
        if (x < viewLeft) {
            const double whole = measure(text + segStart, j - segStart, style);
            if (x + whole <= viewLeft) {
                x += whole;
                i = j;
                continue;
            }

            // This run crosses the left viewport edge. Find the last code
            // point boundary whose prefix still ends at/before the edge, so
            // the forward scan below only walks visible bytes. Every probe
            // covers a whole UTF-8 prefix from the segment start.
            int lo = segStart;
            int hi = j;
            while (lo + 1 < hi) {
                int mid = lo + (hi - lo) / 2;
                while (mid < hi &&
                       (static_cast<unsigned char>(text[mid]) & 0xC0) == 0x80)
                    ++mid;
                if (mid >= hi) break;
                const double w = measure(text + segStart, mid - segStart, style);
                if (x + w <= viewLeft) lo = mid;
                else hi = mid;
            }
            if (lo > segStart)
                x += measure(text + segStart, lo - segStart, style);
            cur = lo;
        }

        // Visible part of the run: measure the text between spaces plus each
        // space glyph once. Stop as soon as the row passes the right clip.
        while (cur < j && x < viewRight) {
            int space = cur;
            while (space < j && text[space] != ' ') ++space;
            if (space >= j) {
                x += measure(text + cur, j - cur, style);
                break;
            }
            if (space > cur)
                x += measure(text + cur, space - cur, style);
            const double sw = measure(" ", 1, style);
            if (x + sw > viewLeft && x < viewRight)
                onSpace(space, x, sw);
            x += sw;
            cur = space + 1;
        }
        i = j;
    }
}

}   // namespace space_symbol_layout
