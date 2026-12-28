// image_export.cpp - make the "Open in browser" export self-contained.
//
// Deliberately free of md4c / litehtml / FFI dependencies: it only rewrites
// <img src> attributes in an HTML string, so the regression test can link
// this single file (linking preprocess.cpp would drag in both Rust staticlibs,
// whose LTO'd duplicate std symbols make any extra test target noisy).
#include "image_export.h"

#include "core/PathUtils.h"
#include "url_entities.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <filesystem>
namespace fs = std::filesystem;
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// winhttp.h must follow windows.h: it relies on types declared there.
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

namespace {

std::wstring widen(const std::string& utf8)
{
    if (utf8.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), -1, &w[0], n);
    while (!w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}

// RemoteFetchFn has no cancellation parameter, so localize_remote_images()
// publishes the caller's flag to the synchronous fetch running on this thread.
static thread_local const std::atomic<bool>* tlsFetchCancel = nullptr;

struct FetchCancelGuard
{
    explicit FetchCancelGuard(const std::atomic<bool>* flag) : prev(tlsFetchCancel)
    {
        tlsFetchCancel = flag;
    }
    ~FetchCancelGuard() { tlsFetchCancel = prev; }
    const std::atomic<bool>* prev;
};

// Bounded receive slice: WinHttpReadData otherwise blocks until the whole
// 20 s receive timeout even after the caller has cancelled.
constexpr DWORD kFetchReceiveSliceMs = 1000;
constexpr DWORD kFetchIdleTimeoutMs = 20000;

bool parseContentLength(const std::wstring& s, long long& out)
{
    if (s.empty()) return false;
    long long v = 0;
    for (wchar_t c : s) {
        if (c < L'0' || c > L'9') return false;
        const int d = c - L'0';
        if (v > (static_cast<long long>(kMaxRemoteImageBytes) - d) / 10)
            v = static_cast<long long>(kMaxRemoteImageBytes) + 1;
        else
            v = v * 10 + d;
    }
    out = v;
    return true;
}

// FNV-1a over the raw URL. 只在"URL 推不出可用文件名"时用于兜底命名，
// 不再参与缓存文件名（历史上缓存名 pecia_img_<hash>.img 必须与容器逐字节
// 一致，如今容器与导出共用 remote_image_file_name()，不再需要这份约定）。
unsigned img_url_hash(const std::string& s)
{
    unsigned h = 2166136261u;
    for (unsigned char c : s) h = (h ^ c) * 16777619u;
    return h;
}

// md4c escapes "&" as "&amp;" and hand-authored HTML may use numeric entities.
// Decode with the same rules as the browser sanitizer before classifying URL
// schemes or deriving a local file name.
std::string decode_attr_entities(const std::string& s)
{
    return pecia_url::decodeEntities(s);
}

// Decode only percent-octets in one URL path segment. Entity decoding has
// already happened at the attribute layer. Invalid escapes are kept literal;
// decoded separators and other path-significant bytes are later sanitized.
std::string decode_url_path_octets(const std::string& path)
{
    std::string out;
    out.reserve(path.size());
    for (size_t i = 0; i < path.size();) {
        if (path[i] == '%' && i + 2 < path.size()) {
            const int hi = pecia_url::hexDigit(path[i + 1]);
            const int lo = pecia_url::hexDigit(path[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 3;
                continue;
            }
        }
        out += path[i++];
    }
    return out;
}

// Extension whitelist. The cache file is a bare ".img", but browsers pick the
// decoder by extension - an SVG without ".svg" simply does not render.
std::string url_image_ext(const std::string& url)
{
    size_t end = url.find_first_of("?#");
    std::string path = url.substr(0, end == std::string::npos ? url.size() : end);
    path = decode_url_path_octets(path);
    size_t slash = path.find_last_of("/\\");
    size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) return {};
    if (slash != std::string::npos && dot < slash) return {};
    std::string ext = path.substr(dot);
    for (auto& c : ext) c = (char)tolower((unsigned char)c);
    static const char* kExts[] = { ".png",  ".jpg", ".jpeg", ".gif", ".svg",
                                   ".webp", ".bmp", ".ico",  ".avif" };
    for (const char* e : kExts)
        if (ext == e) return ext;
    return {};
}

// Non-empty regular file? A failed download can leave a truncated cache
// behind, and copying that into the export would bake a broken image in.
bool file_has_bytes(const std::string& path)
{
    HANDLE h = CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size;
    GetFileSizeEx(h, &size);
    CloseHandle(h);
    return size.QuadPart > 0;
}

uint64_t remote_url_hash64(const std::string& s)
{
    uint64_t h = 1469598103934665603ULL;   // FNV-1a 64
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

bool file_is_fresh(const std::string& path, int ttl_seconds)
{
    if (ttl_seconds <= 0) return true;
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(widen(path).c_str(), GetFileExInfoStandard, &fad))
        return false;
    ULARGE_INTEGER written, now;
    written.LowPart  = fad.ftLastWriteTime.dwLowDateTime;
    written.HighPart = fad.ftLastWriteTime.dwHighDateTime;
    FILETIME nowFt;
    GetSystemTimeAsFileTime(&nowFt);
    now.LowPart  = nowFt.dwLowDateTime;
    now.HighPart = nowFt.dwHighDateTime;
    if (now.QuadPart < written.QuadPart) return true;   // clock skew: keep it
    const ULONGLONG age = now.QuadPart - written.QuadPart;
    return age <= (ULONGLONG)ttl_seconds * 10000000ULL;
}

// Touch the directory itself (not the cached files: file mtime is the fetch
// time used by the TTL). This keeps cleanupOldTempDirs() from deleting a
// cache that is still being used, without adding a second cleanup mechanism.
void touch_cache_dir_mtime(const std::string& dir)
{
    if (dir.empty()) return;
    HANDLE h = CreateFileW(widen(dir).c_str(), FILE_WRITE_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    FILETIME now;
    GetSystemTimeAsFileTime(&now);
    SetFileTime(h, nullptr, nullptr, &now);
    CloseHandle(h);
}

// Materialize cache -> dest. Hardlink avoids a second copy of the bytes on
// NTFS; copy is the safe fallback for other volumes/filesystems.
bool link_or_copy_file(const std::string& src, const std::string& dest)
{
    if (file_has_bytes(dest)) return true;
    if (CreateHardLinkW(widen(dest).c_str(), widen(src).c_str(), nullptr))
        return true;
    if (CopyFileW(widen(src).c_str(), widen(dest).c_str(), FALSE))
        return true;
    return file_has_bytes(dest);   // another writer won the race
}

// One GET attempt over WinHTTP. Returns true only when the response carried a
// 2xx status AND at least one byte reached the file.
//
// Why WinHTTP instead of URLDownloadToFileW: urlmon's downloader proved
// unreliable here - the exact same three URLs failed with E_ABORT / silent
// 0-byte files on one run and succeeded on the next, and a single miss left
// the exported page pointing at a remote URL forever. WinHTTP also lets us
// reject non-2xx bodies (a 404 HTML error page would otherwise be saved as
// "<image>.png" and render as a broken image forever).
// Resolve a Location header against the current absolute URL. Returns false
// only when the result is not something we can re-request.
//
// 旧 #23: 必须先把 base 拆成 scheme/authority/path/?query/#fragment，只在
// path 段上做相对解析。直接在整条 base 上 find_last_of('/') 会让 query 里
// 的 '/'（如 ?Signature=a/b 或 URL 编码参数）被当成目录分隔符，拼出
// "https://host/dir/pic.png?Expires=1&Signature=/bnext.png" 这种四不像 URL。
// RFC 3986 section 5.2.4 remove_dot_segments. Applied to the merged path so
// Location "../ok.png" from /r1?q=2 resolves to /ok.png instead of /../ok.png.
std::string remove_dot_segments(const std::string& path)
{
    std::string in = path;
    std::string out;
    while (!in.empty()) {
        if (in.rfind("../", 0) == 0) in.erase(0, 3);
        else if (in.rfind("./", 0) == 0) in.erase(0, 2);
        else if (in.rfind("/./", 0) == 0) in.replace(0, 3, "/");
        else if (in == "/.") in = "/";
        else if (in.rfind("/../", 0) == 0 || in == "/..") {
            if (in == "/..") in = "/";
            else in.replace(0, 4, "/");
            const size_t slash = out.find_last_of('/');
            if (slash == std::string::npos) out.clear();
            else out.resize(slash);
        }
        else if (in == "." || in == "..") in.clear();
        else {
            const size_t next = in.find('/', in[0] == '/' ? 1 : 0);
            if (next == std::string::npos) { out += in; in.clear(); }
            else { out.append(in, 0, next); in.erase(0, next); }
        }
    }
    return out;
}

bool resolve_redirect(const std::string& base, const std::string& location,
                      std::string& out)
{
    if (location.empty()) return false;
    const pecia_url::UrlParts b = pecia_url::splitUrl(base);
    if (!b.hasScheme || !b.hasAuthority) return false;
    if (b.scheme != "http" && b.scheme != "https") return false;
    const pecia_url::UrlParts r = pecia_url::splitUrl(location);

    // A fragment is a client-side anchor, never part of a request target or
    // the base for the next relative hop.
    const size_t hash = location.find('#');
    const std::string locNoFrag = location.substr(0, hash);

    // Absolute URL: keep it verbatim (minus fragment), only for fetchable schemes.
    if (r.hasScheme) {
        if (r.scheme != "http" && r.scheme != "https") return false;
        out = locNoFrag;
        return true;
    }
    // Protocol-relative: "//host/path" -> inherit the base's scheme.
    if (r.hasAuthority) {
        out = b.scheme + ":" + locNoFrag;
        return true;
    }

    std::string path;
    std::string query;
    if (r.path.empty()) {
        // "?q" or "#f": keep the base path; a bare "?q" replaces the query
        // while a fragment-only reference keeps the base query.
        path = b.path.empty() ? std::string("/") : b.path;
        if (r.hasQuery) query = r.query;
        else if (r.hasFragment) query = b.query;
    } else if (r.path[0] == '/') {
        // Absolute path: swap the path.
        path = r.path;
        query = r.query;
    } else {
        // Relative: replace the last path segment of the base path. The base
        // query/fragment were already split off and never take part.
        const size_t slash = b.path.find_last_of('/');
        const std::string baseDir =
            slash == std::string::npos ? std::string("/")
                                       : b.path.substr(0, slash + 1);
        path = baseDir + r.path;
        query = r.query;
    }
    path = remove_dot_segments(path);
    if (path.empty() || path[0] != '/') path = "/" + path;
    out = b.scheme + "://" + b.authority + path + query;
    return true;
}

// One GET attempt over WinHTTP, following redirects by hand: WinHTTP follows
// 3xx automatically unless WINHTTP_DISABLE_REDIRECTS is set explicitly (done
// below via WINHTTP_OPTION_DISABLE_FEATURE). That matters a lot here - gitee's
// raw endpoint answers 302 to a ~13-minute signed URL on
// raw.giteeusercontent.com, and the signed body is the actual image.
// Returns true only when a 2xx response with at least one byte was written.
//
// Why WinHTTP rather than URLDownloadToFileW: urlmon's downloader proved
// unreliable on this machine - the exact same URLs failed with E_ABORT or
// silently wrote 0 bytes on one run and succeeded on the next, and a single
// miss left the exported page pointing at a remote URL forever. WinHTTP also
// lets us reject non-2xx bodies (a 404 HTML error page would otherwise be
// saved as "<image>.png" and render as a broken image forever).
bool http_get_once(const std::string& url, const std::string& dest)
{
    std::string cur = url.substr(0, url.find('#'));
    for (int hop = 0; hop <= 8; ++hop) {
        URL_COMPONENTS uc;
        ZeroMemory(&uc, sizeof(uc));
        uc.dwStructSize = sizeof(uc);
        std::wstring host(256, L'\0');
        std::wstring path(2048, L'\0');
        uc.lpszHostName = &host[0];  uc.dwHostNameLength = 255;
        uc.lpszUrlPath  = &path[0];  uc.dwUrlPathLength  = 2047;
        if (!WinHttpCrackUrl(widen(cur).c_str(), 0, 0, &uc)) return false;
        // V-08: ftp:// also cracks "successfully", but WinHTTP would then
        // send a plain HTTP request with an empty path. Only HTTP(S) is valid.
        if (uc.nScheme != INTERNET_SCHEME_HTTP &&
            uc.nScheme != INTERNET_SCHEME_HTTPS)
            return false;
        host.resize(wcslen(host.c_str()));
        // V-08: WinHttpCrackUrl puts "?query" into lpszExtraInfo (which was
        // NULL here), so the old request dropped ?Expires=...&Signature=...
        // and signed image hosts answered 403. Build the request target from
        // the raw URL via the shared splitter: path + query kept, fragment
        // removed (a "#frag" must never reach the server).
        const std::wstring target = widen(pecia_url::pathAndQueryNoFragment(cur));
        if (target.empty()) return false;

        // AUTOMATIC_PROXY honours both the system proxy and WinINET's import,
        // the same way core/Updater.cpp and core/AiApiClient.cpp already do it.
        HINTERNET hs = WinHttpOpen(L"Pecia/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                   WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hs) return false;
        HINTERNET hc = WinHttpConnect(hs, host.c_str(), uc.nPort, 0);
        HINTERNET hq = hc ? WinHttpOpenRequest(hc, L"GET", target.c_str(), nullptr,
                                               WINHTTP_NO_REFERER,
                                               WINHTTP_DEFAULT_ACCEPT_TYPES,
                                               // 安全标志取决于 scheme，不是端口：
                                               // https://host:8443 同样要 TLS。
                                               uc.nScheme == INTERNET_SCHEME_HTTPS
                                                   ? WINHTTP_FLAG_SECURE : 0)
                          : nullptr;
        // WinHTTP auto-follows 3xx by default; disable it on the request handle
        // (same as AiApiClient.cpp) so every hop goes through resolve_redirect()
        // (scheme allowlist, path-only relative resolution, bounded hop count,
        // no fragment on the wire). Fail closed if the option cannot be set.
        DWORD disabledFeatures = WINHTTP_DISABLE_REDIRECTS;
        if (!hq || !WinHttpSetOption(hq, WINHTTP_OPTION_DISABLE_FEATURE,
                                     &disabledFeatures, sizeof(disabledFeatures))) {
            if (hq) WinHttpCloseHandle(hq);
            if (hc) WinHttpCloseHandle(hc);
            WinHttpCloseHandle(hs);
            return false;
        }
        // Short receive slice lets the read loop notice cancellation within
        // about a second; idle time is still capped by kFetchIdleTimeoutMs.
        WinHttpSetTimeouts(hq, 15000, 15000, 15000, kFetchReceiveSliceMs);
        DWORD status = 0;
        bool gotResponse = hq &&
            WinHttpSendRequest(hq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                               WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hq, nullptr);
        if (gotResponse) {
            DWORD statusLen = sizeof(status);
            gotResponse = WinHttpQueryHeaders(hq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                              WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen, nullptr) != 0;
        }

        bool ok = false;
        bool redirected = false;
        if (gotResponse && status >= 300 && status < 400) {
            // Redirect: read Location, resolve it, retry on the next hop.
            wchar_t loc[4096];
            DWORD locLen = sizeof(loc) / sizeof(wchar_t);
            if (WinHttpQueryHeaders(hq, WINHTTP_QUERY_LOCATION, WINHTTP_HEADER_NAME_BY_INDEX,
                                    loc, &locLen, nullptr)) {
                int n = WideCharToMultiByte(CP_UTF8, 0, loc, -1, nullptr, 0, nullptr, nullptr);
                if (n > 0) {
                    std::string location((size_t)n - 1, '\0');
                    WideCharToMultiByte(CP_UTF8, 0, loc, -1, &location[0], n, nullptr, nullptr);
                    // Do NOT `continue` here: the three WinHTTP handles are
                    // only closed at the bottom of this scope, and a bare
                    // continue leaked hs/hc/hq on every redirect hop
                    // (gitee raw answers 302 as a matter of routine).
                    redirected = resolve_redirect(cur, location, cur);
                }
            }
        } else if (gotResponse && status >= 200 && status < 300) {
            // Content-Length is promised by RELEASE_CHECKLIST: a short body
            // must never be committed as a complete image.
            bool hasLength = false;
            bool badLength = false;
            long long declared = 0;
            wchar_t clen[64];
            DWORD clsz = sizeof(clen);
            if (WinHttpQueryHeaders(hq, WINHTTP_QUERY_CONTENT_LENGTH,
                                    WINHTTP_HEADER_NAME_BY_INDEX, clen, &clsz,
                                    WINHTTP_NO_HEADER_INDEX)) {
                size_t n = clsz / sizeof(wchar_t);
                while (n > 0 && clen[n - 1] == L'\0') --n;
                if (parseContentLength(std::wstring(clen, n), declared))
                    hasLength = true;
                else
                    badLength = true;
            } else if (GetLastError() != ERROR_WINHTTP_HEADER_NOT_FOUND) {
                badLength = true;
            }
            const bool announcedTooLarge =
                hasLength && declared > static_cast<long long>(kMaxRemoteImageBytes);
            HANDLE f = (badLength || announcedTooLarge) ? INVALID_HANDLE_VALUE
                : CreateFileW(widen(dest).c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (f != INVALID_HANDLE_VALUE) {
                BYTE buf[16384];
                DWORD got = 0;
                unsigned long long total = 0;
                bool readOk = true;
                bool cancelled = false;
                ULONGLONG lastDataTick = GetTickCount64();
                for (;;) {
                    if (tlsFetchCancel && tlsFetchCancel->load()) {
                        cancelled = true;
                        readOk = false;
                        break;
                    }
                    if (GetTickCount64() - lastDataTick > kFetchIdleTimeoutMs) {
                        readOk = false;
                        break;
                    }
                    if (!WinHttpReadData(hq, buf, sizeof(buf), &got)) {
                        if (tlsFetchCancel && tlsFetchCancel->load()) cancelled = true;
                        readOk = false;   // transport error/truncation
                        break;
                    }
                    if (got == 0) break;  // clean EOF
                    if (total + got > kMaxRemoteImageBytes) {
                        readOk = false;   // oversized: no partial image is kept
                        break;
                    }
                    DWORD written = 0;
                    // 短写也是失败：按实际写入量累加并核对，不能拿请求量当成功。
                    if (!WriteFile(f, buf, got, &written, nullptr) || written != got) {
                        readOk = false;
                        break;
                    }
                    total += written;
                    lastDataTick = GetTickCount64();
                }
                if (cancelled) {
                    WinHttpCloseHandle(hq);
                    hq = nullptr;   // drop the blocked request immediately
                }
                if (!FlushFileBuffers(f)) readOk = false;
                if (!CloseHandle(f)) readOk = false;
                const bool complete = !hasLength ||
                    total == static_cast<unsigned long long>(declared);
                ok = readOk && total > 0 && complete;
                if (!ok) DeleteFileW(widen(dest).c_str());
            }
        }
        if (hq) WinHttpCloseHandle(hq);
        if (hc) WinHttpCloseHandle(hc);
        WinHttpCloseHandle(hs);
        if (ok) return true;
        if (redirected) continue;  // hop consumed, handles already closed
        return false;
    }
    return false;   // too many redirects
}

// A file name is only useful if a human can recognise it. The old scheme
// ("pecia_img_867b86cb.png") is collision-proof but tells the user nothing, and
// a folder full of them is unreadable. Prefer the URL's own basename, and fall
// back to the hash only when the URL has no usable one (e.g. ".../image").
//
// The CACHE file name stays hash-based on purpose: container.cpp derives it
// from the raw URL with the same FNV-1a, and changing it would silently break
// the "reuse what the preview already downloaded" fast path.
std::string sanitize_file_name(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (c < 0x20 || c == 0x7f || c == '"' || c == '*' || c == '?' ||
            c == '<' || c == '>' || c == '|' || c == '/' || c == '\\' ||
            c == ':')
            out += '_';
        else
            out += (char)c;
    }
    // Trailing dots/spaces are illegal on Windows and make CopyFileW fail.
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    return out;
}

// basename of the URL path, extension appended separately. Returns "" when
// the URL carries no recognisable image file name.
std::string url_basename(const std::string& url, const std::string& ext)
{
    size_t end = url.find_first_of("?#");
    std::string path = url.substr(0, end == std::string::npos ? url.size() : end);
    path = decode_url_path_octets(path);
    size_t slash = path.find_last_of("/\\");
    std::string base = (slash == std::string::npos) ? path : path.substr(slash + 1);
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos) base = base.substr(0, dot);
    base = sanitize_file_name(base);
    if (base.empty()) return {};
    if (base.size() > 60) {
        base.resize(60);
        // Do not cut a multi-byte UTF-8 character in half: a stray lead
        // byte at the end makes widen()/the filesystem name invalid.
        while (!base.empty() &&
               (static_cast<unsigned char>(base.back()) & 0xC0) == 0x80)
            base.pop_back();
        if (!base.empty() && static_cast<unsigned char>(base.back()) >= 0xC0)
            base.pop_back();
    }
    // 纯数字不是问题：picsum.photos/320/180.jpg 这种"尺寸即文件名"的图床
    // 很常见，180.jpg 比哈希名好得多。真正要挡的只是"看着像版本号"的
    // 名字（v1.2、20240101 之类）—— 那多半是路径末段被误当成了文件名，
    // 这时退回哈希更诚实。仅当"首段是 v + 数字"时才拒。
    if (base.size() >= 2 && (base[0] == 'v' || base[0] == 'V') &&
        isdigit((unsigned char)base[1]))
        return {};
    return base + ext;
}

// '>' that closes the tag starting at lt, skipping '>' inside quoted values.
size_t tag_end(const std::string& html, size_t lt)
{
    char quote = 0;
    for (size_t i = lt + 1; i < html.size(); ++i) {
        char c = html[i];
        if (quote) { if (c == quote) quote = 0; }
        else if (c == '"' || c == '\'') quote = c;
        else if (c == '>') return i;
    }
    return std::string::npos;
}

namespace {

bool ci_at(const std::string& haystack, size_t pos, const char* needle)
{
    for (size_t i = 0; needle[i]; ++i) {
        if (pos + i >= haystack.size() ||
            tolower((unsigned char)haystack[pos + i]) != tolower((unsigned char)needle[i]))
            return false;
    }
    return true;
}

bool attr_sep(unsigned char c)
{
    return c <= ' ' || c == 0x7f;
}

bool tag_delimiter(unsigned char c)
{
    return attr_sep(c) || c == '>' || c == '/';
}

std::string lower_copy(const std::string& s)
{
    std::string out = s;
    for (char& c : out) c = (char)tolower((unsigned char)c);
    return out;
}

struct RemoteImgRef {
    size_t valueBegin = 0;
    size_t valueEnd = 0;
    std::string url;
    bool remote = false;
};

size_t find_img_open(const std::string& html, size_t from)
{
    size_t i = from;
    while ((i = html.find('<', i)) != std::string::npos) {
        const size_t nameEnd = i + 4;
        if (ci_at(html, i + 1, "img") &&
            (nameEnd >= html.size() || tag_delimiter((unsigned char)html[nameEnd])))
            return i;
        ++i;
    }
    return std::string::npos;
}

// Parse src="...", src='...', or src=... inside one IMG tag. Returning the
// original byte range lets localization preserve the author's quoting style
// instead of rewriting every attribute to double quotes.
//
// 完整走一遍属性表（名字 → 可选值），跳过每个带引号值 —— 只找 "src=" 子串
// 会被 alt="src=e.png" 这类值内文本骗到早期返回，真实 src 反而漏掉；
// 引号后可紧贴下一个属性名（HTML5），这里按"值尾 +1 继续"天然支持。
bool img_src_value(const std::string& html, size_t lt, size_t gt,
                   size_t& valueBegin, size_t& valueEnd)
{
    size_t p = lt + 4;   // 跳过 "<img"
    while (p < gt) {
        while (p < gt && (attr_sep((unsigned char)html[p]) || html[p] == '/')) ++p;
        if (p >= gt) break;
        const size_t ns = p;
        while (p < gt && (isalnum((unsigned char)html[p]) || html[p] == '_' ||
                          html[p] == '-' || html[p] == ':')) ++p;
        if (p == ns) { ++p; continue; }
        const bool isSrc = lower_copy(html.substr(ns, p - ns)) == "src";

        size_t eq = p;
        while (eq < gt && attr_sep((unsigned char)html[eq])) ++eq;
        if (eq >= gt || html[eq] != '=') continue;   // 布尔属性：没有值可跳
        size_t v = eq + 1;
        while (v < gt && attr_sep((unsigned char)html[v])) ++v;
        if (v >= gt) break;

        const char quote = (html[v] == '"' || html[v] == '\'') ? html[v] : 0;
        const size_t vb = quote ? v + 1 : v;
        size_t ve;
        if (quote) {
            ve = html.find(quote, vb);
            if (ve == std::string::npos || ve > gt) return false;
            p = ve + 1;
        } else {
            ve = vb;
            while (ve < gt && !attr_sep((unsigned char)html[ve]) && html[ve] != '>') ++ve;
            p = ve;
        }
        if (isSrc) {
            valueBegin = vb;
            valueEnd = ve;
            return ve > vb;
        }
    }
    return false;
}

// Collect every remote IMG src occurrence (not just one per URL) so a
// repeated image can be rewritten without assuming double quotes.
std::vector<RemoteImgRef> collect_img_refs(const std::string& html)
{
    std::vector<RemoteImgRef> refs;
    size_t scan = 0;
    while (true) {
        const size_t lt = find_img_open(html, scan);
        if (lt == std::string::npos) break;
        const size_t gt = tag_end(html, lt);
        if (gt == std::string::npos) break;
        RemoteImgRef ref;
        if (img_src_value(html, lt, gt, ref.valueBegin, ref.valueEnd)) {
            ref.url = decode_attr_entities(html.substr(ref.valueBegin,
                                                       ref.valueEnd - ref.valueBegin));
            const std::string lower = lower_copy(ref.url);
            ref.remote = lower.rfind("http://", 0) == 0 ||
                         lower.rfind("https://", 0) == 0;
            refs.push_back(ref);
        }
        scan = gt + 1;
    }
    return refs;
}

} // namespace

// Pass 1 of localization, also reused by count_remote_image_srcs(): collect
// the de-duplicated http(s) IMG src values. Both passes stay inside each IMG
// tag; a script <script src> or a body/href occurrence must never be touched.
std::vector<std::string> collect_remote_img_srcs(const std::string& html)
{
    std::vector<std::string> attrs;
    for (const RemoteImgRef& ref : collect_img_refs(html)) {
        if (!ref.remote) continue;
        if (std::find(attrs.begin(), attrs.end(), ref.url) == attrs.end())
            attrs.push_back(ref.url);
    }
    return attrs;
}

}  // namespace

bool default_remote_fetch_impl(const std::string& url, const std::string& dest)
{
    // urlmon failed intermittently on this machine, so retry a couple of
    // times: transient network hiccups must not leave a remote src behind in
    // the exported page. A failed attempt can leave a truncated file - always
    // remove it before the next try, and on final failure, so a broken image
    // never gets copied into the export.
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (tlsFetchCancel && tlsFetchCancel->load()) break;
        if (attempt > 0) Sleep(300 * attempt);
        DeleteFileW(widen(dest).c_str());
        if (tlsFetchCancel && tlsFetchCancel->load()) break;
        if (http_get_once(url, dest) && file_has_bytes(dest)) return true;
    }
    DeleteFileW(widen(dest).c_str());
    return false;
}

