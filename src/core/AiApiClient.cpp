// AiApiClient.cpp - OpenAI-compatible chat client via WinHTTP.
#include "AiApiClient.h"

#include <windows.h>
#include <winhttp.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#pragma comment(lib, "winhttp.lib")

namespace {
// Convert a UTF-8 string to UTF-16 (WinHTTP expects wide strings). The old
// `std::wstring(s.begin(), s.end())` cast each byte to a wchar_t, mangling
// any non-ASCII character in the API key or endpoint host - authentication
// then silently failed against providers that require IDN/UTF-8 hosts.
bool startsWithAsciiCi(const std::string &text, const char *prefix) {
    size_t i = 0;
    for (; prefix[i] != '\0'; ++i) {
        if (i >= text.size()) return false;
        unsigned char a = static_cast<unsigned char>(text[i]);
        if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a - 'A' + 'a');
        if (a != static_cast<unsigned char>(prefix[i])) return false;
    }
    return true;
}

std::wstring utf8ToWide(const std::string &s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(),
                                (int)s.size(), nullptr, 0);
    if (n <= 0) return std::wstring();   // invalid UTF-8: pass empty rather than garbage
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(),
                        (int)s.size(), &w[0], n);
    return w;
}
} // namespace

// ---------------------------------------------------------------------------
// JSON helpers (minimal, defensive)
// ---------------------------------------------------------------------------

const char *aiClassifyHttpStatus(int status) {
    switch (status) {
    case 400: return "bad request (check the endpoint URL)";
    case 401: case 403: return "authentication failed (check the API key)";
    case 404: return "endpoint not found (check the API URL)";
    case 408: return "request timed out";
    case 429: return "rate limited by the provider";
    case 500: case 502: case 503: case 504:
        return "provider temporarily unavailable";
    default:
        if (status >= 500) return "provider error";
        if (status >= 400) return "request rejected by the provider";
        return "unexpected response";
    }
}

std::string aiJsonEscape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n";  break;
        case '\r': out += "\\r";  break;
        case '\t': out += "\\t";  break;
        case '\b': out += "\\b";  break;
        case '\f': out += "\\f";  break;
        default:
            if (c < 0x20) {
                char buf[8];
                snprintf(buf, sizeof(buf), "\\u%04X", c);
                out += buf;
            } else {
                out += (char)c;
            }
        }
    }
    return out;
}

