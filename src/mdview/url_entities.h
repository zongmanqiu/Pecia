#pragma once

#include <cctype>
#include <string>

namespace pecia_url {

inline int hexDigit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// HTML entity decoding for URL attributes. It covers the ASCII characters
// relevant to scheme/path handling and the HTML5 omitted-semicolon rules
// already used by the browser sanitizer. Non-ASCII/out-of-range references
// become an opaque non-NUL marker; this is not a general HTML5 entity table.
inline std::string decodeEntities(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    auto named = [](const std::string& e) -> int {
        if (e == "amp") return '&';
        if (e == "lt") return '<';
        if (e == "gt") return '>';
        if (e == "quot") return '"';
        if (e == "apos") return '\'';
        if (e == "colon") return ':';
        if (e == "sol") return '/';
        if (e == "Tab") return '\t';
        if (e == "NewLine") return '\n';
        return -1;
    };
    for (size_t i = 0; i < s.size();) {
        if (s[i] != '&' || i + 1 >= s.size()) { out += s[i++]; continue; }

        if (s[i + 1] == '#') {
            const bool isHex = i + 2 < s.size() && (s[i + 2] == 'x' || s[i + 2] == 'X');
            const size_t st = i + (isHex ? 3 : 2);
            size_t p = st;
            unsigned long v = 0;
            bool any = false, overflow = false;
            while (p < s.size()) {
                const int d = isHex ? hexDigit(s[p])
                                    : (s[p] >= '0' && s[p] <= '9' ? s[p] - '0' : -1);
                if (d < 0) break;
                any = true;
                if (!overflow) {
                    if (v > 0x10FFFFUL) overflow = true;
                    else {
                        v = v * (isHex ? 16UL : 10UL) + (unsigned)d;
                        if (v > 0x10FFFFUL) overflow = true;
                    }
                }
                ++p;
            }
            const bool hasSemi = p < s.size() && s[p] == ';';
            const unsigned char next = p < s.size() ? (unsigned char)s[p] : 0;
            const bool allowedNoSemi = hasSemi ||
                !(std::isalnum(next) || next == '=');
            if (any && allowedNoSemi) {
                int cp = 1;
                if (!overflow && v <= 0x7f) cp = (v == 0 ? 1 : (int)v);
                out += (char)cp;
                i = p + (hasSemi ? 1 : 0);
                continue;
            }
        }

        size_t semi = s.find(';', i + 1);
        if (semi != std::string::npos && semi - i <= 12) {
            const int cp = named(s.substr(i + 1, semi - i - 1));
            if (cp >= 0) { out += (char)cp; i = semi + 1; continue; }
        }
        out += s[i++];
    }
    return out;
}

} // namespace pecia_url

// ---------------------------------------------------------------------------
// URL component split shared by the remote-image chain (V-08 / 旧 #22 / 旧 #23:
// container.cpp extension dispatch, image_export.cpp WinHTTP request target
// and redirect resolution). One splitter keeps the three in agreement about
// where the path ends, the query begins and the fragment is cut.
// ---------------------------------------------------------------------------
namespace pecia_url {

struct UrlParts {
    std::string scheme;      // lower-cased, without ':'; empty when absent
    std::string authority;   // host[:port] (may include userinfo); no "//"
    std::string path;        // path only, never includes ?query or #fragment
    std::string query;       // includes the leading '?', or empty
    std::string fragment;    // includes the leading '#', or empty
    bool hasScheme = false;
    bool hasAuthority = false;
    bool hasQuery = false;
    bool hasFragment = false;
};

// RFC 3986 section 3 split. A fragment is never part of a request target and
// a '/' inside ?query must never be mistaken for a directory separator, so
// callers must use `path` (or pathAndQueryNoFragment) instead of the raw URL.
inline UrlParts splitUrl(const std::string& url)
{
    UrlParts p;
    size_t pos = 0;
    const size_t colon = url.find(':');
    if (colon != std::string::npos && colon > 0 &&
        std::isalpha(static_cast<unsigned char>(url[0]))) {
        bool schemeOk = true;
        for (size_t i = 1; i < colon; ++i) {
            const unsigned char c = static_cast<unsigned char>(url[i]);
            if (!(std::isalnum(c) || c == '+' || c == '-' || c == '.')) {
                schemeOk = false;
                break;
            }
        }
        if (schemeOk) {
            p.hasScheme = true;
            p.scheme.reserve(colon);
            for (size_t i = 0; i < colon; ++i)
                p.scheme += static_cast<char>(
                    std::tolower(static_cast<unsigned char>(url[i])));
            pos = colon + 1;
        }
    }
    if (url.compare(pos, 2, "//") == 0) {
        p.hasAuthority = true;
        const size_t authStart = pos + 2;
        const size_t authEnd = url.find_first_of("/?#", authStart);
        const size_t authStop =
            authEnd == std::string::npos ? url.size() : authEnd;
        p.authority = url.substr(authStart, authStop - authStart);
        pos = authStop;
    }
    const size_t pathEnd = url.find_first_of("?#", pos);
    const size_t pathStop = pathEnd == std::string::npos ? url.size() : pathEnd;
    p.path = url.substr(pos, pathStop - pos);
    pos = pathStop;
    if (pos < url.size() && url[pos] == '?') {
        const size_t hash = url.find('#', pos);
        const size_t queryEnd = hash == std::string::npos ? url.size() : hash;
        p.hasQuery = true;
        p.query = url.substr(pos, queryEnd - pos);
        pos = queryEnd;
    }
    if (pos < url.size() && url[pos] == '#') {
        p.hasFragment = true;
        p.fragment = url.substr(pos);
    }
    return p;
}

// HTTP request-target form: path + ?query, fragment removed, "/" when the
// path is empty. This is what WinHttpOpenRequest must receive.
inline std::string pathAndQueryNoFragment(const UrlParts& parts)
{
    std::string out = parts.path.empty() ? std::string("/") : parts.path;
    out += parts.query;
    return out;
}

inline std::string pathAndQueryNoFragment(const std::string& url)
{
    return pathAndQueryNoFragment(splitUrl(url));
}

} // namespace pecia_url