RemoteFetchFn default_remote_fetch()
{
    return &default_remote_fetch_impl;
}

// 让 remote_image_file_name 与容器侧的命名完全一致（同一函数，无第二份实现）。
std::string remote_image_file_name(const std::string& url)
{
    std::string ext = url_image_ext(url);
    if (ext.empty()) return {};            // no trustworthy suffix
    std::string base = url_basename(url, ext);
    if (!base.empty()) return base;
    char fb[80];
    std::snprintf(fb, sizeof(fb), "image_%08x%s", img_url_hash(url), ext.c_str());
    return fb;
}

std::string RemoteImageNameAllocator::key(const std::string& name)
{
    // Windows file names are case-insensitive beyond ASCII. Return a wide
    // invariant-culture lowercase key so Ä/ä cannot be allocated as two
    // distinct assets that overwrite each other on disk. This is a collision
    // key, not a linguistic comparison used for sorting or display.
    if (name.empty()) return {};
    const int wideLen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                            name.data(),
                                            static_cast<int>(name.size()),
                                            nullptr, 0);
    if (wideLen <= 0) return name;  // invalid UTF-8: exact-byte fallback
    std::wstring wide(static_cast<size_t>(wideLen), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
                            static_cast<int>(name.size()), wide.data(),
                            wideLen) != wideLen)
        return name;
    const int foldedLen = LCMapStringEx(LOCALE_NAME_INVARIANT,
        LCMAP_LOWERCASE, wide.data(), wideLen, nullptr, 0,
        nullptr, nullptr, 0);
    if (foldedLen <= 0) return name;
    std::wstring folded(static_cast<size_t>(foldedLen), L'\0');
    if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                      wide.data(), wideLen, folded.data(), foldedLen,
                      nullptr, nullptr, 0) != foldedLen)
        return name;
    const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, folded.data(),
        foldedLen, nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 0) return name;
    std::string result(static_cast<size_t>(utf8Len), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, folded.data(), foldedLen,
                            result.data(), utf8Len, nullptr, nullptr) != utf8Len)
        return name;
    return result;
}

