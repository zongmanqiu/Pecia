// McpServer.cpp - see McpServer.h.
#include "McpServer.h"
#include "McpJson.h"

#include "core/HostOps.h"
#include "core/OpLog.h"   // callback-boundary catch-all logs here (red line 6)

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <io.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <list>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <shellapi.h>   // CommandLineToArgvW
#endif

namespace mcp {
namespace {

const char *const kSupportedVersions[] = {
    "2025-03-26", "2025-06-18", "2025-11-25"
};
const char *const kLatestVersion = "2025-11-25";

bool isSupportedVersion(const std::string &v)
{
    for (const char *s : kSupportedVersions) if (v == s) return true;
    return false;
}

// ---------------------------------------------------------------------------
// framing
// ---------------------------------------------------------------------------

// Binary-safe stdout write: the CRT is forced to O_BINARY at loop entry,
// and we still write via WriteFile so no layer may translate \n -> \r\n
// inside a protocol frame (measured requirement, g5 checklist item 5).
// The payload is written in chunks: a size_t narrowed to a DWORD would
// truncate a frame larger than 4 GiB mid-JSON.
// V-38: runStdioLoop redirects CRT fd 1 to NUL so Lua's io.write cannot
// pollute the protocol stream. _dup2 also updates GetStdHandle(STD_OUTPUT_
// HANDLE), so writeFrame must keep the original handle saved beforehand.
#if defined(_WIN32)
static HANDLE g_mcpProtocolOut = nullptr;
static int g_mcpProtocolFd = -1;   // dup of CRT fd 1 before redirecting to NUL
#endif

void writeFrame(const std::string &payload)
{
#if defined(_WIN32)
    // V-38: a GUI-subsystem process may have a valid CRT stdout (fwrite path)
    // but no Win32 STD_OUTPUT_HANDLE. Prefer the saved CRT fd so the protocol
    // stream survives the fd 1 -> NUL redirect.
    if (g_mcpProtocolFd >= 0) {
        const char *p = payload.data();
        size_t done = 0;
        while (done < payload.size()) {
            size_t want = payload.size() - done;
            if (want > (size_t)(1u << 20)) want = (size_t)(1u << 20);   // 1 MiB per write
            const int n = _write(g_mcpProtocolFd, p + done,
                                 static_cast<unsigned int>(want));
            if (n <= 0) break;
            done += (size_t)n;
        }
        return;
    }
    HANDLE h = g_mcpProtocolOut ? g_mcpProtocolOut
                                : GetStdHandle(STD_OUTPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        const char *p = payload.data();
        size_t done = 0;
        while (done < payload.size()) {
            size_t want = payload.size() - done;
            if (want > (size_t)(1u << 20)) want = (size_t)(1u << 20);   // 1 MiB per write
            DWORD written = 0;
            if (!WriteFile(h, p + done, (DWORD)want, &written, nullptr) || written == 0) break;
            done += (size_t)written;
        }
        return;
    }
#endif
    fwrite(payload.data(), 1, payload.size(), stdout);
    fflush(stdout);
}

// Chunk source for the line reader: reads up to want bytes into dst and
// returns how many it got (0 = EOF or error).
using ChunkSource = std::function<size_t(char *, size_t)>;

// Read one chunk from stdin. ReadFile on the stdin handle returns as soon
// as ANY byte is available (a pipe delivers partial reads), so the reader
// stays responsive; the CRT is only used when there is no usable handle.
size_t readStdinChunk(char *dst, size_t want)
{
#if defined(_WIN32)
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        DWORD got = 0;
        if (!ReadFile(h, dst, (DWORD)want, &got, nullptr)) return 0;
        return (size_t)got;
    }
#endif
    return std::fread(dst, 1, want, stdin);
}

// Buffered line reader: one read per chunk, scan for '\n', keep the rest in
// our own buffer. The old loop read ONE BYTE PER SYSCALL (~1.3 MB/s
// measured: a 1 MiB frame cost ~0.8 s of pure read time) and could not tell
// "line too long" from EOF, so a hostile frame closed the whole endpoint.
class LineReader {
public:
    enum class Status { Line, Oversized, Eof };

    explicit LineReader(ChunkSource src) : src_(std::move(src)) {}

    // Diagnostic for the selftest: retained buffer size, must stay bounded
    // even while discarding an endless newline-free stream.
    size_t bufferedBytes() const { return buf_.size(); }

    Status next(std::string &line)
    {
        line.clear();
        for (;;) {
            const size_t nl = buf_.find('\n', pos_);
            if (nl != std::string::npos) {
                // The line ends inside the buffer. Its length is what we
                // have collected PLUS the tail up to the newline - check it
                // before accepting it, or a frame that crosses the limit in
                // the very chunk that carries its newline would slip through.
                if (line.size() + (nl - pos_) > kMaxLineLen) {
                    pos_ = nl + 1;
                    compact();
                    return Status::Oversized;
                }
                line.append(buf_, pos_, nl - pos_);
                pos_ = nl + 1;
                compact();
                stripInitialBom(line);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;   // skip blank lines
                return Status::Line;
            }
            // No newline in the buffer yet: take it all, then refill.
            line.append(buf_, pos_, buf_.size() - pos_);
            pos_ = buf_.size();
            if (line.size() > kMaxLineLen) {
                // Too long: swallow the rest of the line so its tail is not
                // read as the next request. The endpoint stays OPEN - an
                // oversized frame is a parse error (-32700), not a hangup.
                discardToNewline();
                return Status::Oversized;
            }
            if (!refill()) {
                // EOF: a last line without a newline is still a line.
                if (line.empty()) return Status::Eof;
                stripInitialBom(line);
                if (line.back() == '\r') line.pop_back();
                return Status::Line;
            }
        }
    }

private:
    ChunkSource src_;
    std::string buf_;
    size_t pos_ = 0;
    bool eof_ = false;
    bool firstLine_ = true;

    // PowerShell 5.1's Process.StandardInput writes a UTF-8 BOM before the
    // first frame; JSON-RPC over stdio has no transport envelope, so a client
    // may legitimately prefix the first line with EF BB BF. Drop it once so
    // the JSON parser sees the leading '{'. No valid request starts with this
    // byte sequence, so this cannot mask a malformed frame.
    void stripInitialBom(std::string &line)
    {
        if (!firstLine_) return;
        if (line.size() >= 3 &&
            (unsigned char)line[0] == 0xEF &&
            (unsigned char)line[1] == 0xBB &&
            (unsigned char)line[2] == 0xBF) {
            line.erase(0, 3);
            firstLine_ = false;
        }
    }

    bool refill()
    {
        if (eof_) return false;
        // Reclaim the consumed prefix BEFORE appending. discardToNewline()
        // advances pos_ to the end on every pass with no newline; without
        // this compact the buffer grows 64 KiB per read forever, so a peer
        // streaming endless newline-free bytes could OOM the endpoint even
        // though the line was already declared oversized.
        compact();
        char chunk[64 * 1024];
        const size_t got = src_(chunk, sizeof(chunk));
        if (got == 0) { eof_ = true; return false; }
        buf_.append(chunk, got);
        return true;
    }

    void compact()
    {
        if (pos_ == 0) return;
        buf_.erase(0, pos_);
        pos_ = 0;
    }

