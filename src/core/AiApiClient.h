// AiApiClient.h - minimal OpenAI-compatible chat client.
// Pure WinHTTP + manual JSON; no FLTK dependency so it can run on a
// background thread. Synchronous: the caller is responsible for threading.
#pragma once

#include <atomic>
#include <cstddef>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Loopback host test - the single authoritative copy.
//
// Both the AI client (empty key is allowed only for loopback) and the settings
// dialog (plain HTTP needs a warning only for non-loopback) must agree on what
// counts as "local". Two decoupled copies had drifted: `0:0:0:0:0:0:0:1` and
// `127.999.1.1` were local to one and remote to the other. Kept header-only
// (pure string logic, no OS calls) so every consumer shares one definition
// without adding a link dependency on AiApiClient.cpp.
// ---------------------------------------------------------------------------
inline bool aiIsLoopbackHost(const std::string &host) {
    std::string h = host;
    // Bracketed IPv6 literal: strip the brackets first.
    if (!h.empty() && h.front() == '[') {
        const size_t close = h.find(']');
        if (close == std::string::npos) return false;
        h = h.substr(1, close - 1);
    }
    // Hostnames are case-insensitive: "LOCALHOST" is as trusted as "localhost".
    for (size_t i = 0; i < h.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(h[i]);
        if (c >= 'A' && c <= 'Z') h[i] = static_cast<char>(c - 'A' + 'a');
    }
    if (h == "localhost" || h == "localhost.localdomain") return true;
    // IPv6 loopback in both common spellings.
    if (h == "::1" || h == "0:0:0:0:0:0:0:1") return true;
    // IPv4 loopback 127.0.0.0/8: strict dotted quad. Each octet must be a
    // decimal number <= 255, so "127.999.1.1" and "127.1" are NOT trusted;
    // "127.0.0.1.example" fails the digit test.
    size_t at = 0;
    for (int part = 0; part < 4; ++part) {
        size_t end = h.size();
        if (part < 3) {
            const size_t dot = h.find('.', at);
            if (dot == std::string::npos) return false;
            end = dot;
        }
        if (end == at || end - at > 3) return false;
        unsigned value = 0;
        for (size_t i = at; i < end; ++i) {
            if (h[i] < '0' || h[i] > '9') return false;
            value = value * 10 + static_cast<unsigned>(h[i] - '0');
        }
        if (value > 255) return false;
        if (part == 0 && value != 127) return false;
        at = end + 1;
    }
    return at == h.size() + 1;
}

// Defensive cap on the serialized request body. There is no tokenizer or
// per-model pricing table in this project; a very wide bound simply prevents
// a huge selection plus a long history from allocating unbounded memory or
// producing an unexpectedly large bill. Normal requests are far below it.
constexpr std::size_t kMaxAiRequestBodyBytes = 8u << 20;  // 8 MiB

// Short, stable, human-readable classification of an HTTP status from the
// chat endpoint. No response body is included (error pages can be HTML).
const char *aiClassifyHttpStatus(int status);

struct AiChatMessage {
    // std::string (not const char*): callers build the vector from SSO-sized
    // literals and history entries; a pointer member invites a dangling read
    // once the owning container is cleared while a worker still holds a copy.
    std::string role;      // "system" / "user" / "assistant"
    std::string content;
};

struct AiChatResult {
    bool    ok = false;      // HTTP 200 + content extracted
    int     httpStatus = 0;  // 0 = transport error
    std::string content;     // choices[0].message.content (empty if none)
    std::string error;       // human-readable error (transport / HTTP / parse)
};

// Parsed HTTP(S) endpoint. Exposed for regression tests; no network I/O.
struct AiEndpointParts {
    bool valid = false;
    bool useTls = true;
    unsigned short port = 0;
    bool explicitPort = false;
    std::string host;
    std::string path;
};

// Parse [http|https]://host[:port]/path. An explicitly supplied port is
// preserved exactly (including http://host:443). Invalid ports/empty hosts
// return valid=false. Bracketed IPv6 hosts are accepted.
AiEndpointParts parseAiEndpoint(const std::string &endpoint);

// POST {model, messages, temperature, stream} to `endpoint` (a FULL URL
// such as https://open.bigmodel.cn/api/paas/v4/chat/completions) with
// Bearer auth. `timeoutMs` covers connect/send/receive.
// No max_tokens is sent: there is no setting for it anywhere in the project,
// so the provider's own default applies (the previous comment was stale).
//
// Only standard OpenAI-compatible fields are sent, so the configured
// provider (Zhipu by default) accepts it.
// cancelFlag is COOPERATIVE, not an immediate abort: it is checked before
// sending, between send and receive, and once per response read chunk. A
// blocking WinHttpSendRequest / WinHttpReceiveResponse / WinHttpReadData
// call is not interrupted mid-call, so a cancel issued after the request was
// sent takes effect only when the current network stage returns - at worst
// after the remaining timeoutMs of that stage - and then reports an error.
// (Synchronous WinHTTP model; an earlier comment promised "closed
// immediately", which this client never did.)
AiChatResult aiChatCompletion(const std::string &apiKey,
                              const std::string &model,
                              const std::vector<AiChatMessage> &messages,
                              const std::string &endpoint,
                              int timeoutMs = 300000,
                              std::atomic<bool> *cancelFlag = nullptr);

// Extract choices[0].message.content from a complete non-streaming response.
// Exposed for deterministic parser regression tests; no network I/O.
bool aiExtractMessageContent(const std::string &body, std::string &out);

// Escape a string for embedding in a JSON string literal.
std::string aiJsonEscape(const std::string &s);
