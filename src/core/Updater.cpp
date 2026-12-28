// Updater.cpp - self-update support for Pecia (Windows x64).
// See Updater.h for the high-level flow. FLTK-free on purpose.
#include "Updater.h"
#include "UpdateUrl.h"

#include <windows.h>
#include <winhttp.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <wchar.h>   // _wtoi64 (Content-Length parsing)

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "shell32.lib")

namespace {

// V-43: hard cap for the update package download. Without a Content-Length a
// server could keep the idle timeout refreshed forever and fill the disk.
constexpr unsigned long long kMaxDownloadBytes = 1024ULL * 1024ULL * 1024ULL;

// A 300 s WinHTTP receive timeout ignores the cancel flag for minutes while
// WinHttpReadData blocks. Headers still allow 15 s for slow mirrors; the body
// receive is bounded to 2 s so cancellation closes the request promptly.
constexpr DWORD kUpdateHeaderTimeoutMs = 15000;
constexpr DWORD kUpdateReceiveTimeoutMs = 2000;

// UTF-8 -> wide (WinHTTP / file APIs expect wide strings). Same care as
// AiApiClient: a naive std::wstring(s.begin(), s.end()) mangles non-ASCII.
std::wstring utf8ToWide(const std::string &s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(),
                                (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(),
                        (int)s.size(), &w[0], n);
    return w;
}

// ---------------------------------------------------------------------------
// Minimal JSON string decoder (copied from AiApiClient, standalone here).
// `i` must point at the opening quote; on success `out` holds the decoded
// string and `i` is past the closing quote.
// ---------------------------------------------------------------------------
bool decodeJsonString(const std::string &body, size_t &i, std::string &out) {
    if (i >= body.size() || body[i] != '"') return false;
    ++i;
    out.clear();
    while (i < body.size()) {
        char c = body[i];
        if (c == '"') { ++i; return true; }
        if (c == '\\') {
            if (i + 1 >= body.size()) return false;
            char e = body[i + 1];
            i += 2;
            switch (e) {
                case 'n': out += '\n'; break;
                case 'r': out += '\r'; break;
                case 't': out += '\t'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case '/': out += '/';  break;
                case '"': out += '"';  break;
                case '\\': out += '\\'; break;
                case 'u': {
                    if (i + 4 > body.size()) return false;
                    unsigned cp = 0;
                    for (int k = 0; k < 4; ++k) {
                        char h = body[i + k];
                        cp <<= 4;
                        if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                        else return false;
                    }
                    i += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF) {
                        if (i + 6 > body.size() || body[i] != '\\' || body[i + 1] != 'u')
                            return false;
                        unsigned lo = 0;
                        for (int k = 0; k < 4; ++k) {
                            char h = body[i + 2 + k];
                            lo <<= 4;
                            if (h >= '0' && h <= '9') lo |= (unsigned)(h - '0');
                            else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                            else return false;
                        }
                        if (lo < 0xDC00 || lo > 0xDFFF) return false;
                        i += 6;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                        return false;
                    }
                    if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) {
                        out += (char)(0xC0 | (cp >> 6));
                        out += (char)(0x80 | (cp & 0x3F));
                    } else if (cp < 0x10000) {
                        out += (char)(0xE0 | (cp >> 12));
                        out += (char)(0x80 | ((cp >> 6) & 0x3F));
                        out += (char)(0x80 | (cp & 0x3F));
                    } else {
                        out += (char)(0xF0 | (cp >> 18));
                        out += (char)(0x80 | ((cp >> 12) & 0x3F));
                        out += (char)(0x80 | ((cp >> 6) & 0x3F));
                        out += (char)(0x80 | (cp & 0x3F));
                    }
                    break;
                }
                default: return false;
            }
        } else {
            out += c;
            ++i;
        }
    }
    return false;
}

// Find "key":"value" and decode value. The colon must follow the key
// immediately (whitespace aside), and occurrences that fail that test are
// skipped: a changelog that mentions "version" inside its own text would
// otherwise answer for the real key.
bool findJsonString(const std::string &body, const char *key, std::string &out) {
    std::string needle = std::string("\"") + key + "\"";
    size_t from = 0;
    while (true) {
        size_t pos = body.find(needle, from);
        if (pos == std::string::npos) return false;
        from = pos + needle.size();
        size_t colon = from;
        while (colon < body.size() && (body[colon] == ' ' || body[colon] == '\t' ||
                                       body[colon] == '\r' || body[colon] == '\n')) ++colon;
        if (colon >= body.size() || body[colon] != ':') continue;
        size_t q = body.find_first_not_of(" \t\r\n", colon + 1);
        if (q == std::string::npos || body[q] != '"') continue;
        if (decodeJsonString(body, q, out)) return true;
        return false;   // right key, broken value: do not hunt further
    }
}

// Parse "v1.2.3" / "1.2" into up to three ints. Range-checked parsing lives
// in UpdateUrl.h so it can be unit-tested without linking this whole TU; an
// arbitrarily long digit run can no longer overflow a signed int (UB).
void parseVersion(const std::string &v, int &maj, int &min, int &pat) {
    pecia_update::parseVersionSafe(v, maj, min, pat);
}

