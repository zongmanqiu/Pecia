#pragma once

#include <cstdlib>
#include <string>
#include <vector>

namespace pecia_update {

// Parse up to three dotted numeric components ("v1.2.3", "1.2") into ints.
// Each accumulator is range-checked before multiply/add so an arbitrarily
// long digit run from a hostile manifest cannot overflow a signed int (UB);
// a component that would exceed the cap is clamped to it. Non-numeric or
// missing components stay 0, matching the historical behaviour.
inline void parseVersionSafe(const std::string &v, int &maj, int &min,
                             int &pat) {
    maj = min = pat = 0;
    std::string s = v;
    if (!s.empty() && (s[0] == 'v' || s[0] == 'V')) s = s.substr(1);
    int *dst[3] = {&maj, &min, &pat};
    constexpr int kCap = 0x7fffffff;
    size_t i = 0;
    int part = 0;
    while (i < s.size() && part < 3) {
        int val = 0;
        bool any = false;
        bool saturated = false;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            any = true;
            if (!saturated) {
                const int digit = s[i] - '0';
                if (val > (kCap - digit) / 10)
                    saturated = true;   // clamp, keep consuming digits
                else
                    val = val * 10 + digit;
            }
            ++i;
        }
        if (any) *dst[part] = saturated ? kCap : val;
        ++part;
        if (i < s.size() && s[i] == '.') ++i; else break;
    }
}

namespace detail {

inline bool startsWithAsciiCi(const std::string& text, const char* prefix)
{
    size_t i = 0;
    for (; prefix[i] != '\0'; ++i) {
        if (i >= text.size()) return false;
        char a = text[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (a != prefix[i]) return false;
    }
    return true;
}

} // namespace detail

// Parse the HTTP(S) URL shape accepted by the updater. Only http:// and
// https:// are accepted (ftp:// and scheme-less strings are rejected). `port`
// is always set: a URL without an explicit port selects the default for its
// own scheme, so redirects cannot accidentally retain the previous hop's port.
// Strict authority parsing (V-43, aligned with AiApiClient::parseAiEndpoint):
//   - bracketed IPv6 literal `[::1]:8443` -> host "::1", port 8443
//   - unbracketed multiple colons are rejected
//   - ports outside 1..65535 or non-numeric are rejected, not silently ignored
inline bool splitHttpUrl(const std::string& url, std::string& host,
                         std::string& path, bool& tls, int& port)
{
    std::string u = url;
    if (detail::startsWithAsciiCi(u, "https://")) {
        tls = true;
        u = u.substr(8);
    } else if (detail::startsWithAsciiCi(u, "http://")) {
        tls = false;
        u = u.substr(7);
    } else {
        return false;
    }
    const size_t authorityEnd = u.find_first_of("/?#");
    const std::string authority = u.substr(0, authorityEnd);
    if (authority.empty()) return false;

    const int defaultPort = tls ? 443 : 80;
    port = defaultPort;
    host.clear();
    std::string portText;
    bool explicitPort = false;
    if (authority[0] == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos || close <= 1) return false;
        host = authority.substr(1, close - 1);
        if (host.find('[') != std::string::npos ||
            host.find(']') != std::string::npos)
            return false;
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') return false;
            portText = authority.substr(close + 2);
            explicitPort = true;
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            // Multiple unbracketed colons indicate an invalid IPv6 literal.
            if (authority.find(':') != colon) return false;
            host = authority.substr(0, colon);
            portText = authority.substr(colon + 1);
            explicitPort = true;
        } else {
            host = authority;
        }
    }
    if (host.empty()) return false;
    if (host.find_first_of(" \t\r\n") != std::string::npos) return false;

    if (explicitPort) {
        if (portText.empty()) return false;
        unsigned long value = 0;
        for (char c : portText) {
            if (c < '0' || c > '9') return false;
            value = value * 10 + static_cast<unsigned>(c - '0');
            if (value > 65535) return false;
        }
        if (value == 0) return false;
        port = static_cast<int>(value);
    }

    if (authorityEnd == std::string::npos) {
        path = "/";
    } else if (u[authorityEnd] == '/') {
        path = u.substr(authorityEnd);
    } else {
        path = "/" + u.substr(authorityEnd);  // query without a slash
    }
    const size_t fragment = path.find('#');
    if (fragment != std::string::npos) path.erase(fragment);
    return true;
}

inline std::string normalizePath(const std::string& path)
{
    const size_t query = path.find_first_of("?#");
    const std::string tail = query == std::string::npos ? std::string()
                                                         : path.substr(query);
    const std::string p = query == std::string::npos ? path : path.substr(0, query);
    const bool absolute = !p.empty() && p.front() == '/';
    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= p.size()) {
        const size_t slash = p.find('/', start);
        const std::string part = p.substr(start, slash == std::string::npos
                                      ? std::string::npos
                                      : slash - start);
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();  // clamp above root
        } else if (!part.empty() && part != ".") {
            parts.push_back(part);
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
    }
    std::string out = absolute ? "/" : "";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out += '/';
        out += parts[i];
    }
    if (out.empty()) out = "/";
    if (!p.empty() && p.back() == '/' && out.back() != '/') out += '/';
    return out + tail;
}

// Resolve an HTTP Location reference against the current request URL using
// the common RFC 3986 forms: absolute, scheme-relative, root-relative and
// document-relative. This is deliberately small; update Location headers do
// not use userinfo or fragments to select a different request authority.
inline std::string resolveRedirect(const std::string& base,
                                   const std::string& location)
{
    if (detail::startsWithAsciiCi(location, "http://") ||
        detail::startsWithAsciiCi(location, "https://"))
        return location;

    const size_t scheme = base.find("://");
    if (scheme == std::string::npos) return {};
    const size_t authority = scheme + 3;
    const size_t authorityEnd = base.find_first_of("/?#", authority);
    const size_t pathStart = authorityEnd == std::string::npos ||
                                     base[authorityEnd] != '/'
                                 ? base.size()
                                 : authorityEnd;
    const std::string origin = base.substr(
        0, authorityEnd == std::string::npos ? base.size() : authorityEnd);
    std::string basePath = pathStart < base.size()
        ? base.substr(pathStart) : std::string("/");
    const size_t baseQuery = basePath.find_first_of("?#");
    if (baseQuery != std::string::npos) basePath.erase(baseQuery);

    if (location.rfind("//", 0) == 0)
        return base.substr(0, scheme + 1) + location;
    if (location.empty())
        return base;
    if (location[0] == '?')
        return origin + basePath + location;
    if (location[0] == '#')
        return origin + basePath + location;
    if (location[0] == '/')
        return origin + normalizePath(location);

    const size_t slash = basePath.find_last_of('/');
    const std::string directory = slash == std::string::npos
        ? std::string("/") : basePath.substr(0, slash + 1);
    return origin + normalizePath(directory + location);
}

} // namespace pecia_update