bool RemoteImageNameAllocator::isTaken(const std::string& name) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string folded = key(name);
    return std::any_of(m_taken.begin(), m_taken.end(),
                       [&](const std::string& other) { return key(other) == folded; });
}

bool RemoteImageNameAllocator::reserve(const std::string& name)
{
    if (name.empty()) return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string folded = key(name);
    const bool taken = std::any_of(m_taken.begin(), m_taken.end(),
                                   [&](const std::string& other) {
                                       return key(other) == folded;
                                   });
    if (taken) return false;
    m_taken.push_back(name);
    m_explicitNames.push_back(name);
    return true;
}

void RemoteImageNameAllocator::reserveLocalReference(const std::string& reference)
{
    if (reference.empty() || lower_copy(reference).compare(0, 5, "data:") == 0) return;
    if (reference.find("://") != std::string::npos) return;
    std::string decoded = reference;
    for (size_t i = 0; i + 2 < decoded.size();) {
        auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int hi = hex(decoded[i + 1]), lo = hex(decoded[i + 2]);
        if (hi >= 0 && lo >= 0) {
            decoded.replace(i, 3, 1, (char)((hi << 4) | lo));
            i += 1;
        } else ++i;
    }
    if (decoded.empty() || decoded.find(':') != std::string::npos ||
        decoded.find('\0') != std::string::npos) return;
    // Export preserves relative directories: img/logo.png is written under
    // img/ and cannot collide with a remote image at the output root. Normalize
    // dot segments lexically (no disk access), so ./logo.png and
    // img/../logo.png still claim the root-level name they actually write.
    const fs::path rel = pathutil::fromUtf8(decoded).lexically_normal();
    if (rel.empty() || rel.has_root_path() || rel.has_parent_path()) return;
    const std::string name = rel.filename().u8string();
    if (!name.empty() && name != "." && name != "..") {
        std::lock_guard<std::mutex> lock(m_mutex);
        const std::string folded = key(name);
        const bool knownLocal = std::any_of(m_localNames.begin(), m_localNames.end(),
            [&](const std::string& other) { return key(other) == folded; });
        if (!knownLocal) m_localNames.push_back(name);
        const bool taken = std::any_of(m_taken.begin(), m_taken.end(),
            [&](const std::string& other) { return key(other) == folded; });
        if (!taken) m_taken.push_back(name);
    }
}