// The manifest's `version` is concatenated into a download/落盘 file name by
// the UI layer. Reject anything that could become a path component here: this
// is the first line of defence against a hostile update manifest. Allowed:
// [0-9A-Za-z._-], no ".." (covers '/' '\\' ':' and traversal).
static bool safeVersionTag(const std::string &v) {
    if (v.empty() || v == "." || v == ".." || v.find("..") != std::string::npos)
        return false;
    for (unsigned char c : v) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// Flat "key":"value" manifest reader. `version` and at least one package URL
// are mandatory: without a URL the check can be displayed but never acted on,
// which is worse than reporting the manifest as unusable.
bool parseManifest(const std::string &json, UpdateManifest &m) {
    if (!findJsonString(json, "version", m.version) || !safeVersionTag(m.version)) return false;
    findJsonString(json, "published", m.published);
    findJsonString(json, "notes", m.notes);
    findJsonString(json, "notes_en", m.notesEn);
    findJsonString(json, "url_gitee", m.urlGitee);
    findJsonString(json, "url_github", m.urlGithub);
    return !m.urlGitee.empty() || !m.urlGithub.empty();
}

// Whole file into a string (wide path, so Chinese install dirs work).
bool readWholeFile(const std::string &pathUtf8, std::string &out) {
    out.clear();
    std::wstring w = utf8ToWide(pathUtf8);
    if (w.empty()) return false;
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[16384];
    DWORD got = 0;
    bool eof = false;
    while (ReadFile(h, buf, sizeof(buf), &got, nullptr)) {
        if (got == 0) { eof = true; break; }
        out.append(buf, got);
    }
    // ReadFile returning FALSE with data pending is a real I/O error, not
    // EOF - a truncated local read must not masquerade as a complete file
    // (same stance as the download path below).
    bool ok = eof;
    CloseHandle(h);
    return ok;
}

// Seconds since the file was last written; -1 when it cannot be read.
long long fileAgeSeconds(const std::string &pathUtf8) {
    std::wstring w = utf8ToWide(pathUtf8);
    if (w.empty()) return -1;
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return -1;
    FILETIME ft;
    long long age = -1;
    if (GetFileTime(h, nullptr, nullptr, &ft)) {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        ULARGE_INTEGER a, b;
        a.HighPart = now.dwHighDateTime;    a.LowPart = now.dwLowDateTime;
        b.HighPart = ft.dwHighDateTime;     b.LowPart = ft.dwLowDateTime;
        if (a.QuadPart >= b.QuadPart)
            age = (long long)((a.QuadPart - b.QuadPart) / 10000000ULL);
    }
    CloseHandle(h);
    return age;
}

// Parse [http|https]://host[:port]/path. The shared parser resets the port for
// every URL, including redirect Location targets without an explicit port.
bool splitUrl(const std::string &url, std::string &host, std::string &path,
              bool &tls, INTERNET_PORT &port) {
    int parsedPort = static_cast<int>(port);
    if (!pecia_update::splitHttpUrl(url, host, path, tls, parsedPort))
        return false;
    port = static_cast<INTERNET_PORT>(parsedPort);
    return true;
}

// Follow up to `maxRedirects` HTTP 3xx redirects by re-issuing the request to
// the Location header. Gitee's release API / download CDN may redirect, and the
// desktop WinHTTP SDK on this machine does not expose WINHTTP_OPTION_ENABLE_
// REDIRECTS, so we handle it ourselves (also avoids silently following endless
// redirect loops). Returns false (err set) on a redirect we cannot follow.
// WinHttpQueryHeaders reports the buffer length INCLUDING the terminating
// NUL. Constructing std::wstring with that raw count leaves a trailing L'\0'
// inside the string; strip it before parsing the header value.
static std::wstring headerString(const wchar_t *buf, DWORD byteLen) {
    size_t n = byteLen / sizeof(wchar_t);
    while (n > 0 && buf[n - 1] == L'\0') --n;
    return std::wstring(buf, n);
}

bool followRedirect(const std::wstring &wloc, const std::string &currentUrl,
                    std::string &host, std::string &path,
                    bool &tls, INTERNET_PORT &port) {
    std::string loc;
    int n = WideCharToMultiByte(CP_UTF8, 0, wloc.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return false;
    loc.resize(n - 1);
    if (WideCharToMultiByte(CP_UTF8, 0, wloc.c_str(), -1, &loc[0], n,
                            nullptr, nullptr) != n)
        return false;
    if (loc.empty()) return false;

    const bool wasTls = tls;
    bool parsed = false;
    if (pecia_update::detail::startsWithAsciiCi(loc, "http://") ||
        pecia_update::detail::startsWithAsciiCi(loc, "https://"))
        parsed = splitUrl(loc, host, path, tls, port);
    else if (loc.rfind("//", 0) == 0) {
        const std::string scheme = wasTls ? "https:" : "http:";
        parsed = splitUrl(scheme + loc, host, path, tls, port);
    } else {
        const std::string resolved = pecia_update::resolveRedirect(currentUrl, loc);
        parsed = !resolved.empty() &&
                 splitUrl(resolved, host, path, tls, port);
    }
    // V-41: manual redirect following must not weaken WinHTTP's default
    // no-HTTPS->HTTP downgrade policy. The update trust root is TLS-only.
    if (!parsed || (wasTls && !tls)) return false;
    return true;
}

// Host part for rebuilding a URL: IPv6 literals need brackets in authority.
static std::string urlAuthorityHost(const std::string &host) {
    if (host.find(':') != std::string::npos && host[0] != '[')
        return "[" + host + "]";
    return host;
}

// Port omission for rebuilding a URL: only omit the default port for the
// CURRENT scheme. V-41: an explicit https://host:80 must keep ":80".
static int urlPortForRebuild(bool tls, INTERNET_PORT port) {
    const bool isDefault =
        (tls && port == INTERNET_DEFAULT_HTTPS_PORT) ||
        (!tls && port == INTERNET_DEFAULT_HTTP_PORT);
    return isDefault ? -1 : static_cast<int>(port);
}

// GET `url`, body into `out`. Synchronous, blocking. Manually follows
// redirects (no dependency on the missing WINHTTP_OPTION_ENABLE_REDIRECTS).
// A 4xx/5xx is reported as a failure with the status in `err` -- an error page
// is not a manifest, and saving one as "update.zip" would only be caught later
// by the hash check with a far less useful message.
bool httpGetBody(const std::string &url, int timeoutMs, std::string &out, std::string &err,
                 DWORD *outStatus = nullptr, size_t maxBytes = 1024 * 1024) {
    std::string cur = url;
    for (int hop = 0; hop <= 8; ++hop) {
        std::string host, path; bool tls; INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
        if (!splitUrl(cur, host, path, tls, port)) { err = "invalid url"; return false; }
        std::wstring whost = utf8ToWide(host), wpath = utf8ToWide(path);

        HINTERNET hS = WinHttpOpen(L"PeciaUpdater/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hS) { err = "WinHttpOpen failed"; return false; }
        HINTERNET hC = WinHttpConnect(hS, whost.c_str(), port, 0);
        if (!hC) { err = "WinHttpConnect failed"; WinHttpCloseHandle(hS); return false; }
        HINTERNET hR = WinHttpOpenRequest(hC, L"GET", wpath.c_str(), nullptr,
                                          WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                          tls ? WINHTTP_FLAG_SECURE : 0);
        if (!hR) { err = "WinHttpOpenRequest failed"; WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return false; }

        WinHttpSetTimeouts(hR, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

        if (!WinHttpSendRequest(hR, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0)) {
            err = "WinHttpSendRequest failed (timeout or network)";
            WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return false;
        }
        if (!WinHttpReceiveResponse(hR, nullptr)) {
            err = "WinHttpReceiveResponse failed";
            WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return false;
        }
        DWORD status = 0, sz = sizeof(status);
        if (WinHttpQueryHeaders(hR, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, nullptr)) {
            if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                wchar_t loc[4096]; DWORD lsz = sizeof(loc);
                if (WinHttpQueryHeaders(hR, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                        loc, &lsz, nullptr) &&
                    followRedirect(headerString(loc, lsz), cur,
                                   host, path, tls, port)) {
                    // Rebuild an absolute URL for the next hop.
                    std::string scheme = tls ? "https://" : "http://";
                    int p = urlPortForRebuild(tls, port);
                    cur = scheme + urlAuthorityHost(host) +
                          (p > 0 ? (":" + std::to_string(p)) : "") + path;
                    WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
                    continue;
                }
                err = "server redirected but the target was refused (missing Location or HTTPS downgrade)";
                WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return false;
            }
            if (status >= 400) {
                err = "HTTP " + std::to_string(status);
                if (outStatus) *outStatus = status;
                WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return false;
            }
            if (outStatus) *outStatus = status;
        }
        char buf[16384];
        out.clear();
        bool readOk = true;
        for (;;) {
            DWORD chunk = 0;
            // TRUE + 0 bytes = the server finished sending. FALSE = the
            // connection broke mid-body: a truncated manifest must not be
            // handed to the JSON parser as if it were complete.
            if (!WinHttpReadData(hR, buf, sizeof(buf), &chunk)) { readOk = false; break; }
            if (chunk == 0) break;
            if (out.size() + chunk > maxBytes) {
                err = "update manifest exceeds size limit";
                readOk = false;
                break;
            }
            out.append(buf, chunk);
        }
        WinHttpCloseHandle(hR); WinHttpCloseHandle(hC); WinHttpCloseHandle(hS);
        if (!readOk) {
            if (err.empty()) err = "download interrupted";
            return false;
        }
        return true;
    }
    err = "too many redirects";
    return false;
}

// GET `url`, stream body to a file opened with a wide (Chinese-safe) path.
// Manually follows redirects like httpGetBody.
bool httpDownload(const std::string &url, const std::wstring &savePathW,
                  int timeoutMs, std::string &err,
                  const DownloadProgress &progress,
                  const std::atomic<bool> *cancelFlag = nullptr) {
    std::string cur = url;
    for (int hop = 0; hop <= 8; ++hop) {
        std::string host, path; bool tls; INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
        if (!splitUrl(cur, host, path, tls, port)) { err = "invalid url"; return false; }
        std::wstring whost = utf8ToWide(host), wpath = utf8ToWide(path);

        HINTERNET hS = WinHttpOpen(L"PeciaUpdater/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hS) { err = "WinHttpOpen failed"; return false; }
        HINTERNET hC = WinHttpConnect(hS, whost.c_str(), port, 0);
        if (!hC) { err = "WinHttpConnect failed"; WinHttpCloseHandle(hS); return false; }
        HINTERNET hR = WinHttpOpenRequest(hC, L"GET", wpath.c_str(), nullptr,
                                          WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                          tls ? WINHTTP_FLAG_SECURE : 0);
        if (!hR) { err = "WinHttpOpenRequest failed"; WinHttpCloseHandle(hC); WinHttpCloseHandle(hS); return false; }

        auto closeAll = [&]() {
            if (hR) { WinHttpCloseHandle(hR); hR = nullptr; }
            if (hC) { WinHttpCloseHandle(hC); hC = nullptr; }
            if (hS) { WinHttpCloseHandle(hS); hS = nullptr; }
        };
        WinHttpSetTimeouts(hR, kUpdateHeaderTimeoutMs, kUpdateHeaderTimeoutMs,
                           kUpdateHeaderTimeoutMs, kUpdateHeaderTimeoutMs);
        if (cancelFlag && cancelFlag->load()) {
            err = "cancelled";
            closeAll();
            DeleteFileW(savePathW.c_str());
            return false;
        }

        if (!WinHttpSendRequest(hR, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0)) {
            err = "WinHttpSendRequest failed (timeout or network)";
            closeAll(); return false;
        }
        if (!WinHttpReceiveResponse(hR, nullptr)) {
            err = "WinHttpReceiveResponse failed";
            closeAll(); return false;
        }
        if (cancelFlag && cancelFlag->load()) {
            err = "cancelled";
            closeAll();
            DeleteFileW(savePathW.c_str());
            return false;
        }
        DWORD status = 0, sz = sizeof(status);
        if (WinHttpQueryHeaders(hR, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, nullptr)) {
            if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
                wchar_t loc[4096]; DWORD lsz = sizeof(loc);
                if (WinHttpQueryHeaders(hR, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                        loc, &lsz, nullptr) &&
                    followRedirect(headerString(loc, lsz), cur,
                                   host, path, tls, port)) {
                    std::string scheme = tls ? "https://" : "http://";
                    int p = urlPortForRebuild(tls, port);
                    cur = scheme + urlAuthorityHost(host) +
                          (p > 0 ? (":" + std::to_string(p)) : "") + path;
                    closeAll();
                    continue;
                }
                err = "server redirected but the target was refused (missing Location or HTTPS downgrade)";
                closeAll(); return false;
            }
            if (status >= 400) {
                // Never save an error page as the package.
                err = "HTTP " + std::to_string(status);
                closeAll(); return false;
            }
        }
        HANDLE hf = CreateFileW(savePathW.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf == INVALID_HANDLE_VALUE) {
            err = "cannot open save file (check write permission)";
            closeAll(); return false;
        }
        const DWORD recvTimeout = timeoutMs > 0 &&
            static_cast<DWORD>(timeoutMs) < kUpdateReceiveTimeoutMs
                ? static_cast<DWORD>(timeoutMs) : kUpdateReceiveTimeoutMs;
        WinHttpSetTimeouts(hR, kUpdateHeaderTimeoutMs, kUpdateHeaderTimeoutMs,
                           kUpdateHeaderTimeoutMs, recvTimeout);
        // Total size (0 = unknown): lets the UI show a real percentage
        // instead of a spinner. Redirect targets (CDN) usually send it.
        long long total = 0;
        {
            wchar_t clen[64]; DWORD clsz = sizeof(clen);
            if (WinHttpQueryHeaders(hR, WINHTTP_QUERY_CONTENT_LENGTH,
                                    WINHTTP_HEADER_NAME_BY_INDEX, clen, &clsz, nullptr)) {
                std::wstring ws = headerString(clen, clsz);
                total = _wtoi64(ws.c_str());
            }
        }
        char buf[16384];
        DWORD written = 0;
        long long received = 0;
        bool good = true;
        bool readOk = true;
        if (progress) progress(received, total);
        ULONGLONG lastProgressTick = GetTickCount64();
        for (;;) {
            if (cancelFlag && cancelFlag->load()) {
                good = false;
                err = "cancelled";
                closeAll();
                break;
            }
            if (static_cast<unsigned long long>(received) > kMaxDownloadBytes ||
                (total > 0 && static_cast<unsigned long long>(total) > kMaxDownloadBytes)) {
                good = false;
                err = "download exceeds size limit";
                break;
            }
            // timeoutMs is an inactivity timeout for the body phase, not an
            // absolute cap on a large but continuously advancing download.
            if (GetTickCount64() - lastProgressTick > static_cast<ULONGLONG>(timeoutMs)) {
                readOk = false;
                err = "download timed out (no data received)";
                break;
            }
            DWORD chunk = 0;
            // TRUE + 0 bytes = the body ended normally. FALSE = the link broke
            // or the bounded receive slice elapsed; either way a half-downloaded
            // zip must never reach the updater.
            if (!WinHttpReadData(hR, buf, sizeof(buf), &chunk)) {
                if (cancelFlag && cancelFlag->load()) {
                    good = false;
                    err = "cancelled";
                    closeAll();
                } else if (GetLastError() == ERROR_WINHTTP_TIMEOUT &&
                           GetTickCount64() - lastProgressTick <= static_cast<ULONGLONG>(timeoutMs)) {
                    err = "download timed out (no data received)";
                }
                readOk = false;
                break;
            }
            if (chunk == 0) break;
            if (!WriteFile(hf, buf, chunk, &written, nullptr) || written != chunk) {
                good = false;
                break;
            }
            received += chunk;
            lastProgressTick = GetTickCount64();
            if (progress) progress(received, total);
            if (static_cast<unsigned long long>(received) > kMaxDownloadBytes) {
                good = false;
                err = "download exceeds size limit";
                break;
            }
        }
        CloseHandle(hf);
        closeAll();
        if (!good) {
            if (err.empty()) err = "write failed";
            DeleteFileW(savePathW.c_str());
            return false;
        }
        if (!readOk) {
            if (err.empty()) err = "download interrupted";
            DeleteFileW(savePathW.c_str());
            return false;
        }
        // A clean EOF is not proof of a complete file: when the server sent a
        // Content-Length, the received size must match it. CDN chunked
        // responses have no length (total == 0) and rely on the EOF above.
        if (total > 0 && received != total) {
            err = "truncated download (" + std::to_string(received) + " of " +
                  std::to_string(total) + " bytes)";
            DeleteFileW(savePathW.c_str());
            return false;
        }
        return true;
    }
    err = "too many redirects";
    return false;
}

} // namespace

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

std::string getExeDirUtf8() {
    std::wstring exe(32768, L'\0');
    DWORD n = 0;
    for (;;) {
        n = GetModuleFileNameW(nullptr, exe.data(),
                               static_cast<DWORD>(exe.size()));
        if (n == 0) return std::string();
        if (n < exe.size()) break;  // NUL-terminated and not truncated.
        if (exe.size() >= 32768) return std::string();
        exe.resize(exe.size() * 2);
    }
    exe.resize(n);
    const size_t slash = exe.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return std::string();
    exe.resize(slash + 1);  // keep trailing separator
    const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, exe.data(),
        static_cast<int>(exe.size()), nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 0) return std::string();
    std::string result(static_cast<size_t>(utf8Len), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, exe.data(),
                            static_cast<int>(exe.size()), result.data(),
                            utf8Len, nullptr, nullptr) != utf8Len)
        return std::string();
    return result;
}

