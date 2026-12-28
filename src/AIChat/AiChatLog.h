// AiChatLog.h - ai_chat.txt 的序列化/解析（纯函数，供单测直接覆盖）。
//
// AI 对话历史的落盘格式（照 Lua 控制台 script.last.txt 的模式：exe 同级纯
// 文本、宽字符路径兼容中文安装目录）。文件是**追加式日志**：每条消息发送/
// 收到时立即追加，"清除"按钮才清空——不点清除就不消失。
//
// 每条一个块：
//     [user 2026-10-31 12:00:00]
//     内容（可多行）
//
//     [assistant ...]
//     ...
// 标记行内的角色后可带时间戳（加载时原样交回，供 UI 恢复显示）。
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace ai_chat_log {

// 日志文件路径：exe 同级 ai_chat.txt。对话状态只有这一份文件：主窗口把
// 选中文本作为 user 记录追加，AIChatPane（主窗口右侧面板）轮询同一文件变化
// 并以其为上下文发起请求。不再有独立的 AI 对话 exe——但 Pecia.exe 可以被
// 用户开成多个实例，它们共享这同一份日志，所以下面的读写都经 LogLock 做
// 跨进程串行、并用 RequestClaim 保证同一条 user 记录只被一个实例自动发送。
//
// 文件名是单后缀 ai_chat.txt（旧版叫 ai_chat.log.txt，两个后缀读起来别扭）。

// 旧名 ai_chat.log.txt → 新名 ai_chat.txt 的一次性迁移（单次进程运行内只做一次）。
// 返回 true = 新名可用（已迁移、本来就用新名、或没有历史文件）。
// 迁移失败（旧文件被占用打开）时返回 false，调用方这一轮继续用旧名
// —— 宁可名字难看，也不能让同一进程的两条读写路径分裂成两套历史。
inline bool migrateLegacyLogName(const std::wstring &dir) {
    const std::wstring nu = dir + L"\\ai_chat.txt";
    const std::wstring old = dir + L"\\ai_chat.log.txt";
    if (GetFileAttributesW(nu.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    if (GetFileAttributesW(old.c_str()) == INVALID_FILE_ATTRIBUTES) return true;
    return MoveFileW(old.c_str(), nu.c_str()) != 0;
}

inline std::wstring &defaultLogPathOverride() {
    static std::wstring path;
    return path;
}

inline void setDefaultLogPathForTests(const std::wstring &path) {
    defaultLogPathOverride() = path;
}

// GetModuleFileNameW truncates at the supplied capacity and reports that
// capacity. Grow instead of constructing a wstring from a truncated path.
inline bool moduleFilePath(std::wstring &path) {
    DWORD capacity = MAX_PATH;
    for (int attempt = 0; attempt < 8; ++attempt) {
        std::vector<wchar_t> buf(capacity, L'\0');
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), capacity);
        if (n == 0) return false;
        if (n < capacity) {
            path.assign(buf.data(), n);
            return !path.empty();
        }
        if (capacity >= 32768) return false;
        capacity *= 2;
    }
    return false;
}

inline std::wstring defaultLogPath() {
    if (!defaultLogPathOverride().empty()) return defaultLogPathOverride();
    std::wstring exePath;
    if (!moduleFilePath(exePath)) return L"ai_chat.txt";
    wchar_t *slash = wcsrchr(exePath.data(), L'\\');
    if (slash) *slash = 0;
    const std::wstring dir(exePath.c_str());
    static const bool legacyMigrated = migrateLegacyLogName(dir);
    return legacyMigrated ? dir + L"\\ai_chat.txt"
                          : dir + L"\\ai_chat.log.txt";
}

// Cross-process serialization for read/modify/append/clear operations on
// the shared log. The lock file lives beside the log and is never deleted:
// deleting it would let two instances create different lock objects.
class LogLock {
public:
    explicit LogLock(const std::wstring &logPath) {
        std::wstring lockPath = logPath + L".lock";
        m_handle = CreateFileW(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (m_handle == INVALID_HANDLE_VALUE) return;
        bool locked = false;
        for (int attempt = 0; attempt < 40; ++attempt) {
            OVERLAPPED ov{};
            if (LockFileEx(m_handle,
                           LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                           0, 1, 0, &ov)) {
                locked = true;
                break;
            }
            if (GetLastError() != ERROR_LOCK_VIOLATION) break;
            Sleep(50);
        }
        if (!locked) {
            CloseHandle(m_handle);
            m_handle = INVALID_HANDLE_VALUE;
        }
    }
    ~LogLock() {
        if (m_handle == INVALID_HANDLE_VALUE) return;
        OVERLAPPED ov{};
        UnlockFileEx(m_handle, 0, 1, 0, &ov);
        CloseHandle(m_handle);
    }
    bool owned() const { return m_handle != INVALID_HANDLE_VALUE; }
    LogLock(const LogLock &) = delete;
    LogLock &operator=(const LogLock &) = delete;

private:
    HANDLE m_handle = INVALID_HANDLE_VALUE;
};

// A process that is actively requesting a completion claims the tail user
// turn inside the same log lock. Other instances must not auto-send it.
// The claim is a byte-range lock on the separate .claim file; the OS releases
// it when the process exits, so a crash cannot leave a permanent "handled"
// marker. Claims are advisory and independent for different tail offsets?
// Use one fixed byte for simplicity: only one request across all instances
// is allowed at a time. That is conservative but prevents duplicate sends.
class RequestClaim {
public:
    explicit RequestClaim(const std::wstring &logPath) {
        std::wstring path = logPath + L".claim";
        m_handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (m_handle == INVALID_HANDLE_VALUE) return;
        OVERLAPPED ov{};
        if (!LockFileEx(m_handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                        0, 1, 0, &ov)) {
            CloseHandle(m_handle);
            m_handle = INVALID_HANDLE_VALUE;
        }
    }
    ~RequestClaim() {
        if (m_handle == INVALID_HANDLE_VALUE) return;
        OVERLAPPED ov{};
        UnlockFileEx(m_handle, 0, 1, 0, &ov);
        CloseHandle(m_handle);
    }
    bool owned() const { return m_handle != INVALID_HANDLE_VALUE; }
    RequestClaim(const RequestClaim &) = delete;
    RequestClaim &operator=(const RequestClaim &) = delete;

private:
    HANDLE m_handle = INVALID_HANDLE_VALUE;
};

using Turn = std::pair<std::string, std::string>;
using Turns = std::vector<Turn>;

struct Entry {
    std::string role;     // "user" / "assistant"
    std::string time;     // "2026-10-31 12:00:00"；旧条目/缺失时为空
    std::string content;  // 可多行，原样保留首尾/结尾换行
    size_t fileOffset = 0; // marker byte offset in the raw log
};

inline std::size_t recentHistoryStart(std::size_t total, std::size_t maxMessages) {
    return total > maxMessages ? total - maxMessages : 0;
}

// Reply selection for the MCP `ai.get(after=...)` op. `after` is the byte
// offset of the user turn returned by `ai.send`; -1 keeps the legacy "last
// reply" behaviour. With an offset, return the FIRST assistant entry whose
// marker starts after it ("" until that reply arrives), so a client polling
// after a send cannot mistake a stale earlier answer for this question's.
inline std::string replyAfter(const std::vector<Entry> &entries, long long after) {
    if (after < 0) {
        std::string last;
        for (const Entry &e : entries)
            if (e.role == "assistant") last = e.content;
        return last;
    }
    for (const Entry &e : entries)
        if (e.role == "assistant" && (long long)e.fileOffset > after)
            return e.content;
    return {};
}

inline std::string withHistoryTruncationNotice(const std::string &systemPrompt,
                                               std::size_t omittedMessages) {
    if (omittedMessages == 0) return systemPrompt;
    return systemPrompt + "\n\n【上下文说明】本次请求省略了 " +
           std::to_string(omittedMessages) +
           " 条更早的对话消息；这些内容不可用，请不要臆测。";
}

namespace detail {

inline bool roleMarkerAt(const std::string &line, size_t at) {
    const char *roles[] = {"user", "assistant"};
    for (const char *role : roles) {
        const size_t n = strlen(role);
        if (at + n + 1 > line.size() ||
            line.compare(at, n + 1, std::string("[") + role) != 0) continue;
        const char after = at + n + 1 < line.size() ? line[at + n + 1] : '\0';
        if (after == ']' || after == ' ') return true;
    }
    return false;
}

inline bool escapedRoleMarkerLine(const std::string &line) {
    size_t at = 0;
    while (at < line.size() && line[at] == '\\') ++at;
    return at > 0 && roleMarkerAt(line, at);
}

// New blocks carry an explicit byte length so content trailing newlines,
// leading blank lines and embedded marker lines round-trip exactly. Only the
// single '\n' after the content is the inter-block separator.
inline bool hasLengthHeader(const std::string &body, size_t afterMarker) {
    static const char kPrefix[] = "PECIA_";
    const size_t prefixLen = strlen(kPrefix);
    return afterMarker + prefixLen <= body.size() &&
           body.compare(afterMarker, prefixLen, kPrefix) == 0;
}

inline bool lengthBlockEnd(const std::string &body, size_t afterMarker,
                           size_t &blockEnd, size_t &contentStart,
                           size_t &contentLen) {
    static const char kPrefix[] = "PECIA_LEN:";
    const size_t prefixLen = strlen(kPrefix);
    if (afterMarker + prefixLen > body.size() ||
        body.compare(afterMarker, prefixLen, kPrefix) != 0)
        return false;
    const size_t lenStart = afterMarker + prefixLen;
    const size_t nl = body.find('\n', lenStart);
    if (nl == std::string::npos || nl == lenStart) return false;
    contentStart = nl + 1;
    const size_t avail = body.size() - contentStart;
    size_t n = 0;
    for (size_t i = lenStart; i < nl; ++i) {
        const char c = body[i];
        if (c < '0' || c > '9') return false;
        const size_t d = static_cast<size_t>(c - '0');
        if (n > avail / 10 || (n == avail / 10 && d > avail % 10)) return false;
        n = n * 10 + d;
    }
    contentLen = n;
    const size_t afterContent = contentStart + contentLen;
    if (afterContent >= body.size() || body[afterContent] != '\n') return false;
    blockEnd = afterContent + 1;
    if (blockEnd == body.size()) return true;
    const size_t nextNl = body.find('\n', blockEnd);
    std::string nextLine = body.substr(
        blockEnd, (nextNl == std::string::npos ? body.size() : nextNl) - blockEnd);
    if (!nextLine.empty() && nextLine.back() == '\r') nextLine.pop_back();
    return roleMarkerAt(nextLine, 0);
}

} // namespace detail

// 一条记录 → 文本块（追加进文件的最小单位）。
// Locked, checked append. beforeSize/afterSize are valid only on success.
// A failed flush/close may still have appended bytes, so callers must force a
// reload (size unknown) rather than assuming nothing reached the file.
inline bool appendBlockChecked(const std::wstring &path,
                               const std::string &block,
                               long long *beforeSize = nullptr,
                               long long *afterSize = nullptr) {
    LogLock lock(path);
    if (!lock.owned()) return false;
    FILE *f = _wfopen(path.c_str(), L"ab");
    if (!f) return false;
    if (_fseeki64(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    const __int64 before = _ftelli64(f);
    if (before < 0) { fclose(f); return false; }
    const size_t written = block.empty() ? 0
        : fwrite(block.data(), 1, block.size(), f);
    const bool writeOk = written == block.size() && ferror(f) == 0;
    const bool flushOk = fflush(f) == 0;
    const bool closeOk = fclose(f) == 0;
    if (!writeOk || !flushOk || !closeOk) return false;
    if (beforeSize) *beforeSize = static_cast<long long>(before);
    if (afterSize) *afterSize = static_cast<long long>(before) +
                                static_cast<long long>(block.size());
    return true;
}

// A trailing user turn is identified by BOTH its file offset and content.
// Offset alone is insufficient after clear/truncate/reuse; content alone
// would suppress an intentional identical question in a later turn.
inline bool sameUserTurnIdentity(long long offsetA, const std::string &contentA,
                                 long long offsetB, const std::string &contentB) {
    return offsetA >= 0 && offsetA == offsetB && contentA == contentB;
}

inline std::string serializeTurn(const char *role, const char *ts,
                                 const std::string &text) {
    std::string out = std::string("[") + (role ? role : "");
    if (ts && *ts) { out += ' '; out += ts; }
    out += "]\nPECIA_LEN:" + std::to_string(text.size()) + "\n";
    out += text;
    out += '\n';
    return out;
}

// 全文件 → 条目列表。容错哲学与 recent file.ini 一致：手工编辑/半截写入
// 不能毁掉整份历史——只认 [user]/[assistant] 开新条目，其它一切行按内容
// 处理（包括未知的 [xxx] 行），空条目跳过，UTF-8 BOM 剥离。
inline std::vector<Entry> parseChatLog(const std::string &raw) {
    std::vector<Entry> out;
    std::string body = raw;
    // The BOM is stripped for parsing, but fileOffset must stay a real file
    // offset: writers insert the reply at that byte position. Counting from
    // the stripped body would land three bytes inside the header.
    size_t baseOffset = 0;
    if (body.size() >= 3 && static_cast<unsigned char>(body[0]) == 0xEF &&
        static_cast<unsigned char>(body[1]) == 0xBB &&
        static_cast<unsigned char>(body[2]) == 0xBF) {
        body.erase(0, 3);
        baseOffset = 3;
    }

    Entry cur;
    bool inEntry = false;
    auto flush = [&]() {
        if (inEntry && !cur.role.empty()) {
            // 块与块之间的空行会以尾部换行的形式并入内容，剥掉；条目内部的
            // 空行（用户消息里的空段落）必须原样保留。
            while (!cur.content.empty() &&
                   (cur.content.back() == '\n' || cur.content.back() == '\r'))
                cur.content.pop_back();
            if (!cur.content.empty()) out.push_back(cur);
        }
        cur = Entry();
        inEntry = false;
    };

    size_t pos = 0;
    while (pos <= body.size()) {
        size_t eol = body.find('\n', pos);
        std::string line = body.substr(
            pos, (eol == std::string::npos ? body.size() : eol) - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();

        bool isMarker = false;
        if (line.size() >= 2 && line[0] == '[') {
            size_t close = line.find(']');
            if (close != std::string::npos) {
                std::string tag = line.substr(1, close - 1);
                size_t sp = tag.find(' ');
                std::string role =
                    sp == std::string::npos ? tag : tag.substr(0, sp);
                if (role == "user" || role == "assistant") {
                    flush();
                    cur.role = role;
                    cur.time = sp == std::string::npos ? "" : tag.substr(sp + 1);
                    cur.fileOffset = pos + baseOffset;
                    inEntry = true;
                    isMarker = true;
                }
            }
        }
        if (isMarker) {
            const size_t afterMarker = eol == std::string::npos ? body.size() : eol + 1;
            if (detail::hasLengthHeader(body, afterMarker)) {
                size_t blockEnd = 0, contentStart = 0, contentLen = 0;
                if (detail::lengthBlockEnd(body, afterMarker, blockEnd,
                                           contentStart, contentLen)) {
                    cur.content = body.substr(contentStart, contentLen);
                    out.push_back(cur);
                    cur = Entry();
                    inEntry = false;
                    pos = blockEnd;
                    if (pos >= body.size()) break;
                    continue;
                }
                flush();   // half-written final block: drop the fragment
                break;
            }
        }
        if (!isMarker && inEntry) {
            if (!cur.content.empty()) cur.content += '\n';
            if (detail::escapedRoleMarkerLine(line))
                cur.content += line.substr(1);
            else
                cur.content += line;
        }
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    flush();
    return out;
}

} // namespace ai_chat_log