    // Drop bytes until the next newline (or EOF).
    void discardToNewline()
    {
        for (;;) {
            const size_t nl = buf_.find('\n', pos_);
            if (nl != std::string::npos) { pos_ = nl + 1; compact(); return; }
            pos_ = buf_.size();
            if (!refill()) return;
        }
    }
};

// ---------------------------------------------------------------------------
// message handling
// ---------------------------------------------------------------------------

std::string resultObj(const std::string &idJson, const std::string &resultJson)
{
    return "{\"jsonrpc\":\"2.0\",\"id\":" + idJson + ",\"result\":" + resultJson + "}";
}

std::string errorObj(const std::string &idJson, int code, const std::string &msg)
{
    OpValue m = OpValue::makeMap();
    m.set("code", OpValue::makeInt(code));
    m.set("message", OpValue::makeStr(sanitizeText(msg)));
    return "{\"jsonrpc\":\"2.0\",\"id\":" + idJson + ",\"error\":" + jsonEncode(m) + "}";
}

// id text for echoing back: numbers print bare, strings quoted, absent -> null
std::string idJsonOf(const OpValue &msg)
{
    const OpValue *id = msg.find("id");
    if (!id) return "null";
    if (id->kind() == OpValue::Kind::Int) {
        char buf[24];
        std::snprintf(buf, sizeof(buf), "%lld", id->getInt());
        return buf;
    }
    if (id->kind() == OpValue::Kind::Str) return jsonEncode(*id);
    return "null";   // floats/objects/arrays as ids are invalid (see idKindOf)
}

// Request ids. JSON-RPC 2.0 would also allow NULL, but MCP does not: the
// project's own checklist (g5 A2#9, item 4) says "请求 id MUST NOT 为 null;
// id 为 null 或非字符串/数字 → 按无效请求处理". So only a string or an
// integer id is valid here; a bool / null / map / list id makes the whole
// message an Invalid Request (-32600).
enum class IdKind { Absent, Valid, Invalid };

IdKind idKindOf(const OpValue &msg)
{
    const OpValue *id = msg.find("id");
    if (!id) return IdKind::Absent;
    if (id->kind() == OpValue::Kind::Int || id->kind() == OpValue::Kind::Str)
        return IdKind::Valid;
    return IdKind::Invalid;
}

// The registry marks its internal failures with an "internal:" prefix
// (core/HostOps.h). Those are NOT tool-level failures: the dispatch could
// not complete (UI thread timeout) or the handler blew up.
bool isInternalFailure(const std::string &err)
{
    return err.compare(0, 9, "internal:") == 0;
}

// tools/list projection: registry snapshot -> ordered tool descriptors.
// inputSchema types come from the declared OpArg.type strings only; the
// schema emitted here IS the registry (m020 single-source rule).
std::string buildToolsList()
{
    OpValue arr = OpValue::makeList();
    for (const OpDef *def : HostRegistry::instance().snapshot()) {
        OpValue props = OpValue::makeMap();
        OpValue required = OpValue::makeList();
        for (const OpArg &a : def->args) {
            std::string t(a.type ? a.type : "");
            bool optional = !t.empty() && t.back() == '?';
            // An arg with no declared type is a registration slip, but the
            // registry still REQUIRES it (core/HostOps.cpp validates every
            // declared arg). Dropping it from the schema would leave the
            // tool uncallable - the client would not send it and the call
            // would die with bad_arg. Declaring it as a string keeps the
            // schema and the registry in agreement.
            std::string base = optional ? t.substr(0, t.size() - 1) : t;
            const char *jt = "string";
            if (base == "int") jt = "integer";
            else if (base == "bool") jt = "boolean";
            else if (base == "list") jt = "array";
            else if (base == "map") jt = "object";

            OpValue ps = OpValue::makeMap();
            ps.set("type", OpValue::makeStr(jt));
            ps.set("description", OpValue::makeStr(a.description ? a.description : ""));
            props.set(a.name, std::move(ps));
            if (!optional) required.push(OpValue::makeStr(a.name));
        }
        OpValue schema = OpValue::makeMap();
        schema.set("type", OpValue::makeStr("object"));
        schema.set("properties", std::move(props));
        // always an ARRAY, even empty: some clients choke on {} or null
        schema.set("required", std::move(required));

        OpValue tool = OpValue::makeMap();
        tool.set("name", OpValue::makeStr(def->name));
        tool.set("description", OpValue::makeStr(def->description));
        tool.set("inputSchema", std::move(schema));
        // annotations from perm bits (g5/unreal-mcp pattern): read ops are
        // safe to advertise as readOnlyHint
        if (def->perm == OpPerm::Read) {
            OpValue ann = OpValue::makeMap();
            ann.set("readOnlyHint", OpValue::makeBool(true));
            tool.set("annotations", std::move(ann));
        }
        arr.push(std::move(tool));
    }
    OpValue out = OpValue::makeMap();
    out.set("tools", std::move(arr));
    return jsonEncode(out);
}

struct PendingCancel {
    std::string id;
    HostRegistry::TicketPtr ticket;
};

// 活跃请求登记带代次号：同一 id 的请求会先后复用同一键（客户端重发、
// 队列拒绝重试），按 id 无条件删除会把"迟到的清理"误落在同 id 新请求
// 的登记上 —— 新请求的取消通知从此落空。清理必须按代次匹配。
struct ActiveRequest {
    std::string id;
    unsigned long long gen = 0;
};

std::list<PendingCancel> g_pendingCancels;
std::list<std::string> g_earlyCancels;
std::list<ActiveRequest> g_activeRequests;
unsigned long long g_cancelRegGen = 0;
std::mutex g_cancelMutex;

bool containsId(const std::list<std::string> &ids, const std::string &id)
{
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

std::list<ActiveRequest>::iterator findActiveId(const std::string &id)
{
    return std::find_if(g_activeRequests.begin(), g_activeRequests.end(),
        [&](const ActiveRequest &entry) { return entry.id == id; });
}

void eraseId(std::list<std::string> &ids, const std::string &id)
{
    ids.erase(std::remove(ids.begin(), ids.end(), id), ids.end());
}

void addEarlyCancel(const std::string &id)
{
    if (containsId(g_earlyCancels, id)) return;
    g_earlyCancels.push_back(id);
}

// 登记请求到取消表，返回该登记的代次号。id 已有登记时不新建，返回现有
// 代次号，*created 置 false —— 调用方不是登记的所有者，队列拒绝路径
// 不得按这个代次号清理（那会删掉早先排队请求的登记）。
unsigned long long beginRequestCancellation(const std::string &idJson, bool *created)
{
    if (created) *created = false;
    if (idJson == "null") return 0;
    HostRegistry::TicketPtr staleTicket;
    unsigned long long gen = 0;
    {
        std::lock_guard<std::mutex> lock(g_cancelMutex);
        auto it = findActiveId(idJson);
        if (it == g_activeRequests.end()) {
            gen = ++g_cancelRegGen;
            g_activeRequests.push_back({idJson, gen});
            eraseId(g_earlyCancels, idJson);
            auto pc = std::find_if(g_pendingCancels.begin(), g_pendingCancels.end(),
                [&](const PendingCancel &entry) { return entry.id == idJson; });
            if (pc != g_pendingCancels.end()) {
                staleTicket = pc->ticket;
                g_pendingCancels.erase(pc);
            }
            if (created) *created = true;
        } else {
            gen = it->gen;
        }
    }
    if (staleTicket) {
        const bool cancelled = HostRegistry::instance().cancel(staleTicket);
        opLog("mcp: reused request id: previous queued operation %s",
              cancelled ? "cancelled" : "already running or completed");
    }
    return gen;
}

// 按代次清理：只有当前登记仍是同一代次（还是这次请求自己的登记）才删除，
// 并只在这种删除发生时连带丢弃早取消表 —— 同 id 新请求的登记和取消通知
// 都不能被一次迟到的 finish 波及。
void finishRequestCancellation(const std::string &idJson, unsigned long long gen)
{
    if (idJson == "null" || gen == 0) return;
    std::lock_guard<std::mutex> lock(g_cancelMutex);
    const auto it = findActiveId(idJson);
    const bool removed = it != g_activeRequests.end() && it->gen == gen;
    if (removed) g_activeRequests.erase(it);
    if (removed) eraseId(g_earlyCancels, idJson);
}

std::string requestIdJsonFromLine(const std::string &line, bool *silent = nullptr)
{
    if (silent) *silent = false;
    OpValue msg;
    std::string err;
    if (!jsonParse(line, msg, err) || !msg.isMap()) return "null";
    if (!msg.find("method") && (msg.find("result") || msg.find("error"))) {
        if (silent) *silent = true;
        return "null";
    }
    if (!msg.find("id")) {
        if (silent) *silent = true;
        return "null";
    }
    if (idKindOf(msg) == IdKind::Valid) return idJsonOf(msg);
    return "null";
}

bool consumeEarlyCancel(const std::string &idJson)
{
    if (idJson == "null") return false;
    std::lock_guard<std::mutex> lock(g_cancelMutex);
    auto it = std::find(g_earlyCancels.begin(), g_earlyCancels.end(), idJson);
    if (it == g_earlyCancels.end()) return false;
    g_earlyCancels.erase(it);
    return true;
}

class RequestCancellationScope {
public:
    explicit RequestCancellationScope(std::string id) : id_(std::move(id)) {
        gen_ = beginRequestCancellation(id_, nullptr);
    }
    ~RequestCancellationScope() { finishRequestCancellation(id_, gen_); }
    bool takeCancellation() { return consumeEarlyCancel(id_); }
private:
    std::string id_;
    unsigned long long gen_ = 0;
};

void rememberTimedOutTicket(const std::string &idJson, const HostRegistry::TicketPtr &ticket)
{
    if (idJson == "null" || !ticket) return;
    bool cancelNow = false;
    HostRegistry::TicketPtr evictedTicket;
    {
        std::lock_guard<std::mutex> lock(g_cancelMutex);
        cancelNow = containsId(g_earlyCancels, idJson);
        eraseId(g_earlyCancels, idJson);
        if (!cancelNow) {
            g_pendingCancels.erase(std::remove_if(g_pendingCancels.begin(), g_pendingCancels.end(),
                [&](const PendingCancel &entry) { return entry.id == idJson; }), g_pendingCancels.end());
            g_pendingCancels.push_back({idJson, ticket});
            if (g_pendingCancels.size() > 64) {
                evictedTicket = std::move(g_pendingCancels.front().ticket);
                g_pendingCancels.pop_front();
            }
        }
    }
    if (cancelNow) {
        const bool cancelled = HostRegistry::instance().cancel(ticket);
        opLog("mcp: timed-out request cancellation: %s",
              cancelled ? "queued operation cancelled"
                        : "operation already running or completed; it may still be applied");
    }
    if (evictedTicket) {
        const bool cancelled = HostRegistry::instance().cancel(evictedTicket);
        opLog("mcp: cancelled oldest pending operation: %s",
              cancelled ? "queued operation cancelled"
                        : "operation already running or completed; it may still be applied");
    }
}

void cancelTimedOutTicket(const OpValue *requestId)
{
    if (!requestId || (requestId->kind() != OpValue::Kind::Int &&
                       requestId->kind() != OpValue::Kind::Str)) return;
    OpValue id = OpValue::makeMap();
    id.set("id", *requestId);
    const std::string key = idJsonOf(id);
    HostRegistry::TicketPtr ticket;
    bool haveTicket = false;
    {
        std::lock_guard<std::mutex> lock(g_cancelMutex);
        auto it = std::find_if(g_pendingCancels.begin(), g_pendingCancels.end(),
            [&](const PendingCancel &entry) { return entry.id == key; });
        if (it != g_pendingCancels.end()) {
            ticket = it->ticket;
            g_pendingCancels.erase(it);
            haveTicket = true;
        } else if (findActiveId(key) != g_activeRequests.end()) {
            addEarlyCancel(key);
        }
    }
    if (!haveTicket) return;
    const bool cancelled = HostRegistry::instance().cancel(ticket);
    opLog("mcp: cancellation notification: %s",
          cancelled ? "queued operation cancelled"
                    : "operation already running or completed; it may still be applied");
}

// JSON-RPC-level call: args map already validated by caller of dispatch.
std::string handleToolsCall(const OpValue &req, const std::string &idJson,
                            std::string *toolNameOut = nullptr)
{
    const OpValue *params = req.find("params");
    const OpValue *nameV = params ? params->find("name") : nullptr;
    if (!nameV || nameV->kind() != OpValue::Kind::Str)
        return errorObj(idJson, -32602, "params.name missing");
    const std::string tool = nameV->getString();
    if (toolNameOut) *toolNameOut = tool;

    const OpDef *def = HostRegistry::instance().find(tool);
    if (!def)
        return errorObj(idJson, -32602, "unknown tool: " + tool);

    // arguments: object (or absent) -> OpValue map; wrong shape = -32602
    std::map<std::string, OpValue> args;
    if (const OpValue *a = params->find("arguments")) {
        if (!a->isMap())
            return errorObj(idJson, -32602, "arguments must be an object");
        for (const auto &kv : a->map()) {
            const OpValue &v = kv.second;
            switch (v.kind()) {
            case OpValue::Kind::Null:
                break;   // null == not provided: registry defaults apply
            case OpValue::Kind::Int:
            case OpValue::Kind::Bool:
            case OpValue::Kind::Str:
            case OpValue::Kind::List:
            case OpValue::Kind::Map:
                args[kv.first] = v;
                break;
            default:
                return errorObj(idJson, -32602, "argument has unsupported JSON type");
            }
        }
    }

    if (consumeEarlyCancel(idJson)) return "";

    HostRegistry::TicketPtr ticket;
    OpOutcome o = HostRegistry::instance().dispatch(tool, args, &ticket);

    if (!o.ok && isInternalFailure(o.err)) {
        if (o.err == "internal: ui thread timeout")
            rememberTimedOutTicket(idJson, ticket);
        // An internal failure is NOT a tool-level failure: the dispatch
        // could not complete (UI thread timeout) or the handler blew up.
        // The registry cannot take back what already ran - a timed-out
        // packet is still queued and DOES land later - so the honest answer
        // is a JSON-RPC internal error. An isError result would promise
        // "nothing was applied" (docs/MCP接入.md) and invite a retry that
        // applies the edit twice.
        return errorObj(idJson, -32603,
                        o.err + " - the operation may still be applied later; "
                                "do not retry blindly, read the document state first");
    }

    OpValue res = OpValue::makeMap();
    OpValue content = OpValue::makeList();
    if (o.ok) {
        std::string text;
        if (o.value.kind() == OpValue::Kind::Str) text = o.value.getString();
        else text = jsonEncode(o.value);
        OpValue item = OpValue::makeMap();
        item.set("type", OpValue::makeStr("text"));
        item.set("text", OpValue::makeStr(std::move(text)));
        content.push(std::move(item));
        res.set("content", std::move(content));
        res.set("isError", OpValue::makeBool(false));
    } else {
        // SEP-1303: tool-level failures are results, not JSON-RPC errors.
        // These really changed nothing: fix the arguments and call again.
        OpValue item = OpValue::makeMap();
        item.set("type", OpValue::makeStr("text"));
        item.set("text", OpValue::makeStr(sanitizeText(o.err)));
        content.push(std::move(item));
        res.set("content", std::move(content));
        res.set("isError", OpValue::makeBool(true));
    }
    return resultObj(idJson, jsonEncode(res));
}

// returns a frame to send, or "" for silence (notifications / drops).
// idOut (optional) receives the id to echo on an internal error frame: an
// exception escaping here must still answer the request it came from.
std::string handleLine(const std::string &line, std::string *idOut = nullptr)
{
    if (idOut) *idOut = "null";
    OpValue msg;
    std::string perr;
    if (!jsonParse(line, msg, perr)) {
        // -32700 with null id; connection stays open (g5 checklist)
        return errorObj("null", -32700, "parse error: " + perr);
    }
    if (!msg.isMap()) return errorObj("null", -32600, "request must be an object");

    // A frame with result/error and no method is a RESPONSE to something the
    // server asked the peer. JSON-RPC forbids answering a response, even if
    // its id has a type we would otherwise call invalid - so recognize the
    // response BEFORE the id validation below.
    if (!msg.find("method") && (msg.find("result") || msg.find("error"))) return "";

    const IdKind idk = idKindOf(msg);
    if (idk == IdKind::Invalid) {
        // An id of a type JSON-RPC does not allow makes the whole message
        // an Invalid Request. Answered with a null id - there is no id to
        // correlate, which is the shape the spec prescribes.
        return errorObj("null", -32600, "invalid request: id must be a string or an integer");
    }
    const std::string idJson = (idk == IdKind::Valid) ? idJsonOf(msg) : std::string("null");
    if (idOut) *idOut = idJson;
    RequestCancellationScope requestCancellation(idJson);
    if (requestCancellation.takeCancellation()) return "";

    // A frame WITHOUT an id is a NOTIFICATION: consumed, never answered.
    // Every method below honours that rule, so a notification can never be
    // mistaken for a dropped request.
    const bool notif = (idk == IdKind::Absent);

    // "jsonrpc" must be exactly "2.0" (JSON-RPC 2.0 request shape).
    const OpValue *jv = msg.find("jsonrpc");
    if (!jv || jv->kind() != OpValue::Kind::Str || jv->getString() != "2.0")
        return notif ? "" : errorObj(idJson, -32600, "invalid request: \"jsonrpc\" must be \"2.0\"");

    const OpValue *methodV = msg.find("method");
    // Responses were recognized before id validation and returned already.
    if (!methodV)
        return notif ? "" : errorObj(idJson, -32600, "invalid request: missing method");
    if (methodV->kind() != OpValue::Kind::Str)
        return notif ? "" : errorObj(idJson, -32600, "invalid request: method must be a string");
    const std::string method = methodV->getString();

    if (method == "initialize") {
        if (notif) return "";   // notification rule: consumed, never answered
        const OpValue *params = msg.find("params");
        const OpValue *pv = params ? params->find("protocolVersion") : nullptr;
        std::string version = (pv && pv->kind() == OpValue::Kind::Str)
                                  ? pv->getString() : std::string();
        if (!isSupportedVersion(version)) version = kLatestVersion;   // never an error

        OpValue si = OpValue::makeMap();
        si.set("name", OpValue::makeStr("pecia"));
        // One source for the version the client sees: PECIA_VERSION comes from
        // project(Pecia VERSION ...) in CMakeLists, the same macro the About
        // page and the updater use. A literal here reported 1.1.3 after the
        // tree moved to 1.2.0.
        si.set("version", OpValue::makeStr(PECIA_VERSION));
        OpValue caps = OpValue::makeMap();
        OpValue toolsCap = OpValue::makeMap();
        caps.set("tools", std::move(toolsCap));
        OpValue res = OpValue::makeMap();
        res.set("protocolVersion", OpValue::makeStr(version));
        res.set("capabilities", std::move(caps));
        res.set("serverInfo", std::move(si));
        // closed-loop instructions live in the protocol itself, not in the
        // user's prompt discipline (ahkdeck m159 lesson)
        res.set("instructions", OpValue::makeStr(
            "Pecia markdown editor host tools. Read doc.api('lua_api.txt') "
            "before writing scripts. Loop: read -> doc.apply_edit or write a "
            "script then lua.validate then lua.run/script.run -> verify with "
            "doc.get_text/doc.info. lua.run executes on a scratch copy, so an "
            "erroring run does not commit scratch edits; pecia.doc_* direct host "
            "writes already applied stay applied (applied=true even on error); "
            "it returns {verdict,output,result,"
            "error,line,truncated,applied}. Runs are headless by default: win:* "
            "dialogs are captured into output instead of blocking, and a "
            "runaway loop is cut off as a timeout error. Buffer-writing and exec "
            "tools fail with perm_denied while the active document is preview-locked; "
            "doc.save remains available unless the document is read-only. Never retry "
            "perm_denied without changing the lock state. Tool failures come back as isError "
            "results - fix the arguments and call again; nothing was applied on "
            "isError. A JSON-RPC error (-32603) means the host itself failed: "
            "the operation may still be applied later, so read the document "
            "state before retrying."));
        return resultObj(idJson, jsonEncode(res));
    }

    if (method == "ping") return notif ? "" : resultObj(idJson, "{}");
    if (method == "notifications/initialized") {
        if (notif) return "";
        return errorObj(idJson, -32601, "method not found: " + method);
    }
    if (method == "notifications/cancelled") {
        if (notif) {
            const OpValue *params = msg.find("params");
            cancelTimedOutTicket(params ? params->find("requestId") : nullptr);
            return "";
        }
        return errorObj(idJson, -32601, "method not found: " + method);
    }
    if (method == "tools/list") return notif ? "" : resultObj(idJson, buildToolsList());
    if (method == "tools/call") {
        if (notif) {
            // Audit P2-17: a tool call without an id has no response channel
            // and must not execute writes (doc.apply_edit/console.set).
            // Protocol notifications remain consumed and unanswered.
            return "";
        }
        std::string tool;
        const auto started = std::chrono::steady_clock::now();
        std::string frame = handleToolsCall(msg, idJson, &tool);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started).count();
        // Metadata only: never log the request frame, arguments, result text,
        // or the response frame. Those can contain document/console bodies.
        std::string safeTool;
        safeTool.reserve(tool.size());
        for (unsigned char c : tool) {
            const bool allowed = isalnum(c) || c == '.' || c == '_' || c == '-';
            safeTool += allowed ? (char)c : '?';
        }
        if (safeTool.size() > 80) safeTool.resize(80);
        opLog("mcp: tool=%s response_bytes=%zu elapsed_ms=%lld",
              safeTool.empty() ? "(invalid)" : safeTool.c_str(), frame.size(),
              (long long)elapsedMs);
        return frame;
    }

    if (notif) return "";   // unknown notifications are silently consumed
    return errorObj(idJson, -32601, "method not found: " + method);
}

bool isCancellationNotification(const std::string &line)
{
    OpValue msg;
    std::string err;
    if (!jsonParse(line, msg, err) || !msg.isMap() || msg.find("id")) return false;
    const OpValue *method = msg.find("method");
    return method && method->kind() == OpValue::Kind::Str &&
           method->getString() == "notifications/cancelled";
}

class StdioDispatcher {
public:
    using Sink = std::function<void(const std::string &)>;