int compareVersions(const std::string &cur, const std::string &latest) {
    int cm[3], lm[3];
    parseVersion(cur, cm[0], cm[1], cm[2]);
    parseVersion(latest, lm[0], lm[1], lm[2]);
    for (int i = 0; i < 3; ++i) {
        if (lm[i] != cm[i]) return lm[i] > cm[i] ? 1 : -1;
    }
    return 0;
}

std::string updateCachePathUtf8() {
    return getExeDirUtf8() + "update.cache.json";
}

bool readCachedManifest(UpdateManifest &out, long long &ageSeconds) {
    ageSeconds = -1;
    std::string raw;
    if (!readWholeFile(updateCachePathUtf8(), raw)) return false;
    UpdateManifest m;
    if (!parseManifest(raw, m)) return false;
    ageSeconds = fileAgeSeconds(updateCachePathUtf8());
    out = m;
    return true;
}

// Writes the fetched JSON verbatim, so the cache keeps every byte the server
// sent (re-serialising it would drift from what the mirrors actually serve).
static void writeCacheManifest(const std::string &rawJson) {
    std::string path = updateCachePathUtf8();
    std::wstring w = utf8ToWide(path);
    if (w.empty()) return;
    FILE *f = _wfopen(w.c_str(), L"wb");
    if (!f) return;                 // read-only install dir: check still works
    fwrite(rawJson.data(), 1, rawJson.size(), f);
    fclose(f);
}