void RemoteImageNameAllocator::allowUrlBase(const std::string& url)
{
    const std::string base = remote_image_file_name(url);
    if (base.empty()) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string folded = key(base);
    // Explicit document-local claims outrank every URL, regardless of the
    // order in which refs were scanned or a preview mapping was forked.
    const bool localClaim = std::any_of(m_localNames.begin(), m_localNames.end(),
        [&](const std::string& name) { return key(name) == folded; });
    if (localClaim) return;
    const bool explicitClaim = std::any_of(m_explicitNames.begin(), m_explicitNames.end(),
        [&](const std::string& name) { return key(name) == folded; });
    if (explicitClaim) return;
    // A name already assigned to any URL in this allocator is not a stale
    // directory entry; keep it reserved for the existing mapping.
    for (const auto &entry : m_byUrl)
        if (key(entry.second) == folded) return;
    // A directory scan records only "some ordinary file has this basename".
    // That is not proof that the current URL created or owns it. Keep the
    // reservation and choose a non-colliding name; only an already established
    // URL mapping (checked above) may reuse the existing output name.
    return;
}

void RemoteImageNameAllocator::reserveDirectory(const std::string& dir)
{
    if (dir.empty()) return;
    std::error_code ec;
    const fs::path root = pathutil::fromUtf8(dir);
    if (!fs::is_directory(root, ec)) return;
    std::lock_guard<std::mutex> lock(m_mutex);
    for (fs::directory_iterator it(root, fs::directory_options::skip_permission_denied, ec),
         end; !ec && it != end; it.increment(ec)) {
        std::error_code fileEc;
        if (!it->is_regular_file(fileEc)) continue;
        const std::string name = it->path().filename().u8string();
        if (name.empty()) continue;
        const std::string folded = key(name);
        const bool taken = std::any_of(m_taken.begin(), m_taken.end(),
                                       [&](const std::string& other) {
                                           return key(other) == folded;
                                       });
        if (!taken) m_taken.push_back(name);
    }
}