static bool jsonDecodeString(const std::string &body, size_t &i, std::string &out) {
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
                // Combine a UTF-16 surrogate pair (e.g. \uD83D\uDE00 emoji /
                // supplementary-plane chars) into a single code point. Each
                // half alone would otherwise be encoded as invalid (CESU-8).
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    // High surrogate: require a following "\uXXXX" low half.
                    if (i + 6 > body.size() || body[i] != '\\' || body[i + 1] != 'u')
                        return false;    // lone high surrogate is invalid JSON
                    unsigned lo = 0;
                    for (int k = 0; k < 4; ++k) {
                        char h = body[i + 2 + k];
                        lo <<= 4;
                        if (h >= '0' && h <= '9') lo |= (unsigned)(h - '0');
                        else if (h >= 'a' && h <= 'f') lo |= (unsigned)(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') lo |= (unsigned)(h - 'A' + 10);
                        else return false;
                    }
                    if (lo < 0xDC00 || lo > 0xDFFF) return false;  // not a low half
                    i += 6;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    return false;    // lone low surrogate is invalid JSON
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

// Index just past the JSON string opened at `i`, or npos on a broken string.
static size_t skipJsonString(const std::string &body, size_t i) {
    if (i >= body.size() || body[i] != '"') return std::string::npos;
    ++i;
    while (i < body.size()) {
        if (body[i] == '\\') { i += 2; continue; }
        if (body[i] == '"') return i + 1;
        ++i;
    }
    return std::string::npos;
}

// Index of the '}' closing the object opened at `open` (strings skipped so a
// '}' inside a value never ends the object early).
static size_t jsonObjectEnd(const std::string &body, size_t open) {
    if (open >= body.size() || body[open] != '{') return std::string::npos;
    int depth = 0;
    size_t i = open;
    while (i < body.size()) {
        const char c = body[i];
        if (c == '"') {
            const size_t end = skipJsonString(body, i);
            if (end == std::string::npos) return std::string::npos;
            i = end;
            continue;
        }
        if (c == '{') ++depth;
        else if (c == '}') { if (--depth == 0) return i; }
        ++i;
    }
    return std::string::npos;
}

// Index of a direct member's value inside the object [open, close]. Nested
// objects/arrays are skipped, so a "content" inside tool_calls is not
// mistaken for message.content.
static size_t jsonDirectValue(const std::string &body, size_t open, size_t close,
                              const char *key) {
    const std::string needle = std::string("\"") + key + "\"";
    int depth = 0;
    size_t i = open + 1;
    while (i < close && i < body.size()) {
        if (body[i] == '"') {
            const size_t end = skipJsonString(body, i);
            if (end == std::string::npos || end > close) return std::string::npos;
            if (depth == 0 && body.compare(i, needle.size(), needle) == 0) {
                // A matching string is only a member NAME when optional
                // whitespace is followed by ':'. Otherwise a value such as
                // "model":"choices" would borrow the next member's colon.
                size_t afterKey = end;
                while (afterKey < close &&
                       (body[afterKey] == ' ' || body[afterKey] == '\t' ||
                        body[afterKey] == '\r' || body[afterKey] == '\n'))
                    ++afterKey;
                if (afterKey >= close || body[afterKey] != ':') {
                    i = end;
                    continue;
                }
                const size_t colon = afterKey;
                if (colon == std::string::npos || colon >= close) return std::string::npos;
                const size_t v = body.find_first_not_of(" \t\r\n", colon + 1);
                if (v == std::string::npos || v >= close) return std::string::npos;
                return v;
            }
            i = end;
            continue;
        }
        if (body[i] == '{' || body[i] == '[') ++depth;
        else if (body[i] == '}' || body[i] == ']') --depth;
        ++i;
    }
    return std::string::npos;
}

// Extract strictly choices[0].message.content. The old code took the LAST
// "content" anywhere in the reply; with tool_calls enabled that could be a
// nested function argument and silently replaced the assistant's answer.
bool aiExtractMessageContent(const std::string &body, std::string &out) {
    size_t root = 0;
    while (root < body.size() &&
           (body[root] == ' ' || body[root] == '\t' ||
            body[root] == '\r' || body[root] == '\n'))
        ++root;
    if (root >= body.size() || body[root] != '{') return false;
    const size_t rootEnd = jsonObjectEnd(body, root);
    if (rootEnd == std::string::npos) return false;
    const size_t arr = jsonDirectValue(body, root, rootEnd, "choices");
    if (arr == std::string::npos || body[arr] != '[') return false;
    size_t obj = body.find_first_not_of(" \t\r\n", arr + 1);
    if (obj == std::string::npos || obj >= rootEnd || body[obj] != '{') return false;
    const size_t objEnd = jsonObjectEnd(body, obj);
    if (objEnd == std::string::npos) return false;
    const size_t msg = jsonDirectValue(body, obj, objEnd, "message");
    if (msg == std::string::npos || body[msg] != '{') return false;
    const size_t msgEnd = jsonObjectEnd(body, msg);
    if (msgEnd == std::string::npos) return false;
    size_t content = jsonDirectValue(body, msg, msgEnd, "content");
    if (content == std::string::npos || body[content] != '"') return false;
    return jsonDecodeString(body, content, out);
}

// ---------------------------------------------------------------------------
// HTTP client
// ---------------------------------------------------------------------------

AiEndpointParts parseAiEndpoint(const std::string &endpoint) {
    AiEndpointParts parts;
    parts.useTls = true;
    std::string u = endpoint;
    if (startsWithAsciiCi(u, "https://")) {
        parts.useTls = true;
        u = u.substr(8);
    } else if (startsWithAsciiCi(u, "http://")) {
        parts.useTls = false;
        u = u.substr(7);
    } else {
        return parts;
    }

    const size_t authorityEnd = u.find_first_of("/?#");
    const std::string authority = u.substr(0, authorityEnd);
    if (authorityEnd == std::string::npos) {
        parts.path = "/";
    } else if (u[authorityEnd] == '/') {
        parts.path = u.substr(authorityEnd);
    } else {
        // A query/fragment may follow a host without a slash. Keep the query
        // in the request target but never send a fragment to WinHTTP.
        parts.path = "/" + u.substr(authorityEnd);
    }
    const size_t fragment = parts.path.find('#');
    if (fragment != std::string::npos) parts.path.erase(fragment);

    std::string portText;
    if (!authority.empty() && authority[0] == '[') {
        const size_t closeBracket = authority.find(']');
        if (closeBracket == std::string::npos) return parts;
        parts.host = authority.substr(1, closeBracket - 1);
        if (closeBracket + 1 < authority.size()) {
            if (authority[closeBracket + 1] != ':') return parts;
            portText = authority.substr(closeBracket + 2);
            parts.explicitPort = true;
        }
    } else {
        const size_t colon = authority.rfind(':');
        if (colon != std::string::npos) {
            // Multiple unbracketed colons indicate an invalid IPv6 literal.
            if (authority.find(':') != colon) return parts;
            parts.host = authority.substr(0, colon);
            portText = authority.substr(colon + 1);
            parts.explicitPort = true;
        } else {
            parts.host = authority;
        }
    }

    if (parts.host.empty()) return parts;
    if (parts.explicitPort) {
        if (portText.empty()) return parts;
        unsigned long value = 0;
        for (char c : portText) {
            if (c < '0' || c > '9') return parts;
            value = value * 10 + static_cast<unsigned>(c - '0');
            if (value > 65535) return parts;
        }
        if (value == 0) return parts;
        parts.port = static_cast<unsigned short>(value);
    } else {
        parts.port = parts.useTls ? INTERNET_DEFAULT_HTTPS_PORT
                                  : INTERNET_DEFAULT_HTTP_PORT;
    }
    parts.valid = true;
    return parts;
}

AiChatResult aiChatCompletion(const std::string &apiKey,
                              const std::string &model,
                              const std::vector<AiChatMessage> &messages,
                              const std::string &endpoint,
                              int timeoutMs,
                              std::atomic<bool> *cancelFlag) {
    AiChatResult res;

    if (model.empty() || endpoint.empty()) {
        res.error = "Model / endpoint is empty";
        return res;
    }

    const AiEndpointParts endpointParts = parseAiEndpoint(endpoint);
    if (!endpointParts.valid) {
        res.error = "Invalid endpoint URL";
        return res;
    }
    // An empty key is only acceptable for a loopback endpoint (local OpenAI
    // servers need no auth). Sending an unauthenticated request to a public
    // host would be a silent misconfiguration, so fail early there.
    const bool localNoAuth = apiKey.empty() &&
                             aiIsLoopbackHost(endpointParts.host);
    if (apiKey.empty() && !localNoAuth) {
        res.error = "API key is empty (set one, or use a local server)";
        return res;
    }
    const std::wstring whost = utf8ToWide(endpointParts.host);
    const std::wstring wpath = utf8ToWide(endpointParts.path);
    if (whost.empty() || wpath.empty()) {
        res.error = "Endpoint is not valid UTF-8";
        return res;
    }
    const bool useTls = endpointParts.useTls;
    const INTERNET_PORT port = endpointParts.port;

    std::string body = "{";
    body += "\"model\":\"" + aiJsonEscape(model) + "\",";
    body += "\"messages\":[";
    for (size_t i = 0; i < messages.size(); ++i) {
        if (i > 0) body += ",";
        // role is caller-supplied too: escape it or a quote/backslash in it
        // breaks the whole request body (content was already escaped).
        body += "{\"role\":\"" + aiJsonEscape(messages[i].role) +
                "\",\"content\":\"" + aiJsonEscape(messages[i].content) + "\"}";
    }
    body += "],";
    body += "\"temperature\":0.3,";
    body += "\"stream\":false";
    body += "}";
    if (body.size() > kMaxAiRequestBodyBytes) {
        res.error = "Request too large (shorten the selection or history)";
        return res;
    }

    HINTERNET hSession = WinHttpOpen(L"Pecia/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                     WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) { res.error = "WinHttpOpen failed"; return res; }

    HINTERNET hConnect = WinHttpConnect(hSession, whost.c_str(), port, 0);
    if (!hConnect) {
        res.error = "WinHttpConnect failed";
        WinHttpCloseHandle(hSession);
        return res;
    }

    // Never let WinHTTP follow redirects automatically. WinHTTP replays
    // custom headers and the POST body across hosts on 302/307, which would
    // leak "Authorization: Bearer <API key>" and the request body to the
    // redirect target. WinHTTP has no redirect flag on OpenRequest: the
    // redirect feature must be disabled via WINHTTP_OPTION_DISABLE_FEATURE.
    // BYOK endpoints should use the final URL; 3xx is reported as an error.
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"POST", wpath.c_str(), nullptr,
                                             WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             useTls ? WINHTTP_FLAG_SECURE : 0);
    if (!hRequest) {
        res.error = "WinHttpOpenRequest failed";
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return res;
    }
    {
        DWORD disabledFeatures = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(hRequest, WINHTTP_OPTION_DISABLE_FEATURE, &disabledFeatures,
                         sizeof(disabledFeatures));
    }

    // Check cancellation before setting timeouts.
    if (cancelFlag && cancelFlag->load()) {
        res.error = "Request cancelled by user";
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return res;
    }

    // Preserve the caller's connect/send/receive timeouts. Shortening these
    // to a poll interval rejects legitimate slow model responses. The cancel
    // flag is checked between stages and reads; handles are only closed by
    // the worker that owns them, avoiding cross-thread close/UAF races.
    // Cancellation is cooperative: the blocking WinHTTP calls below cannot be
    // aborted mid-call, so a cancel that arrives after the request was sent
    // is observed when the current send/receive stage returns (bounded by
    // the remaining timeoutMs of that stage), never "immediately".
    WinHttpSetTimeouts(hRequest, timeoutMs, timeoutMs, timeoutMs, timeoutMs);

    std::wstring headers = L"Content-Type: application/json\r\n";
    if (!localNoAuth) {
        // Omit Authorization entirely for a keyless local server; some
        // local proxies reject an empty "Bearer " header.
        std::string auth = "Authorization: Bearer " + apiKey + "\r\n";
        headers += utf8ToWide(auth);
    }

    BOOL ok = WinHttpSendRequest(hRequest, headers.c_str(), (DWORD)-1,
                                 (LPVOID)body.c_str(), (DWORD)body.size(),
                                 (DWORD)body.size(), 0);
    if (!ok) {
        res.error = (cancelFlag && cancelFlag->load())
            ? "Request cancelled by user"
            : "WinHttpSendRequest failed (timeout or network)";
        goto done;
    }

    // Check cancellation after send, before receiving.
    if (cancelFlag && cancelFlag->load()) {
        res.error = "Request cancelled by user";
        WinHttpCloseHandle(hRequest);
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return res;
    }

    ok = WinHttpReceiveResponse(hRequest, nullptr);
    if (!ok) {
        res.error = (cancelFlag && cancelFlag->load())
            ? "Request cancelled by user"
            : "WinHttpReceiveResponse failed";
        goto done;
    }

    {
        DWORD status = 0, statusLen = sizeof(status);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen,
                            WINHTTP_NO_HEADER_INDEX);
        res.httpStatus = (int)status;
    }

    // Redirects are not followed (WINHTTP_DISABLE_REDIRECTS is set above), so
    // neither the API key nor the request body can leave the configured host.
    // Report an actionable error instead of parsing a 3xx body as an answer.
    if (res.httpStatus >= 300 && res.httpStatus < 400) {
        res.error = "HTTP " + std::to_string(res.httpStatus) +
                    ": endpoint returned a redirect; check the base URL " +
                    "(automatic redirects are disabled to protect the API key)";
        goto done;
    }

    {
        std::string reply;
        char buf[16384];
        DWORD read = 0;
        // Hard cap on the response body so a malicious/broken endpoint
        // cannot exhaust memory (this client sends no max_tokens, so the
        // provider's own default bounds the model output; a bad server can
        // still stream arbitrary data).
        const size_t kMaxReply = 64u << 20;   // 64 MB
        while (true) {
            // Cancel must also fire mid-body: before, the flag was only
            // consulted around the request phase, so 清除 during a long
            // generation kept reading the whole reply.
            if (cancelFlag && cancelFlag->load()) {
                res.error = "Request cancelled by user";
                goto done;
            }
            BOOL rok = WinHttpReadData(hRequest, buf, sizeof(buf), &read);
            if (!rok) {
                // WinHttpReadData returning FALSE is a transport error, not
                // EOF: a 200 + truncated body used to be reported as success
                // (same stance as httpDownload() in core/Updater.cpp).
                res.error = (cancelFlag && cancelFlag->load())
                    ? "Request cancelled by user"
                    : "Connection dropped mid-response";
                goto done;
            }
            if (read == 0) break;             // normal end of response
            if (reply.size() + read > kMaxReply) {
                res.error = "Response body exceeds 64 MB limit";
                goto done;
            }
            reply.append(buf, read);
        }
        if (res.httpStatus == 200) {
            std::string content;
            if (aiExtractMessageContent(reply, content)) {
                res.ok = true;
                res.content = content;
            } else {
                res.error = "No content in response: " + reply.substr(0, 300);
            }
        } else {
            // Keep the status line short and stable; the raw provider reply
            // (often an HTML error page) is diagnostic only, never shown in
            // the chat. Trim it to one short line for the log.
            std::string detail = reply.substr(0, 200);
            const size_t nl = detail.find_first_of("\r\n");
            if (nl != std::string::npos) detail.resize(nl);
            if (detail.empty()) detail = "no response body";
            res.error = "HTTP " + std::to_string(res.httpStatus) + ": " +
                        aiClassifyHttpStatus(res.httpStatus) + " - " + detail;
        }
    }

done:
    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    if (!res.ok && res.error.empty()) res.error = "Unknown failure";
    return res;
}