UpdateCheckResult checkUpdate(const std::string &currentVersion,
                              const std::string &urlGitee,
                              const std::string &urlGithub, int source) {
    UpdateCheckResult r;
    const std::string urls[2] = { urlGitee, urlGithub };
    const int order[2] = { source == 1 ? 1 : 0, source == 1 ? 0 : 1 };
    std::string lastErr = "没有可用的更新清单地址";

    for (int k = 0; k < 2; ++k) {
        const int idx = order[k];
        if (urls[idx].empty()) continue;          // an unset source is skipped, not tried
        std::string body, err;
        if (!httpGetBody(urls[idx], 10000, body, err)) { lastErr = err; continue; }
        UpdateManifest m;
        if (!parseManifest(body, m)) { lastErr = "更新清单无法解析"; continue; }
        writeCacheManifest(body);
        r.online     = true;
        r.sourceUsed = idx;
        r.manifest   = m;
        r.hasUpdate  = compareVersions(currentVersion, m.version) > 0;
        return r;
    }

    // Neither source answered. The cache may still say "a newer version was seen
    // last time", but it must never be reported as "up to date" -- after the user
    // upgrades, the cache in the install dir is the one the PREVIOUS build wrote.
    UpdateManifest cached;
    long long age = -1;
    if (readCachedManifest(cached, age)) {
        r.fromCache   = true;
        r.cacheAgeSec = age;
        r.manifest    = cached;
        r.hasUpdate   = compareVersions(currentVersion, cached.version) > 0;
        return r;
    }
    r.error = lastErr;
    return r;
}