std::string RemoteImageNameAllocator::assign(const std::string& url)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto existing = m_byUrl.find(url);
    if (existing != m_byUrl.end()) {
        const std::string folded = key(existing->second);
        const bool localConflict = std::any_of(m_localNames.begin(), m_localNames.end(),
            [&](const std::string& name) { return key(name) == folded; });
        if (!localConflict) return existing->second;
        // Drop only this URL's stale mapping. Its old name stays in m_taken
        // for the local asset, and the collision loop below picks a new one.
        m_byUrl.erase(existing);
    }

    const std::string base = remote_image_file_name(url);
    if (base.empty()) return {};
    std::string unique = base;
    auto taken = [&](const std::string& candidate) {
        const std::string folded = key(candidate);
        return std::any_of(m_taken.begin(), m_taken.end(),
                           [&](const std::string& other) {
                               return key(other) == folded;
                           });
    };
    for (size_t n = 2; taken(unique); ++n) {
        const size_t dot = base.find_last_of('.');
        unique = base.substr(0, dot) + "_" + std::to_string(n) +
                 base.substr(dot);
    }
    m_byUrl[url] = unique;
    m_taken.push_back(unique);
    return unique;
}

void RemoteImageNameAllocator::clear()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_byUrl.clear();
    m_taken.clear();
    m_explicitNames.clear();
    m_localNames.clear();
}