    explicit StdioDispatcher(Sink sink)
        : sink_(sink ? std::move(sink) : Sink(writeFrame))
        , worker_([this] { run(); }) {}

    ~StdioDispatcher()
    {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) worker_.join();
    }

    void submit(std::string line, bool oversized = false)
    {
        if (!oversized && isCancellationNotification(line)) {
            try {
                handleLine(line);
            } catch (const std::exception &e) {
                opLog("mcp: cancellation dropped: %s", e.what());
            } catch (...) {
                opLog("mcp: cancellation dropped: unknown exception");
            }
            return;
        }
        std::string idJson = "null";
        bool silent = false;
        unsigned long long regGen = 0;
        bool created = false;
        if (!oversized) idJson = requestIdJsonFromLine(line, &silent);
        if (!oversized) regGen = beginRequestCancellation(idJson, &created);
        bool rejected = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (jobs_.size() >= kMaxQueuedJobs) {
                rejected = true;
            } else {
                jobs_.push_back({std::move(line), oversized,
                                 created ? idJson : std::string(),
                                 created ? regGen : 0});
            }
        }
        if (rejected) {
            if (created) finishRequestCancellation(idJson, regGen);
            if (silent) return;
            std::string frame = errorObj(idJson, -32000, "server busy: request queue is full");
            try {
                emit(frame);
            } catch (...) {
                opLog("mcp: queue rejection write failed");
            }
            return;
        }
        cv_.notify_one();
    }

    void wait()
    {
        std::unique_lock<std::mutex> lock(mutex_);
        idleCv_.wait(lock, [&] { return jobs_.empty() && !busy_; });
    }