bool downloadFile(const std::string &url, const std::string &savePathUtf8,
                  DownloadProgress progress, const std::atomic<bool> *cancelFlag,
                  std::string *error) {
    std::wstring wpath = utf8ToWide(savePathUtf8);
    std::string err;
    const bool ok = httpDownload(url, wpath, 300000, err, progress, cancelFlag);
    if (error) *error = err;
    return ok;
}

// Generates the updater batch script. Modeled on CurSeen's proven recipe,
// with three hardening fixes:
//   1) CRLF line endings - the previous generator emitted LF-only, which cmd
//      parses unreliably (project rule: .bat must be CRLF).
//   2) setlocal enabledelayedexpansion + !VAR! - survives paths containing
//      spaces, &, ( ) or Chinese characters.
//   3) Every step appends to pecia_update.log; the log is deleted only when
//      the update fully succeeds, so a failure leaves evidence instead of
//      silently doing nothing (the old version hid all output with SW_HIDE).
bool writeUpdateBat(const std::string &exeDirUtf8, const std::string &zipPathUtf8,
                    const std::string &batPathUtf8) {
    const std::string app = exeDirUtf8;   // ends with a trailing separator
    const std::string zip = zipPathUtf8;

    // A quoted robocopy destination must NOT end with a separator: inside
    // "...\" the trailing backslash escapes the closing quote, so cmd swallows
    // the rest of the line into the path (robocopy then dies with ERROR 123 /
    // exit 16 and copies nothing). CurSeen avoids this because Python's
    // dirname() has no trailing separator; getExeDirUtf8() does.
    std::string appNoSlash = app;
    while (!appNoSlash.empty() &&
           (appNoSlash.back() == '\\' || appNoSlash.back() == '/'))
        appNoSlash.pop_back();

    // cmd requires CRLF; keep every line terminated that way.
    auto L = [](const std::string &s) { return s + "\r\n"; };
    // Literal directory text is assigned while delayed expansion is OFF:
    // with it ON, cmd's parsing of '!' consumes a neighbouring '^', mangling
    // paths such as "a^b!c%d" or a lone trailing '^'. "%%" still yields one
    // literal percent during batch parsing.
    auto cmdLiteral = [](std::string value) {
        std::string out;
        out.reserve(value.size() + 8);
        for (char c : value) {
            if (c == '%') out += "%%";
            else out += c;
        }
        return out;
    };
    std::string b;
    b += L("@echo off");
    b += L("chcp 65001 >nul");
    b += L("setlocal disabledelayedexpansion");
    b += L("set \"APP=" + cmdLiteral(app) + "\"");
    b += L("set \"APPD=" + cmdLiteral(appNoSlash) + "\"");
    b += L("set \"ZIP=" + cmdLiteral(zip) + "\"");
    b += L("set \"EXT=" + cmdLiteral(app + "pecia_update_tmp") + "\"");
    b += L("set \"LOG=" + cmdLiteral(app + "pecia_update.log") + "\"");
    b += L("setlocal enabledelayedexpansion");
    b += L("set \"OLDMAN=!APPD!\\pecia_update_old_builtin.txt\"");
    // Pass paths through the environment, not PowerShell single-quoted script
    // text: apostrophes and other special characters then need no command-
    // line/script quoting at all.
    b += L("set \"PECIA_ZIP=!ZIP!\"");
    b += L("set \"PECIA_EXT=!EXT!\"");
    b += L("set \"PECIA_APPD=!APPD!\"");
    b += L("set \"PECIA_OLDMAN=!OLDMAN!\"");
    b += L("set \"FAIL=0\"");
    b += L(">>\"!LOG!\" echo =============================================");
    b += L(">>\"!LOG!\" echo Pecia Updater %DATE% %TIME%");
    b += L(">>\"!LOG!\" echo APP=!APP!");
    b += L(">>\"!LOG!\" echo ZIP=!ZIP!");

    // 4. close this installation's processes: Pecia + the Lua console + the AI
    //    chat window. Scope by ExecutablePath, NOT by image name: the old
    //    "taskkill /f /im Pecia.exe" killed every Pecia.exe on the machine
    //    (this program allows multi-instance use, and another copy lives in
    //    another directory), and its retry loop had no bound - a process that
    //    refused to die hung the updater forever.
    b += L("echo [1/6] Closing Pecia...");
    b += L(">>\"!LOG!\" echo [1/6] closing");
    // V-43: give the normal std::exit(0) time to finish clean shutdown before
    // the first Stop-Process sweep can force-kill a still-exiting process.
    b += L("timeout /t 2 /nobreak >nul");
    b += L("set \"TRIES=0\"");
    b += L(":waitkill");
    b += L("set /a TRIES+=1");
    b += L("if !TRIES! GTR 10 goto killfail");
    b += L("powershell -NoProfile -ExecutionPolicy Bypass -Command \"$ps=@(Get-CimInstance Win32_Process | Where-Object { @('Pecia.exe') -contains $_.Name -and $_.ExecutablePath -and ([IO.Path]::GetDirectoryName($_.ExecutablePath) -ieq $env:APPD) }); foreach($p in $ps){ Stop-Process -Id $p.ProcessId -Force -ErrorAction SilentlyContinue }; if($ps.Count -gt 0){ exit 1 } else { exit 0 }\"");
    b += L("if errorlevel 1 (timeout /t 1 /nobreak >nul & goto waitkill)");
    b += L("goto killed");
    b += L(":killfail");
    b += L(">>\"!LOG!\" echo could not close every process of this installation after 10 tries");
    b += L("set \"FAIL=1\"");
    b += L(":killed");
    b += L("timeout /t 3 /nobreak >nul");   // let the file lock settle
    b += L("if exist \"!APP!Pecia.exe\" (>>\"!LOG!\" echo exe-present) else (>>\"!LOG!\" echo exe-MISSING)");

    // 5a. extract (user's step 5)
    b += L("echo [2/6] Extracting...");
    b += L(">>\"!LOG!\" echo [2/6] extracting");
    b += L("if exist \"!EXT!\" rmdir /s /q \"!EXT!\" 2>nul");
    // V-40: a stale EXT directory (locked leftovers) can carry an old
    // Pecia.exe that would fool the payload check below. Fail now if it
    // could not be removed.
    b += L("if exist \"!EXT!\" (");
    b += L("  >>\"!LOG!\" echo could not remove stale extract directory");
    b += L("  set \"FAIL=1\"");
    b += L(")");
    b += L("if not \"!FAIL!\"==\"0\" goto update_failed");
    b += L("mkdir \"!EXT!\" 2>nul");
    b += L("powershell -NoProfile -Command \"$ErrorActionPreference='Stop'; try { Expand-Archive -LiteralPath $env:PECIA_ZIP -DestinationPath $env:PECIA_EXT -Force; exit 0 } catch { Write-Output ('expand-error: ' + $_.Exception.Message); exit 1 }\" >>\"!LOG!\" 2>&1");
    // V-40: capture the real exit code BEFORE any `if errorlevel` / echo
    // changes it; the old log always printed expand-error=0.
    b += L("set \"EXP_RC=!ERRORLEVEL!\"");
    b += L(">>\"!LOG!\" echo expand-error=!EXP_RC!");
    b += L("if not \"!EXP_RC!\"==\"0\" set \"FAIL=1\"");
    b += L("if not \"!FAIL!\"==\"0\" goto update_failed");

    // locate the payload (zip may wrap everything in one or two folders)
    b += L("echo [3/6] Locating payload...");
    b += L("set \"SRC=!EXT!\"");
    b += L("if not exist \"!SRC!\\Pecia.exe\" (");
    b += L("  for /d %%d in (\"!EXT!\\*\") do (");
    b += L("    if exist \"%%d\\Pecia.exe\" set \"SRC=%%d\"");
    b += L("  )");
    b += L(")");
    b += L("if not exist \"!SRC!\\Pecia.exe\" (");
    b += L("  for /d %%d in (\"!EXT!\\*\") do (");
    b += L("    for /d %%e in (\"%%d\\*\") do (");
    b += L("      if exist \"%%e\\Pecia.exe\" set \"SRC=%%e\"");
    b += L("    )");
    b += L("  )");
    b += L(")");
    b += L(">>\"!LOG!\" echo SRC=!SRC!");
    b += L("if not exist \"!SRC!\\Pecia.exe\" set \"FAIL=1\"");

    // Never overwrite a working installation after process shutdown,
    // extraction or payload discovery failed. Keep the package for retry
    // and do not auto-start a possibly half-updated copy.
    b += L("if not \"!FAIL!\"==\"0\" goto update_failed");

    // 5b. overwrite the install directory
    b += L("echo [4/6] Copying files...");
    b += L(">>\"!LOG!\" echo [4/6] robocopy");
    // V-42: keep the previous built-in script manifest outside SRC/EXT so
    // robocopy cannot overwrite or copy it; after a successful update the
    // diff (old - new) removes only files that were previously tracked as
    // shipped built-ins. Never /purge: user scripts in script/ are untouched.
    b += L("if exist \"!APPD!\\script\\.pecia_builtin_files.txt\" copy /y \"!APPD!\\script\\.pecia_builtin_files.txt\" \"!OLDMAN!\" >nul 2>&1");
    b += L("robocopy \"!SRC!\" \"!APPD!\" /e /njh /njs /ndl /nc /ns /np /is /it /r:5 /w:2 >>\"!LOG!\" 2>&1");
    b += L("set \"RC=!ERRORLEVEL!\"");
    b += L(">>\"!LOG!\" echo robocopy-exit=!RC!");
    b += L("if !RC! GEQ 8 set \"FAIL=1\"");
    // belt and braces: the EXE is the one file that may still be locked
    b += L("if exist \"!SRC!\\Pecia.exe\" (");
    b += L("  copy /y \"!SRC!\\Pecia.exe\" \"!APP!Pecia.exe\" >>\"!LOG!\" 2>&1");
    b += L("  if errorlevel 1 set \"FAIL=1\"");
    b += L(")");
    b += L("if not exist \"!APP!Pecia.exe\" set \"FAIL=1\"");
    b += L("if not \"!FAIL!\"==\"0\" goto update_failed");

    // 6. clean up ONLY on success. Deleting the zip unconditionally (what this
    // script used to do) throws away the one artefact a retry needs: a failed
    // robocopy left the user with neither a new version nor a package to retry
    // from, and the next attempt re-downloads 7 MB before failing the same way.
    b += L("echo [5/6] Cleaning up...");
    b += L("if \"!FAIL!\"==\"0\" (");
    // V-42: remove built-in scripts that were in the old manifest but are no
    // longer shipped. Paths are relative to script/; only files listed in the
    // old manifest are candidates (user-added scripts are never touched).
    b += L("  powershell -NoProfile -Command \"$old=$env:PECIA_OLDMAN; $sd=Join-Path $env:PECIA_APPD 'script'; $sdReal=(Resolve-Path -LiteralPath $sd).Path; $sdFull=$sdReal.TrimEnd('\\') + '\\'; $nf=Join-Path $sd '.pecia_builtin_files.txt'; if((Test-Path -LiteralPath $old) -and (Test-Path -LiteralPath $nf)){ $new=@{}; Get-Content -LiteralPath $nf | ForEach-Object { $r=$_.Trim(); if($r){ $new[$r.ToLowerInvariant()]=$true } }; Get-Content -LiteralPath $old | ForEach-Object { $r=$_.Trim(); if($r -and -not $new.ContainsKey($r.ToLowerInvariant())){ if($r.Contains('..') -or $r.Contains(':') -or [IO.Path]::IsPathRooted($r)){ Write-Output ('skip-unsafe-builtin: ' + $r); return }; $p=[IO.Path]::GetFullPath((Join-Path $sd ($r -replace '/','\\'))); if(-not $p.StartsWith($sdFull,[StringComparison]::OrdinalIgnoreCase)){ Write-Output ('skip-outside-script: ' + $r); return }; if(Test-Path -LiteralPath $p -PathType Leaf){ $real=(Resolve-Path -LiteralPath $p).Path; if(-not $real.StartsWith($sdFull,[StringComparison]::OrdinalIgnoreCase)){ Write-Output ('skip-outside-script: ' + $r); return }; Write-Output ('remove-stale-builtin: ' + $r); Remove-Item -LiteralPath $p -Force -ErrorAction SilentlyContinue } } }; exit 0 } else { exit 2 }\" >>\"!LOG!\" 2>&1");
    b += L("  >>\"!LOG!\" echo stale-script-cleanup-exit=!ERRORLEVEL!");
    // Historical standalone executables are no longer shipped (m025/m037);
    // remove leftovers from old installs.
    b += L("  if exist \"!APPD!\\PeciaLua.exe\" del /q \"!APPD!\\PeciaLua.exe\" 2>nul");
    b += L("  if exist \"!APPD!\\PeciaAIChat.exe\" del /q \"!APPD!\\PeciaAIChat.exe\" 2>nul");
    b += L("  if exist \"!OLDMAN!\" del /q \"!OLDMAN!\" 2>nul");
    b += L("  rmdir /s /q \"!EXT!\" 2>nul");
    b += L("  del /q \"!ZIP!\" 2>nul");
    b += L(") else (");
    b += L("  >>\"!LOG!\" echo kept for retry: !ZIP!");
    b += L("  echo Update failed - the package was kept for a retry.");
    b += L(")");

    // 7. restart (user's step 7)
    b += L("echo [6/6] Starting Pecia...");
    b += L(">>\"!LOG!\" echo [6/6] start");
    b += L("start \"\" \"!APP!Pecia.exe\"");
    b += L(">>\"!LOG!\" echo start-error=!ERRORLEVEL!");
    b += L(">>\"!LOG!\" echo FAIL=!FAIL!");

    // keep the log only when something went wrong
    b += L("if \"!FAIL!\"==\"0\" del /q \"!LOG!\" 2>nul");
    b += L("del \"%~f0\"");
    b += L("exit /b !FAIL!");
    b += L(":update_failed");
    b += L(">>\"!LOG!\" echo update aborted before restart; FAIL=!FAIL!");
    b += L("if exist \"!OLDMAN!\" del /q \"!OLDMAN!\" 2>nul");
    b += L("echo Update failed. Pecia was not restarted; see pecia_update.log.");
    b += L("del \"%~f0\"");
    b += L("exit /b 1");

    // UTF-8 with an explicit BOM so Chinese paths survive chcp 65001.
    std::string out = "\xEF\xBB\xBF" + b;
    std::wstring wbat = utf8ToWide(batPathUtf8);
    FILE *f = _wfopen(wbat.c_str(), L"wb");
    if (!f) return false;
    size_t wrote = fwrite(out.data(), 1, out.size(), f);
    int e = ferror(f);
    fclose(f);
    return (e == 0 && wrote == out.size());
}