std::shared_ptr<RemoteImageNameAllocator> RemoteImageNameAllocator::fork() const
{
    auto copy = std::make_shared<RemoteImageNameAllocator>();
    std::lock_guard<std::mutex> lock(m_mutex);
    copy->m_byUrl = m_byUrl;
    copy->m_taken = m_taken;
    copy->m_explicitNames = m_explicitNames;
    copy->m_localNames = m_localNames;
    return copy;
}

bool is_openable_image_name(const std::string& url_or_path)
{
    return !url_image_ext(url_or_path).empty();
}

bool is_preview_image_name(const std::string& url_or_path)
{
    return is_openable_image_name(url_or_path);
}

bool is_external_openable_image_name(const std::string& url_or_path)
{
    const std::string ext = url_image_ext(url_or_path);
    return !ext.empty() && ext != ".svg";
}

static std::string g_remoteCacheRootOverride;

void remote_image_cache_setRootForTests(const std::string& root)
{
    g_remoteCacheRootOverride = root;
}

std::string remote_image_cache_dir()
{
    if (!g_remoteCacheRootOverride.empty()) return g_remoteCacheRootOverride;
    const std::string base = pathutil::exeDir();
    if (base.empty()) return {};
    return base + "\\temp\\remote-cache";
}

std::string remote_image_cache_file(const std::string& url)
{
    const std::string ext = url_image_ext(url);
    const std::string dir = remote_image_cache_dir();
    if (ext.empty() || dir.empty()) return {};
    char name[80];
    std::snprintf(name, sizeof(name), "remote_%016llx%s",
                  (unsigned long long)remote_url_hash64(url), ext.c_str());
    return dir + "\\" + name;
}