private:
    static constexpr std::size_t kMaxQueuedJobs = 256;

    struct Job {
        std::string line;
        bool oversized = false;
        // submit 时创建的取消登记（gen != 0 表示本 job 拥有它）。worker 的
        // 异常兜底只允许清理自己创建的登记：按代次匹配，迟到的兜底清理
        // 落不到同 id 新请求的登记上。
        std::string regId;
        unsigned long long regGen = 0;
    };

    void emit(const std::string &frame)
    {
        if (frame.empty()) return;
        std::string wire = frame;
        wire += '\n';
        std::lock_guard<std::mutex> lock(sinkMutex_);
        sink_(wire);
    }

    void run()
    {
        for (;;) {
            Job job;
            std::string idJson = "null";
            try {
                {
                    std::unique_lock<std::mutex> lock(mutex_);
                    cv_.wait(lock, [&] { return stop_ || !jobs_.empty(); });
                    if (jobs_.empty() && stop_) break;
                    job = std::move(jobs_.front());
                    jobs_.pop_front();
                    busy_ = true;
                }

                std::string frame;
                if (job.oversized) {
                    frame = errorObj("null", -32700,
                                     "parse error: request line exceeds the 1 MiB limit");
                } else {
                    idJson = requestIdJsonFromLine(job.line);
                    frame = handleLine(job.line, &idJson);
                }
                emit(frame);
            } catch (const std::exception &e) {
                opLog("mcp: request dropped: %s", e.what());
                finishRequestCancellation(job.regId, job.regGen);
                try {
                    emit(errorObj(idJson, -32603, "internal error"));
                } catch (...) {
                    opLog("mcp: error response write failed");
                }
            } catch (...) {
                opLog("mcp: request dropped: unknown exception");
                finishRequestCancellation(job.regId, job.regGen);
                try {
                    emit(errorObj(idJson, -32603, "internal error"));
                } catch (...) {
                    opLog("mcp: error response write failed");
                }
            }

            {
                std::lock_guard<std::mutex> lock(mutex_);
                busy_ = false;
                if (jobs_.empty()) idleCv_.notify_all();
            }
        }
    }

    Sink sink_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::condition_variable idleCv_;
    std::mutex sinkMutex_;
    std::deque<Job> jobs_;
    bool busy_ = false;
    bool stop_ = false;
    std::thread worker_;
};

// ---------------------------------------------------------------------------
// selftest fixtures (must mirror, not re-implement, production paths)
// ---------------------------------------------------------------------------

struct Nail { std::string line; const char *mustContain; };