bool launchUpdaterProcess(const std::string &batPathUtf8) {
    const std::wstring wbat = utf8ToWide(batPathUtf8);
    if (wbat.empty()) return false;

    // Pass the bat path through an environment variable: cmd expands %VAR%
    // once in the command line, and the expanded value is not re-expanded,
    // so an install directory whose literal name contains %TEMP% still works
    // (V-43). ShellExecuteW's implicit cmd /c expanded the path a second time.
    std::vector<wchar_t> env;
    {
        LPWCH src = GetEnvironmentStringsW();
        if (!src) return false;
        const std::wstring prefix = L"PECIA_UPDATER_BAT=";
        const std::wstring entry = prefix + wbat;
        for (const wchar_t *p = src; *p; ) {
            const size_t len = wcslen(p);
            if (wcsncmp(p, prefix.c_str(), prefix.size()) != 0)
                env.insert(env.end(), p, p + len + 1);
            p += len + 1;
        }
        FreeEnvironmentStringsW(src);
        env.insert(env.end(), entry.begin(), entry.end());
        env.push_back(L'\0');
        env.push_back(L'\0');
    }

    wchar_t comspec[32768];
    const DWORD comspecCap = static_cast<DWORD>(sizeof(comspec) / sizeof(comspec[0]));
    const DWORD n = GetEnvironmentVariableW(L"ComSpec", comspec, comspecCap);
    const std::wstring app = (n > 0 && n < comspecCap) ? comspec : L"cmd.exe";
    const std::wstring cmdline = L"\"" + app +
        L"\" /d /s /c \"\"%PECIA_UPDATER_BAT%\"\"";
    std::vector<wchar_t> mutableCmd(cmdline.begin(), cmdline.end());
    mutableCmd.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(
        app.find(L'\\') != std::wstring::npos ? app.c_str() : nullptr,
        mutableCmd.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT,
        env.data(), nullptr, &si, &pi);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

void launchUpdater(const std::string &batPathUtf8) {
    (void)launchUpdaterProcess(batPathUtf8);
}