void ensure_remote_image_cache_dir()
{
    const std::string dir = remote_image_cache_dir();
    if (dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::u8path(dir), ec);
}

bool copy_remote_image_from_cache(const std::string& url, const std::string& dest,
                                  int ttl_seconds)
{
    const std::string cache = remote_image_cache_file(url);
    if (cache.empty() || !file_has_bytes(cache)) return false;
    if (!file_is_fresh(cache, ttl_seconds)) return false;
    if (!link_or_copy_file(cache, dest)) return false;
    touch_cache_dir_mtime(remote_image_cache_dir());
    return true;
}

bool commit_remote_image_cache(const std::string& url, const std::string& src,
                               const std::string& dest)
{
    ensure_remote_image_cache_dir();
    const std::string cache = remote_image_cache_file(url);
    const std::string dir = remote_image_cache_dir();

    if (!cache.empty() && !dir.empty()) {
        // Atomic publish: another process may finish the same URL first; the
        // last writer wins and every reader sees a complete file.
        if (!MoveFileExW(widen(src).c_str(), widen(cache).c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            if (CopyFileW(widen(src).c_str(), widen(cache).c_str(), FALSE))
                DeleteFileW(widen(src).c_str());
        }
        if (file_has_bytes(cache) && link_or_copy_file(cache, dest)) {
            touch_cache_dir_mtime(dir);
            return true;
        }
    }

    // Cache unavailable (no extension / hardlink+copy both failed): still
    // deliver the downloaded bytes to the asset dir.
    if (file_has_bytes(src)) {
        const bool ok = CopyFileW(widen(src).c_str(), widen(dest).c_str(), FALSE) != 0;
        DeleteFileW(widen(src).c_str());
        if (ok && file_has_bytes(dest)) return true;
    }
    return file_has_bytes(dest);
}

static bool refreshRemoteImage(const std::string& url, const std::string& dest,
                               RemoteFetchFn fetch)
{
    static std::atomic<unsigned long long> seq{0};
    const std::string staging = dest + ".download-" +
        std::to_string(GetCurrentProcessId()) + "-" +
        std::to_string(seq.fetch_add(1)) + ".tmp";
    bool ok = fetch && fetch(url, staging) && file_has_bytes(staging);
    if (ok) {
        ok = MoveFileExW(widen(staging).c_str(), widen(dest).c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
    }
    if (!ok) DeleteFileW(widen(staging).c_str());
    return ok;
}

void localize_remote_images(std::string& html, const std::string& build_dir,
                            RemoteFetchFn fetch,
                            bool force_refresh,
                            const std::atomic<bool>* cancelled,
                            const std::shared_ptr<RemoteImageNameAllocator>& allocator)
{
    if (build_dir.empty()) return;
    FetchCancelGuard cancelGuard(cancelled);
    std::vector<RemoteImgRef> refs = collect_img_refs(html);
    if (refs.empty()) return;

    std::string root = build_dir;
    while (!root.empty() && (root.back() == '\\' || root.back() == '/'))
        root.pop_back();

    // Preview and export can pass the same allocator. When no preview owns
    // one (or the caller deliberately wants an isolated render), this local
    // allocator still gives one URL one stable name within this HTML.
    std::shared_ptr<RemoteImageNameAllocator> owned;
    if (!allocator) owned = std::make_shared<RemoteImageNameAllocator>();
    RemoteImageNameAllocator& names = allocator ? *allocator : *owned;
    // Existing top-level files include local images copied by md_to_html and
    // assets from earlier renders. Never let a remote basename displace them.
    names.reserveDirectory(root);
    // md_to_html copies local assets just before this function in the export
    // path, but a fresh output directory may not contain them yet at naming
    // time. Reserve every local IMG reference from this HTML explicitly.
    // Two phases are essential: releasing stale directory names and then
    // reserving ALL local references before any remote assignment. A local
    // logo.png appearing before/after its remote namesake must always win;
    // interleaving these operations let allowUrlBase erase that reservation.
    for (const RemoteImgRef& ref : refs)
        if (ref.remote) names.allowUrlBase(ref.url);
    for (const RemoteImgRef& ref : refs)
        if (!ref.remote) names.reserveLocalReference(ref.url);

    std::map<std::string, std::string> chosen;
    std::map<std::string, bool> fetchResults;
    std::vector<std::pair<RemoteImgRef, std::string>> replacements;

    for (const RemoteImgRef& ref : refs) {
        if (!ref.remote) continue;
        if (cancelled && cancelled->load()) break;
        auto known = chosen.find(ref.url);
        if (known == chosen.end()) {
            const std::string unique = names.assign(ref.url);
            if (unique.empty()) continue;
            const std::string dest = root + "\\" + unique;
            bool localized = false;
            if (force_refresh && fetch) {
                auto result = fetchResults.find(ref.url);
                if (result == fetchResults.end())
                    result = fetchResults.emplace(
                        ref.url, refreshRemoteImage(ref.url, dest, fetch)).first;
                localized = result->second;
            } else {
                localized = file_has_bytes(dest);
                if (!localized && fetch)
                    localized = fetch(ref.url, dest) && file_has_bytes(dest);
            }
            known = chosen.emplace(ref.url, localized ? unique : std::string()).first;
        }
        if (!known->second.empty()) replacements.emplace_back(ref, known->second);
    }

    // Replace collected byte ranges in reverse order: changing a later src
    // must not invalidate the offsets of earlier quoted/unquoted attributes.
    std::sort(replacements.begin(), replacements.end(),
              [](const auto& a, const auto& b) {
                  return a.first.valueBegin > b.first.valueBegin;
              });
    for (const auto& rep : replacements) {
        html.replace(rep.first.valueBegin,
                     rep.first.valueEnd - rep.first.valueBegin, rep.second);
    }
}

void localize_remote_images_async(
    std::string html, const std::string& build_dir, RemoteFetchFn fetch,
    const std::shared_ptr<std::atomic<bool>>& cancelled,
    std::function<void(std::string, bool)> done,
    const std::shared_ptr<RemoteImageNameAllocator>& allocator)
{
    auto state = std::make_shared<std::string>(std::move(html));
    // done 放进 shared 盒子再捕获：直接 move 进线程 lambda 的话，线程创建
    // 失败时外层 done 已被移空，catch 里的 if (done) 恒假，完成回调丢失，
    // 调用方的 busy 标志永远不复位。
    auto doneHolder =
        std::make_shared<std::function<void(std::string, bool)>>(std::move(done));
    auto run = [state, build_dir, fetch, cancelled, allocator, doneHolder]() {
        try {
            if (!cancelled || !cancelled->load()) {
                std::string localized = *state;
                localize_remote_images(localized, build_dir, fetch, true,
                                       cancelled.get(), allocator);
                *state = std::move(localized);
            }
        } catch (...) {
        }
        if (*doneHolder) {
            try {
                (*doneHolder)(std::move(*state), cancelled && cancelled->load());
            } catch (...) {
            }
        }
    };
    try {
        std::thread(std::move(run)).detach();
    } catch (...) {
        if (*doneHolder) {
            try {
                (*doneHolder)(std::move(*state), true);
            } catch (...) {
            }
        }
    }
}

int count_remote_image_srcs(const std::string& html)
{
    return (int)collect_remote_img_srcs(html).size();
}