int runFixtureRound()
{
    // fixture registry: dispatch runs same-thread (no executor installed)
    HostRegistry &reg = HostRegistry::instance();
    reg.add({"echo", "echo back", {{"text", "string", "t"},
                                   {"times", "int?", "repeat count"}},
             OpPerm::Read,
             [](const std::map<std::string, OpValue> &a) -> OpOutcome {
        long long n = a.count("times") ? a.at("times").getInt() : 1;
        if (n < 1 || n > 10) return OpOutcome::fail("bad_arg: times out of range");
        std::string s;
        for (long long i = 0; i < n; ++i) s += a.at("text").getString();
        return OpOutcome::success(OpValue::makeStr(std::move(s)));
    }});
    reg.add({"locked", "write op", {}, OpPerm::Write,
             [](const std::map<std::string, OpValue> &) -> OpOutcome {
        return OpOutcome::success(OpValue::makeBool(true));
    }});
    // an op that fails the way a timed-out dispatch fails: the registry
    // marks those with an "internal:" prefix and the packet may still land
    reg.add({"boom", "internal failure", {}, OpPerm::Read,
             [](const std::map<std::string, OpValue> &) -> OpOutcome {
        return OpOutcome::fail("internal: ui thread timeout");
    }});

    static const Nail kGolden[] = {
        // version negotiation: unknown version tolerated, newest returned
        {R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"1999-01-01","capabilities":{}}})",
         "\"protocolVersion\":\"2025-11-25\""},
        // notifications: silence
        {R"({"jsonrpc":"2.0","method":"notifications/initialized"})", ""},
        // ping three-line
        {R"({"jsonrpc":"2.0","id":2,"method":"ping"})", "\"result\":{}"},
        // tools/list reflects registry with deterministic order and []-arrays
        {R"({"jsonrpc":"2.0","id":3,"method":"tools/list"})",
         "\"required\":[\"text\"]"},
        // unknown method -> -32601
        {R"({"jsonrpc":"2.0","id":4,"method":"resources/list"})", "\"code\":-32601"},
        // unknown tool -> -32602 (protocol shape), NOT isError
        {R"({"jsonrpc":"2.0","id":5,"method":"tools/call","params":{"name":"nope"}})",
         "\"code\":-32602"},
        // happy call: map result text
        {R"({"jsonrpc":"2.0","id":6,"method":"tools/call","params":{"name":"echo","arguments":{"text":"ab","times":2}}})",
         "\"text\":\"abab\""},
        // tool semantic failure -> isError:true result, not JSON-RPC error
        {R"({"jsonrpc":"2.0","id":7,"method":"tools/call","params":{"name":"echo","arguments":{"text":"x","times":99}}})",
         "\"isError\":true"},
        // perm gate: no gate installed -> deny (fail-safe), tool-level
        {R"({"jsonrpc":"2.0","id":8,"method":"tools/call","params":{"name":"locked","arguments":{}}})",
         "perm_denied"},
        // bad arguments shape -> -32602
        {R"({"jsonrpc":"2.0","id":9,"method":"tools/call","params":{"name":"echo","arguments":42}})",
         "\"code\":-32602"},
        // parse error: -32700, connection alive
        {"{oops", "\"code\":-32700"},
        // raw invalid UTF-8 inside a JSON string must be a parse error,
        // not written verbatim into a document by doc.apply_edit
        {std::string("{\"jsonrpc\":\"2.0\",\"id\":21,\"method\":\"tools/call\","
                     "\"params\":{\"name\":\"echo\",\"arguments\":{\"text\":\"a")
            + "\xFF\xFE" + "b\"}}}", "\"code\":-32700"},
        {std::string("{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"ping\",\"x\":\"a") + char(3) + "b\"}",
         "\"code\":-32700"},
        // lone id without method (response-shaped junk with id) -> -32600
        {R"({"jsonrpc":"2.0","id":11})", "\"code\":-32600"},
        // float anywhere (incl. id position) is outside our int64 JSON
        // contract: the whole line is a parse error, connection survives
        {R"({"jsonrpc":"2.0","id":1.5,"method":"ping"})", "\"code\":-32700"},
        // every method is notification-safe: consumed, never answered.
        // tools/call is additionally NOT executed without an id (P2-17).
        {R"({"jsonrpc":"2.0","method":"initialize","params":{"protocolVersion":"2025-11-25"}})", ""},
        {R"({"jsonrpc":"2.0","method":"ping"})", ""},
        {R"({"jsonrpc":"2.0","method":"tools/list"})", ""},
        {R"({"jsonrpc":"2.0","method":"tools/call","params":{"name":"echo","arguments":{"text":"notification-secret"}}})", ""},
        // an id of a type JSON-RPC does not allow -> Invalid Request
        {R"({"jsonrpc":"2.0","id":true,"method":"ping"})", "\"code\":-32600"},
        {R"({"jsonrpc":"2.0","id":{"a":1},"method":"ping"})", "\"code\":-32600"},
        {R"({"jsonrpc":"2.0","id":[1],"method":"ping"})", "\"code\":-32600"},
        // a null id is NOT allowed either (MCP: id MUST NOT be null)
        {R"({"jsonrpc":"2.0","id":null,"method":"ping"})", "\"code\":-32600"},
        // a response-shaped message must NOT be answered
        {R"({"jsonrpc":"2.0","id":1,"result":{}})", ""},
        // the "jsonrpc" member is mandatory and must be exactly "2.0"
        {R"({"id":12,"method":"ping"})", "\"code\":-32600"},
        {R"({"jsonrpc":"1.0","id":13,"method":"ping"})", "\"code\":-32600"},
        // an internal failure is a JSON-RPC error, never isError
        {R"({"jsonrpc":"2.0","id":14,"method":"tools/call","params":{"name":"boom","arguments":{}}})",
         "\"code\":-32603"},
    };

    int fails = 0;
    for (const Nail &n : kGolden) {
        std::string got = handleLine(n.line);
        bool ok = n.mustContain[0] == '\0' ? got.empty()
                                           : got.find(n.mustContain) != std::string::npos;
        // pre-call ValidateJSON on our OWN outgoing frames (tsar lesson):
        if (!got.empty()) {
            OpValue check;
            std::string jerr;
            if (!jsonParse(got, check, jerr)) { ok = false; }
        }
        if (!ok) {
            ++fails;
            std::fprintf(stderr, "FAIL selftest golden: %s\n  want [%s]\n  got  [%s]\n",
                         n.line.c_str(), n.mustContain, got.c_str());
        }
    }

    // P2-17 behavior: a notification tools/call must not reach the registry.
    {
        static int notificationCalls = 0;
        OpDef probe;
        probe.name = "notification_probe";
        probe.description = "selftest only";
        probe.args = {};
        probe.perm = OpPerm::Read;
        probe.handler = [](const std::map<std::string, OpValue>&) {
            ++notificationCalls;
            return OpOutcome::success(OpValue::makeBool(true));
        };
        void* const owner = &probe;
        HostRegistry::instance().add(probe, owner);
        const std::string notification =
            R"({"jsonrpc":"2.0","method":"tools/call","params":{"name":"notification_probe","arguments":{}}})";
        if (!handleLine(notification).empty() || notificationCalls != 0) {
            ++fails;
            std::fprintf(stderr, "FAIL notification tools/call executed\n");
        }
        HostRegistry::instance().removeOwner(owner);
    }

    // serverInfo carries the build's own identity. This used to be a literal,
    // so the handshake kept announcing 1.1.3 after the tree moved to 1.2.0 -
    // the nail below is what makes that impossible to ship again.
    {
        const std::string got = handleLine(
            R"({"jsonrpc":"2.0","id":99,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{}}})");
        const std::string want = std::string("\"version\":\"") + PECIA_VERSION + "\"";
        if (got.find(want) == std::string::npos) {
            ++fails;
            std::fprintf(stderr, "FAIL serverInfo version: want [%s]\n  got  [%s]\n",
                         want.c_str(), got.c_str());
        }
    }

    // JSON layer nails
    {
        OpValue v;
        std::string e;
        if (jsonParse(R"({"a":1.5})", v, e)) { ++fails; std::fprintf(stderr, "FAIL floats accepted\n"); }
        if (jsonParse(R"({"a":1 }})", v, e)) { ++fails; std::fprintf(stderr, "FAIL trailing accepted\n"); }
        // JSON forbids leading zeros
        if (jsonParse(R"({"a":01})", v, e)) { ++fails; std::fprintf(stderr, "FAIL leading zero accepted\n"); }
        if (jsonParse(R"({"a":-01})", v, e)) { ++fails; std::fprintf(stderr, "FAIL negative leading zero accepted\n"); }
        if (!jsonParse(R"({"a":0})", v, e)) { ++fails; std::fprintf(stderr, "FAIL plain zero rejected\n"); }
    }
    {
        OpValue v; std::string e;
        // deep nesting rejected
        std::string deep(200, '[');
        if (jsonParse(deep, v, e)) { ++fails; std::fprintf(stderr, "FAIL depth accepted\n"); }
        // depth cap: kMaxDepth levels are legal, one more is not, and the
        // legal one survives the encoder untouched (no silent null rewrite)
        std::string ok32, no33;
        for (int i = 0; i < kMaxDepth; ++i) ok32 += '[';
        for (int i = 0; i < kMaxDepth; ++i) ok32 += ']';
        for (int i = 0; i < kMaxDepth + 1; ++i) no33 += '[';
        for (int i = 0; i < kMaxDepth + 1; ++i) no33 += ']';
        OpValue d;
        if (!jsonParse(ok32, d, e)) {
            ++fails; std::fprintf(stderr, "FAIL depth %d rejected: %s\n", kMaxDepth, e.c_str());
        } else if (jsonEncode(d) != ok32) {
            ++fails; std::fprintf(stderr, "FAIL depth round trip corrupted\n");
        }
        if (jsonParse(no33, d, e)) { ++fails; std::fprintf(stderr, "FAIL depth %d accepted\n", kMaxDepth + 1); }
        // surrogate pair round trip: emoji survives as 4-byte UTF-8
        if (jsonParse("{\"s\":\"\\ud83d\\ude00\"}", v, e) && v.find("s")) {
            const std::string &s = v.find("s")->getString();
            if (s.size() != 4) { ++fails; std::fprintf(stderr, "FAIL surrogate len=%zu\n", s.size()); }
        } else { ++fails; std::fprintf(stderr, "FAIL surrogate parse\n"); }
        // encoder escapes NUL and control chars
        OpValue sv = OpValue::makeStr(std::string("a\0b\nc", 5));
        std::string enc = jsonEncode(sv);
        if (enc.find("\\u0000") == std::string::npos || enc.find("\\n") == std::string::npos) {
            ++fails; std::fprintf(stderr, "FAIL encode control escape: %s\n", enc.c_str());
        }
        // broken UTF-8 must not reach the peer: it is replaced, not passed through
        OpValue bad = OpValue::makeMap();
        bad.set("s", OpValue::makeStr(std::string("a\xFF\xFE" "b", 4)));
        const std::string badEnc = jsonEncode(bad);
        OpValue back; std::string berr;
        if (!jsonParse(badEnc, back, berr)) {
            ++fails; std::fprintf(stderr, "FAIL invalid utf-8 frame: %s\n", berr.c_str());
        } else if (back.find("s") && back.find("s")->getString().size() != 8) {
            ++fails; std::fprintf(stderr, "FAIL invalid utf-8 not replaced\n");
        }
        // raw invalid UTF-8 on the wire must be rejected by parseString
        const char *const kBadUtf8[] = {
            "{\"s\":\"a\xFF\xFE\"}",
            "{\"s\":\"\xC0\xAF\"}",
            "{\"s\":\"\x80\"}",
            "{\"s\":\"\xED\xA0\x80\"}",
            "{\"s\":\"\xE0\x80\xAF\"}",
            "{\"s\":\"\xF4\x90\x80\x80\"}",
            "{\"s\":\"\xE4\xB8\"}"
        };
        for (const char *raw : kBadUtf8) {
            if (jsonParse(raw, v, e)) {
                ++fails; std::fprintf(stderr, "FAIL raw invalid utf-8 accepted\n");
            }
        }
        if (!jsonParse("{\"s\":\"\xE4\xB8\xAD\xE6\x96\x87\"}", v, e) ||
            !v.find("s") || v.find("s")->getString() != "\xE4\xB8\xAD\xE6\x96\x87") {
            ++fails; std::fprintf(stderr, "FAIL valid utf-8 rejected\n");
        }
    }

    // A BOM after leading blank lines must still be stripped from the first
    // real frame: stripInitialBom must not spend firstLine_ on an empty line.
    {
        const std::string want = R"({"jsonrpc":"2.0","id":20,"method":"ping"})";
        const std::string src = "\r\n\n\xEF\xBB\xBF" + want + "\n";
        size_t at = 0;
        LineReader reader([&src, &at](char *dst, size_t n) -> size_t {
            const size_t left = src.size() - at;
            const size_t got = left < n ? left : n;
            std::memcpy(dst, src.data() + at, got);
            at += got;
            return got;
        });
        std::string line;
        if (reader.next(line) != LineReader::Status::Line || line != want ||
            handleLine(line).find("\"result\":{}") == std::string::npos) {
            ++fails;
            std::fprintf(stderr, "FAIL leading blank lines + BOM: [%s]\n", line.c_str());
        }
    }

    // framing: an oversized line is reported as such and the NEXT line is
    // still served - a hostile frame must not close the endpoint.
    {
        const std::string big(kMaxLineLen + 4096, 'x');
        const std::string src = big + "\n"
                                + R"({"jsonrpc":"2.0","id":1,"method":"ping"})" + "\n";
        size_t at = 0;
        LineReader reader([&src, &at](char *dst, size_t want) -> size_t {
            const size_t left = src.size() - at;
            const size_t n = left < want ? left : want;
            std::memcpy(dst, src.data() + at, n);
            at += n;
            return n;
        });
        std::string line;
        if (reader.next(line) != LineReader::Status::Oversized) {
            ++fails; std::fprintf(stderr, "FAIL oversized line not detected\n");
        }
        if (reader.next(line) != LineReader::Status::Line ||
            line.find("\"ping\"") == std::string::npos) {
            ++fails; std::fprintf(stderr, "FAIL reader lost the next line: [%s]\n", line.c_str());
        }
    }

    // A peer streaming bytes with NO newline must not grow the reader buffer
    // without bound: discardToNewline() used to advance pos_ to the end and
    // refill() appended without compacting, so every 64 KiB chunk stuck around
    // forever. Feed 32 MiB of newline-free data (512 chunks); the retained
    // buffer must stay around one chunk, not climb past the line cap.
    {
        const size_t kChunks = 512;
        size_t served = 0;
        LineReader reader([&served, kChunks](char *dst, size_t want) -> size_t {
            if (served++ >= kChunks) return 0;   // EOF after the flood
            const size_t n = want < 64 * 1024 ? want : 64 * 1024;
            std::memset(dst, 'x', n);
            return n;
        });
        std::string line;
        if (reader.next(line) != LineReader::Status::Oversized) {
            ++fails; std::fprintf(stderr, "FAIL newline-free flood not reported Oversized\n");
        }
        // The whole 32 MiB was consumed to EOF (discardToNewline drained it).
        // The buffer must have been reclaimed each round - a hard bound well
        // below the flood size proves it, and regresses if compact() is lost.
        if (reader.bufferedBytes() > (1u << 20)) {
            ++fails;
            std::fprintf(stderr, "FAIL reader buffer grew to %zu bytes on newline-free flood\n",
                         reader.bufferedBytes());
        }
    }

    // an internal failure must be a JSON-RPC error, never isError:true:
    // the operation may still land later, so a blind retry would apply it twice.
    {
        const std::string got = handleLine(
            R"({"jsonrpc":"2.0","id":15,"method":"tools/call","params":{"name":"boom","arguments":{}}})");
        if (got.find("\"code\":-32603") == std::string::npos ||
            got.find("isError") != std::string::npos ||
            got.find("may still be applied later") == std::string::npos) {
            ++fails; std::fprintf(stderr, "FAIL internal failure shape: %s\n", got.c_str());
        }
        // and the id must be echoed so the client can correlate the answer
        if (got.find("\"id\":15") == std::string::npos) {
            ++fails; std::fprintf(stderr, "FAIL internal failure lost the id: %s\n", got.c_str());
        }
    }

    // A timed-out call keeps its cancellation ticket. A later notification
    // must suppress a packet that is still queued on the UI executor.
    {
        int calls = 0;
        reg.add({"deferred_cancel", "queued cancellation fixture", {}, OpPerm::Read,
                 [&calls](const std::map<std::string, OpValue> &) -> OpOutcome {
            ++calls;
            return OpOutcome::success(OpValue::makeBool(true));
        }});
        std::vector<std::pair<void (*)(void *), void *>> queued;
        reg.setUiWaitSeconds(0.01);
        reg.setUiExecutor([&queued](void (*fn)(void *), void *arg) {
            queued.push_back(std::make_pair(fn, arg));
        });

        const std::string numeric = handleLine(
            R"({"jsonrpc":"2.0","id":77,"method":"tools/call","params":{"name":"deferred_cancel","arguments":{}}})");
        const std::string textual = handleLine(
            R"({"jsonrpc":"2.0","id":"late-string","method":"tools/call","params":{"name":"deferred_cancel","arguments":{}}})");
        if (numeric.find("\"code\":-32603") == std::string::npos ||
            textual.find("\"code\":-32603") == std::string::npos) {
            ++fails; std::fprintf(stderr, "FAIL cancellation fixture did not time out\n");
        }
        if (!handleLine(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":77}})").empty() ||
            !handleLine(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":"late-string"}})").empty()) {
            ++fails; std::fprintf(stderr, "FAIL cancellation notification was answered\n");
        }
        for (auto &p : queued) p.first(p.second);
        if (calls != 0) {
            ++fails; std::fprintf(stderr, "FAIL cancelled MCP packet executed %d times\n", calls);
        }
        reg.setUiExecutor(nullptr);
        reg.setUiWaitSeconds(30.0);
    }

    // A request cancelled while it is still in the stdio queue must never
    // start later merely because the UI became free before its turn.
    {
        int calls = 0;
        reg.add({"queued_cancel", "queued cancellation fixture", {}, OpPerm::Read,
                 [&calls](const std::map<std::string, OpValue> &) -> OpOutcome {
            ++calls;
            return OpOutcome::success(OpValue::makeBool(true));
        }});
        std::atomic<bool> started(false);
        std::atomic<bool> release(false);
        std::mutex blockMutex;
        std::condition_variable blockCv;
        reg.add({"queued_cancel_block", "block the stdio worker", {}, OpPerm::Read,
                 [&](const std::map<std::string, OpValue> &) -> OpOutcome {
            started.store(true);
            blockCv.notify_all();
            std::unique_lock<std::mutex> lock(blockMutex);
            blockCv.wait_for(lock, std::chrono::seconds(5), [&] { return release.load(); });
            return OpOutcome::success(OpValue::makeBool(true));
        }});
        std::mutex framesMutex;
        std::vector<std::string> frames;
        StdioDispatcher dispatcher([&](const std::string &frame) {
            std::lock_guard<std::mutex> lock(framesMutex);
            frames.push_back(frame);
        });
        dispatcher.submit(
            R"({"jsonrpc":"2.0","id":87,"method":"tools/call","params":{"name":"queued_cancel_block","arguments":{}}})");
        {
            std::unique_lock<std::mutex> lock(blockMutex);
            if (!blockCv.wait_for(lock, std::chrono::seconds(2), [&] { return started.load(); })) {
                ++fails; std::fprintf(stderr, "FAIL queued-cancel fixture did not block\n");
            }
        }
        for (int i = 0; i < 100; ++i) {
            dispatcher.submit("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(1000 + i) +
                              ",\"method\":\"tools/call\",\"params\":{\"name\":\"queued_cancel\",\"arguments\":{}}}");
        }
        for (int i = 0; i < 100; ++i) {
            dispatcher.submit(
                "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/cancelled\",\"params\":{\"requestId\":" +
                std::to_string(1000 + i) + "}}");
        }
        release.store(true);
        blockCv.notify_all();
        dispatcher.wait();
        std::size_t frameCount = 0;
        {
            std::lock_guard<std::mutex> lock(framesMutex);
            frameCount = frames.size();
        }
        if (calls != 0) {
            ++fails; std::fprintf(stderr, "FAIL stdio-queued cancelled requests executed %d times\n", calls);
        }
        if (frameCount != 1) {
            ++fails; std::fprintf(stderr, "FAIL stdio-queued cancelled requests produced %zu frames\n", frameCount);
        }
    }

    // Cancellation can arrive while the dispatching thread is still waiting
    // for the UI timeout. Remember the id early; once the ticket appears it
    // must be cancelled before the queued packet is allowed to run.
    {
        int calls = 0;
        reg.add({"early_cancel", "early cancellation fixture", {}, OpPerm::Read,
                 [&calls](const std::map<std::string, OpValue> &) -> OpOutcome {
            ++calls;
            return OpOutcome::success(OpValue::makeBool(true));
        }});
        std::vector<std::pair<void (*)(void *), void *>> queued;
        std::atomic<bool> dispatchEntered(false);
        reg.setUiWaitSeconds(0.2);
        reg.setUiExecutor([&](void (*fn)(void *), void *arg) {
            queued.push_back(std::make_pair(fn, arg));
            dispatchEntered.store(true);
        });

        OpValue requestId = OpValue::makeMap();
        requestId.set("id", OpValue::makeInt(88));
        std::string timedOut;
        std::thread dispatchThread([&] {
            timedOut = handleLine(
                R"({"jsonrpc":"2.0","id":88,"method":"tools/call","params":{"name":"early_cancel","arguments":{}}})");
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!dispatchEntered.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (!dispatchEntered.load()) {
            ++fails; std::fprintf(stderr, "FAIL early cancellation fixture did not reach dispatch\n");
        }
        cancelTimedOutTicket(requestId.find("id"));
        dispatchThread.join();
        if (timedOut.find("\"code\":-32603") == std::string::npos) {
            ++fails; std::fprintf(stderr, "FAIL early cancellation fixture did not time out\n");
        }
        for (auto &p : queued) p.first(p.second);
        if (calls != 0) {
            ++fails; std::fprintf(stderr, "FAIL early-cancelled MCP packet executed %d times\n", calls);
        }
        reg.setUiExecutor(nullptr);
        reg.setUiWaitSeconds(30.0);
    }

    // A cancellation for an already answered id must not poison a later
    // request that reuses the id.
    {
        int calls = 0;
        reg.add({"reused_id_cancel", "reused cancellation id fixture", {}, OpPerm::Read,
                 [&calls](const std::map<std::string, OpValue> &) -> OpOutcome {
            ++calls;
            return OpOutcome::success(OpValue::makeBool(true));
        }});
        const std::string answered = handleLine(
            R"({"jsonrpc":"2.0","id":90,"method":"ping"})");
        if (answered.find("\"id\":90") == std::string::npos) {
            ++fails; std::fprintf(stderr, "FAIL reused-id fixture did not answer first request\n");
        }
        handleLine(
            R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":90}})");

        std::vector<std::pair<void (*)(void *), void *>> queued;
        reg.setUiWaitSeconds(0.01);
        reg.setUiExecutor([&queued](void (*fn)(void *), void *arg) {
            queued.push_back(std::make_pair(fn, arg));
        });
        const std::string timedOut = handleLine(
            R"({"jsonrpc":"2.0","id":90,"method":"tools/call","params":{"name":"reused_id_cancel","arguments":{}}})");
        if (timedOut.find("\"code\":-32603") == std::string::npos) {
            ++fails; std::fprintf(stderr, "FAIL reused-id fixture did not time out\n");
        }
        for (auto &p : queued) p.first(p.second);
        if (calls != 1) {
            ++fails; std::fprintf(stderr, "FAIL stale cancellation suppressed reused MCP id: calls=%d\n", calls);
        }
        OpValue requestId = OpValue::makeMap();
        requestId.set("id", OpValue::makeInt(90));
        cancelTimedOutTicket(requestId.find("id"));
        reg.setUiExecutor(nullptr);
        reg.setUiWaitSeconds(30.0);
    }

    // Reusing an id while its previous timed-out packet is still queued must
    // retire the old ticket before the new request can receive cancellation.
    {
        int calls = 0;
        reg.add({"reused_pending_cancel", "reused pending cancellation fixture", {}, OpPerm::Read,
                 [&calls](const std::map<std::string, OpValue> &) -> OpOutcome {
            ++calls;
            return OpOutcome::success(OpValue::makeBool(true));
        }});
        std::mutex queueMutex;
        std::condition_variable queueCv;
        std::vector<std::pair<void (*)(void *), void *>> queued;
        reg.setUiWaitSeconds(0.5);
        reg.setUiExecutor([&](void (*fn)(void *), void *arg) {
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                queued.push_back(std::make_pair(fn, arg));
            }
            queueCv.notify_all();
        });
        StdioDispatcher dispatcher([](const std::string &) {});
        dispatcher.submit(
            R"({"jsonrpc":"2.0","id":91,"method":"tools/call","params":{"name":"reused_pending_cancel","arguments":{}}})");
        dispatcher.wait();
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            if (queued.size() != 1) {
                ++fails; std::fprintf(stderr, "FAIL reused-pending fixture first queue=%zu\n", queued.size());
            }
        }
        dispatcher.submit(
            R"({"jsonrpc":"2.0","id":91,"method":"tools/call","params":{"name":"reused_pending_cancel","arguments":{}}})");
        {
            std::unique_lock<std::mutex> lock(queueMutex);
            if (!queueCv.wait_for(lock, std::chrono::seconds(2), [&] { return queued.size() == 2; })) {
                ++fails; std::fprintf(stderr, "FAIL reused-pending fixture second packet was not queued\n");
            }
        }
        dispatcher.submit(
            R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":91}})");
        dispatcher.wait();
        for (auto &p : queued) p.first(p.second);
        if (calls != 0) {
            ++fails; std::fprintf(stderr, "FAIL reused-id cancellation hit stale ticket: calls=%d\n", calls);
        }
        dispatcher.submit(
            R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":91}})");
        dispatcher.wait();
        reg.setUiExecutor(nullptr);
        reg.setUiWaitSeconds(30.0);
    }

    // Bounded cancellation tables must retire the oldest ticket, not the
    // lexicographically smallest id, so eviction cannot lose cancellation.
    {
        {
            std::lock_guard<std::mutex> lock(g_cancelMutex);
            g_pendingCancels.clear();
            g_earlyCancels.clear();
            g_activeRequests.clear();
        }
        int calls = 0;
        reg.add({"fifo_cancel", "FIFO cancellation fixture", {}, OpPerm::Read,
                 [&calls](const std::map<std::string, OpValue> &) -> OpOutcome {
            ++calls;
            return OpOutcome::success(OpValue::makeBool(true));
        }});
        std::vector<std::pair<void (*)(void *), void *>> queued;
        reg.setUiWaitSeconds(0.001);
        reg.setUiExecutor([&queued](void (*fn)(void *), void *arg) {
            queued.push_back(std::make_pair(fn, arg));
        });
        std::vector<std::string> ids{"m", "a"};
        for (int i = 0; i < 63; ++i) {
            char id[16];
            snprintf(id, sizeof(id), "z%02d", i);
            ids.emplace_back(id);
        }
        for (const std::string &id : ids) {
            const std::string line = "{\"jsonrpc\":\"2.0\",\"id\":\"" + id +
                "\",\"method\":\"tools/call\",\"params\":{\"name\":\"fifo_cancel\",\"arguments\":{}}}";
            if (handleLine(line).find("\"code\":-32603") == std::string::npos) {
                ++fails; std::fprintf(stderr, "FAIL FIFO fixture did not time out: %s\n", id.c_str());
            }
        }
        OpValue requestId = OpValue::makeMap();
        requestId.set("id", OpValue::makeStr("m"));
        cancelTimedOutTicket(requestId.find("id"));
        for (auto &p : queued) p.first(p.second);
        if (calls != 64) {
            ++fails; std::fprintf(stderr, "FAIL cancellation table did not retire oldest ticket: calls=%d\n", calls);
        }
        for (const std::string &id : ids) {
            requestId.set("id", OpValue::makeStr(id));
            cancelTimedOutTicket(requestId.find("id"));
        }
        reg.setUiExecutor(nullptr);
        reg.setUiWaitSeconds(30.0);
    }

    // The transport reader must keep consuming cancellation notifications
    // while a previous tool call occupies the dispatch worker.
    {
        std::mutex blockMutex;
        std::condition_variable blockCv;
        bool started = false;
        bool release = false;
        reg.add({"blocking_mcp", "blocking transport fixture", {}, OpPerm::Read,
                 [&](const std::map<std::string, OpValue> &) -> OpOutcome {
            {
                std::lock_guard<std::mutex> lock(blockMutex);
                started = true;
            }
            blockCv.notify_all();
            {
                std::unique_lock<std::mutex> lock(blockMutex);
                blockCv.wait_for(lock, std::chrono::seconds(5), [&] { return release; });
            }
            return OpOutcome::success(OpValue::makeBool(true));
        }});

        std::mutex framesMutex;
        std::vector<std::string> frames;
        StdioDispatcher dispatcher([&](const std::string &frame) {
            std::lock_guard<std::mutex> lock(framesMutex);
            frames.push_back(frame);
        });
        dispatcher.submit(
            R"({"jsonrpc":"2.0","id":89,"method":"tools/call","params":{"name":"blocking_mcp","arguments":{}}})");
        {
            std::unique_lock<std::mutex> lock(blockMutex);
            if (!blockCv.wait_for(lock, std::chrono::seconds(2), [&] { return started; })) {
                ++fails; std::fprintf(stderr, "FAIL blocking MCP fixture did not start\n");
            }
        }
        const auto cancelStart = std::chrono::steady_clock::now();
        dispatcher.submit(
            R"({"jsonrpc":"2.0","method":"notifications\/cancelled","params":{"requestId":89}})");
        const auto cancelMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - cancelStart).count();
        bool sawEarlyCancel = false;
        {
            std::lock_guard<std::mutex> lock(g_cancelMutex);
            sawEarlyCancel = containsId(g_earlyCancels, "89");
        }
        {
            std::lock_guard<std::mutex> lock(blockMutex);
            release = true;
        }
        blockCv.notify_all();
        dispatcher.wait();
        if (cancelMs >= 250) {
            ++fails; std::fprintf(stderr, "FAIL cancellation blocked for %lld ms\n", (long long)cancelMs);
        }
        if (!sawEarlyCancel) {
            ++fails; std::fprintf(stderr, "FAIL cancellation was not consumed during blocking call\n");
        }
        if (frames.size() != 1) {
            ++fails; std::fprintf(stderr, "FAIL blocking MCP fixture frames=%zu\n", frames.size());
        }
        if (!frames.empty() && frames[0].find("\"id\":89") == std::string::npos) {
            ++fails; std::fprintf(stderr, "FAIL blocking MCP fixture lost response id\n");
        }
        {
            std::lock_guard<std::mutex> lock(g_cancelMutex);
            eraseId(g_earlyCancels, "89");
        }
    }

    // A blocked worker must not turn the reader into an unbounded queue.
    {
        std::mutex blockMutex;
        std::condition_variable blockCv;
        bool started = false;
        bool release = false;
        reg.add({"queue_block", "bounded queue fixture", {}, OpPerm::Read,
                 [&](const std::map<std::string, OpValue> &) -> OpOutcome {
            {
                std::lock_guard<std::mutex> lock(blockMutex);
                started = true;
            }
            blockCv.notify_all();
            {
                std::unique_lock<std::mutex> lock(blockMutex);
                blockCv.wait_for(lock, std::chrono::seconds(5), [&] { return release; });
            }
            return OpOutcome::success(OpValue::makeBool(true));
        }});
        std::mutex framesMutex;
        std::vector<std::string> frames;
        StdioDispatcher dispatcher([&](const std::string &frame) {
            std::lock_guard<std::mutex> lock(framesMutex);
            frames.push_back(frame);
        });
        dispatcher.submit(
            R"({"jsonrpc":"2.0","id":92,"method":"tools/call","params":{"name":"queue_block","arguments":{}}})");
        {
            std::unique_lock<std::mutex> lock(blockMutex);
            if (!blockCv.wait_for(lock, std::chrono::seconds(2), [&] { return started; })) {
                ++fails; std::fprintf(stderr, "FAIL bounded-queue fixture did not block\n");
            }
        }
        for (int i = 0; i < 300; ++i) {
            dispatcher.submit("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(1000 + i) +
                              ",\"method\":\"ping\"}");
        }
        for (int i = 0; i < 20; ++i)
            dispatcher.submit(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
        dispatcher.submit(R"({"jsonrpc":"2.0","id":555,"result":{}})");
        {
            std::lock_guard<std::mutex> lock(blockMutex);
            release = true;
        }
        blockCv.notify_all();
        dispatcher.wait();
        int busyFrames = 0;
        {
            std::lock_guard<std::mutex> lock(framesMutex);
            for (const std::string &frame : frames)
                if (frame.find("\"code\":-32000") != std::string::npos) ++busyFrames;
            if (frames.size() != 301) {
                ++fails; std::fprintf(stderr, "FAIL bounded-queue fixture frames=%zu\n", frames.size());
            }
        }
        if (busyFrames != 44) {
            ++fails; std::fprintf(stderr, "FAIL bounded-queue fixture busy=%d\n", busyFrames);
        }
    }

    // A rejected duplicate id must not deregister the queued original.
    {
        int calls = 0;
        std::mutex blockMutex;
        std::condition_variable blockCv;
        bool started = false;
        bool release = false;
        reg.add({"queue_full_dup_block", "duplicate-id queue fixture", {}, OpPerm::Read,
                 [&](const std::map<std::string, OpValue> &) -> OpOutcome {
            {
                std::lock_guard<std::mutex> lock(blockMutex);
                started = true;
            }
            blockCv.notify_all();
            {
                std::unique_lock<std::mutex> lock(blockMutex);
                blockCv.wait_for(lock, std::chrono::seconds(5), [&] { return release; });
            }
            return OpOutcome::success(OpValue::makeBool(true));
        }});
        reg.add({"queue_full_dup_run", "queued original fixture", {}, OpPerm::Read,
                 [&calls](const std::map<std::string, OpValue> &) -> OpOutcome {
            ++calls;
            return OpOutcome::success(OpValue::makeBool(true));
        }});
        std::mutex framesMutex;
        std::vector<std::string> frames;
        StdioDispatcher dispatcher([&](const std::string &frame) {
            std::lock_guard<std::mutex> lock(framesMutex);
            frames.push_back(frame);
        });
        dispatcher.submit(
            R"({"jsonrpc":"2.0","id":2000,"method":"tools/call","params":{"name":"queue_full_dup_block","arguments":{}}})");
        {
            std::unique_lock<std::mutex> lock(blockMutex);
            if (!blockCv.wait_for(lock, std::chrono::seconds(2), [&] { return started; })) {
                ++fails; std::fprintf(stderr, "FAIL duplicate-id fixture did not block\n");
            }
        }
        dispatcher.submit(
            R"({"jsonrpc":"2.0","id":2001,"method":"tools/call","params":{"name":"queue_full_dup_run","arguments":{}}})");
        for (int i = 0; i < 255; ++i) {
            dispatcher.submit("{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(3000 + i) +
                              ",\"method\":\"ping\"}");
        }
        dispatcher.submit(
            R"({"jsonrpc":"2.0","id":2001,"method":"tools/call","params":{"name":"queue_full_dup_run","arguments":{}}})");
        bool stillActive = false;
        {
            std::lock_guard<std::mutex> lock(g_cancelMutex);
            stillActive = findActiveId("2001") != g_activeRequests.end();
        }
        dispatcher.submit(R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":2001}})");
        bool sawEarlyCancel = false;
        {
            std::lock_guard<std::mutex> lock(g_cancelMutex);
            sawEarlyCancel = containsId(g_earlyCancels, "2001");
        }
        {
            std::lock_guard<std::mutex> lock(blockMutex);
            release = true;
        }
        blockCv.notify_all();
        dispatcher.wait();
        int busyFrames = 0;
        std::size_t frameCount = 0;
        {
            std::lock_guard<std::mutex> lock(framesMutex);
            frameCount = frames.size();
            for (const std::string &frame : frames)
                if (frame.find("\"code\":-32000") != std::string::npos) ++busyFrames;
        }
        if (!stillActive) {
            ++fails; std::fprintf(stderr, "FAIL duplicate-id rejection cleared the queued original\n");
        }
        if (!sawEarlyCancel) {
            ++fails; std::fprintf(stderr, "FAIL duplicate-id cancellation was swallowed\n");
        }
        if (busyFrames != 1) {
            ++fails; std::fprintf(stderr, "FAIL duplicate-id fixture busy=%d\n", busyFrames);
        }
        if (calls != 0) {
            ++fails; std::fprintf(stderr, "FAIL duplicate-id fixture executed cancelled original: calls=%d\n", calls);
        }
        if (frameCount != 257) {
            ++fails; std::fprintf(stderr, "FAIL duplicate-id fixture frames=%zu\n", frameCount);
        }
    }

    // Generation-matched cancellation cleanup: the same id can be reused by
    // later requests, so a LATE finish for a retired registration (worker
    // catch path after the scope already cleaned up) must not erase the
    // registration a newer request created - that would swallow the new
    // request's cancellation.
    {
        {
            std::lock_guard<std::mutex> lock(g_cancelMutex);
            g_pendingCancels.clear();
            g_earlyCancels.clear();
            g_activeRequests.clear();
        }
        bool created = false;
        const unsigned long long genA = beginRequestCancellation("gen-check", &created);
        if (genA == 0 || !created) {
            ++fails; std::fprintf(stderr, "FAIL gen fixture first begin did not create\n");
        }
        bool createdDup = true;
        const unsigned long long genDup = beginRequestCancellation("gen-check", &createdDup);
        if (createdDup || genDup != genA) {
            ++fails; std::fprintf(stderr, "FAIL gen fixture duplicate begin created a second registration\n");
        }
        finishRequestCancellation("gen-check", genA);
        bool createdB = false;
        const unsigned long long genB = beginRequestCancellation("gen-check", &createdB);
        if (!createdB || genB == genA) {
            ++fails; std::fprintf(stderr, "FAIL gen fixture re-begin reused the retired generation\n");
        }
        finishRequestCancellation("gen-check", genA);   // late cleanup of genA
        bool stillThere = false;
        {
            std::lock_guard<std::mutex> lock(g_cancelMutex);
            stillThere = findActiveId("gen-check") != g_activeRequests.end();
        }
        if (!stillThere) {
            ++fails; std::fprintf(stderr, "FAIL gen fixture stale finish erased the newer registration\n");
        }
        finishRequestCancellation("gen-check", genB);
        bool allGone = false;
        {
            std::lock_guard<std::mutex> lock(g_cancelMutex);
            allGone = findActiveId("gen-check") == g_activeRequests.end();
        }
        if (!allGone) {
            ++fails; std::fprintf(stderr, "FAIL gen fixture owner finish left the registration\n");
        }
    }

    // registry projection equality: tools/list order == snapshot order
    {
        std::string tl = buildToolsList();
        auto snap = HostRegistry::instance().snapshot();
        size_t prev = 0;
        for (const OpDef *def : snap) {
            size_t at = tl.find("\"name\":\"" + def->name + "\"");
            if (at == std::string::npos || at < prev) {
                ++fails; std::fprintf(stderr, "FAIL projection order at %s\n", def->name.c_str());
            }
            prev = at;
        }
    }

    reg.removeAll();
    return fails;
}

bool g_stdioMode = false;

} // namespace

bool stdioModeRequested(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i)
        if (argv[i] && std::string(argv[i]) == "--mcp-stdio") { g_stdioMode = true; return true; }
    // also honor the wide command line (GUI launches may bypass argv wiring)
#if defined(_WIN32)
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    bool found = false;
    for (int i = 1; wargv && i < wargc; ++i) {
        static const wchar_t flag[] = L"--mcp-stdio";
        if (wargv[i] && wcscmp(wargv[i], flag) == 0) { found = true; break; }
    }
    if (wargv) LocalFree(wargv);
    if (found) { g_stdioMode = true; return true; }
#else
    (void)argc; (void)argv;
#endif
    return g_stdioMode;
}

void runStdioLoop()
{
    // Red line 6: this is a thread entry. An exception escaping here is
    // fastfail 0xC0000409, which bypasses CrashReport - no dump at all. The
    // inner catch keeps one bad request from killing the endpoint.
    try {
#if defined(_WIN32)
        _setmode(_fileno(stdin), _O_BINARY);
        _setmode(_fileno(stdout), _O_BINARY);
        // V-38: stdout carries ONLY protocol frames. writeFrame() writes with
        // WriteFile(GetStdHandle(STD_OUTPUT_HANDLE)); that Win32 handle is a
        // separate table from the CRT's FILE*/file-descriptor layer. Redirect
        // the CRT descriptor 1 to NUL, leaving STD_OUTPUT_HANDLE untouched,
        // so Lua's io.write / io.stdout:write and any third-party printf go
        // to the bit bucket instead of interleaving non-JSON bytes into the
        // NDJSON stream.
        std::fflush(stdout);
        if (g_mcpProtocolFd < 0) {
            g_mcpProtocolFd = _dup(_fileno(stdout));
            if (g_mcpProtocolFd >= 0) _setmode(g_mcpProtocolFd, _O_BINARY);
            g_mcpProtocolOut = GetStdHandle(STD_OUTPUT_HANDLE);
        }
        {
            const int nulFd = _open("NUL", _O_WRONLY | _O_BINARY);
            if (nulFd >= 0) {
                const int stdoutFd = _fileno(stdout);
                if (_dup2(nulFd, stdoutFd) != 0)
                    opLog("mcp: could not redirect CRT stdout to NUL");
                if (nulFd != stdoutFd) _close(nulFd);
            } else {
                opLog("mcp: could not open NUL for stdout isolation");
            }
        }
#endif
        std::string line;
        LineReader reader(readStdinChunk);
        StdioDispatcher dispatcher(writeFrame);
        for (;;) {
            const LineReader::Status st = reader.next(line);
            if (st == LineReader::Status::Eof) break;
            if (st == LineReader::Status::Oversized) {
                dispatcher.submit(std::string(), true);
            } else {
                dispatcher.submit(std::move(line));
            }
        }
        dispatcher.wait();
        opLog("mcp: stdin closed, endpoint exiting");
    } catch (const std::exception &e) {
        opLog("mcp: endpoint stopped: %s", e.what());
    } catch (...) {
        opLog("mcp: endpoint stopped: unknown exception");
    }
}

int runSelfTest()
{
    int fails = runFixtureRound();
    std::fprintf(stderr, "mcp_selftest: %d failures\n", fails);
    return fails ? 1 : 0;
}

} // namespace mcp
