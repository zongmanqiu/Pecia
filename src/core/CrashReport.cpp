// CrashReport.cpp - shared top-level exception handler for all three
// Pecia.exe (m025: the Lua console and the AI chat are windows in it).
//
// On an unhandled exception it writes, in temp/ next to the executable:
//   <tag>_crash_YYYYMMDD_HHMMSS.dmp   - MiniDump for offline analysis
//   <tag>_crash_YYYYMMDD_HHMMSS.txt   - exception info, stack addresses,
//                                       environment snapshot and the tail
//                                       of the operation log (last ~30 lines)
// and shows a message box telling the user where the files are.
// temp/ is swept by the 7-day cleanup; the newest N dump files are kept.
//
// Release builds link with /MAP and /DEBUG:FULL. Keep Pecia.pdb and the
// matching .map for every released EXE; the dump records loaded module
// bases, so ASLR does not prevent offline symbol resolution.
#include "CrashReport.h"

#include <windows.h>
#include <dbghelp.h>
#include <stdio.h>

#include <time.h>

#pragma comment(lib, "dbghelp.lib")

namespace {

char g_tag[32] = "pecia";
const char *g_tagCStr() { return g_tag; }

// temp/ directory next to the running executable (shared with preview
// caches and op logs; swept by the 7-day cleanup).
void tempDir(wchar_t *out, int cap) {
    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    wchar_t *slash = wcsrchr(exePath, L'\\');
    if (slash) *slash = 0;
    swprintf_s(out, cap, L"%s\\temp", exePath);
}

// Crash 专用窄字符缓冲：崩溃处理时堆可能已损坏，全部用静态缓冲。
static char g_crashBuf[64 * 1024];

// 当前时间戳（文件命名用）：YYYYMMDD_HHMMSS_<pid>
// V-34: two instances crashing in the same second used to overwrite each
// other's dump/txt; append the PID like OpLog does.
static void stampFile(char *out, size_t n) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    snprintf(out, n, "%04u%02u%02u_%02u%02u%02u_%lu",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond,
             static_cast<unsigned long>(GetCurrentProcessId()));
}

// exe 基名（去掉目录和 .exe），与 OpLog 的日志命名规则保持一致。
static void exeBaseNameW(wchar_t *out, int cap) {
    wchar_t exePath[MAX_PATH];
    out[0] = 0;
    if (!GetModuleFileNameW(nullptr, exePath, MAX_PATH)) return;
    wchar_t *slash = wcsrchr(exePath, L'\\');
    const wchar_t *base = slash ? slash + 1 : exePath;
    _snwprintf_s(out, cap, _TRUNCATE, L"%s", base);
    wchar_t *dot = wcsrchr(out, L'.');
    if (dot) *dot = 0;
}

// 从 temp/ 下最新的 <exe 基名>_ops-*.log 读取最后 maxLines 行到 out（静态缓冲）。
// 全程走宽字符 API，中文安装目录下也能定位日志。
static void appendOpsTail(char *out, size_t cap) {
    size_t used = strlen(out);
    if (used >= cap - 2) return;

    wchar_t dirW[MAX_PATH], baseW[MAX_PATH];
    tempDir(dirW, MAX_PATH);
    exeBaseNameW(baseW, MAX_PATH);
    if (!dirW[0] || !baseW[0]) return;

    wchar_t newestW[MAX_PATH * 2] = L"";

    // New log names end in -<pid>.log. Prefer THIS process's file: choosing
    // the globally newest matching log can attach another window's operations
    // when several Pecia instances start in the same second.
    wchar_t ownPatternW[MAX_PATH * 2];
    swprintf_s(ownPatternW, sizeof(ownPatternW) / sizeof(wchar_t),
               L"%s\\%s_ops-*-%lu.log", dirW, baseW, GetCurrentProcessId());
    WIN32_FIND_DATAW fd;
    HANDLE hOwn = FindFirstFileW(ownPatternW, &fd);
    if (hOwn != INVALID_HANDLE_VALUE) {
        // A recycled PID can match an older run's log, so pick the newest
        // match instead of the first one FindFirstFile returns.
        ULONGLONG newestOwnFt = 0;
        do {
            ULONGLONG ft = ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32)
                         | fd.ftLastWriteTime.dwLowDateTime;
            if (ft >= newestOwnFt) {
                newestOwnFt = ft;
                swprintf_s(newestW, sizeof(newestW) / sizeof(wchar_t),
                           L"%s\\%s", dirW, fd.cFileName);
            }
        } while (FindNextFileW(hOwn, &fd));
        FindClose(hOwn);
    }

    wchar_t patternW[MAX_PATH * 2];
    swprintf_s(patternW, sizeof(patternW) / sizeof(wchar_t), L"%s\\%s_ops-*.log", dirW, baseW);

    // Fallback for old logs without a PID: find the newest by write time.
    if (!newestW[0]) {
        HANDLE hFind = FindFirstFileW(patternW, &fd);
        if (hFind == INVALID_HANDLE_VALUE) return;
        ULONGLONG newestFt = 0;
        do {
            ULONGLONG ft = ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32)
                         | fd.ftLastWriteTime.dwLowDateTime;
            if (ft >= newestFt) {
                newestFt = ft;
                swprintf_s(newestW, sizeof(newestW) / sizeof(wchar_t),
                           L"%s\\%s", dirW, fd.cFileName);
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
    if (!newestW[0]) return;

    // 读尾部（静态缓冲），保留最后 30 行
    FILE *f = nullptr;
    if (_wfopen_s(&f, newestW, L"rb") != 0 || !f) return;
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    long readFrom = size - (long)(sizeof(g_crashBuf) / 2);
    if (readFrom < 0) readFrom = 0;
    fseek(f, readFrom, SEEK_SET);
    size_t n = fread(g_crashBuf, 1, sizeof(g_crashBuf) / 2, f);
    g_crashBuf[n] = 0;
    fclose(f);

    // 截取最后 30 行
    int lines = 0;
    char *p = g_crashBuf + strlen(g_crashBuf);
    while (p > g_crashBuf && lines < 30) {
        --p;
        if (*p == '\n') ++lines;
    }
    if (lines >= 30 && p > g_crashBuf) ++p;
    size_t add = strlen(p);
    if (used + add + 64 < cap) {
        strncat(out, "\n--- recent operations (last 30 lines) ---\n", cap - used - 1);
        used = strlen(out);
        if (used + add < cap) strncat(out, p, cap - used - 1);
    }
}

// 写入本次崩溃的独立文本文件（时间戳命名，不追加、不截断），
// 内容：异常信息 + 构建标识 + 栈地址 + 操作日志尾部。
static void writeCrashFile(const char *timeStamp, unsigned code, const void *addr,
                           void **bt, int n, const char *timeBuf) {
    wchar_t dirW[MAX_PATH];
    tempDir(dirW, MAX_PATH);
    if (!dirW[0]) return;
    CreateDirectoryW(dirW, NULL);
    wchar_t pathW[MAX_PATH * 2];
    // %hs = narrow (char*) argument in a wide format string.
    swprintf_s(pathW, sizeof(pathW) / sizeof(wchar_t), L"%s\\%hs_crash_%hs.txt",
               dirW, g_tagCStr(), timeStamp);

    static char body[128 * 1024];
    int used = snprintf(body, sizeof(body),
                        "=== crash 0x%08X at %p%s (exe %s)\n",
                        code, addr, timeBuf, g_tagCStr());
    for (int i = 0; i < n && used < (int)sizeof(body) - 32; ++i)
        used += snprintf(body + used, sizeof(body) - used, "  frame%02d = %p\n", i, bt[i]);
    appendOpsTail(body, sizeof(body));

    FILE *f = nullptr;
    if (_wfopen_s(&f, pathW, L"w") == 0 && f) {
        fputs(body, f);
        fclose(f);
    }
}

// 保留最近 kMaxDumps 个 dmp，旧的删除。
static const int kMaxDumps = 3;
static void pruneOldDumps() {
    wchar_t dirW[MAX_PATH];
    tempDir(dirW, MAX_PATH);
    if (!dirW[0]) return;
    wchar_t patternW[MAX_PATH * 2];
    swprintf_s(patternW, sizeof(patternW) / sizeof(wchar_t), L"%s\\%hs_crash_*.dmp",
               dirW, g_tagCStr());

    struct DmpFile { wchar_t name[MAX_PATH]; ULONGLONG ft; };
    DmpFile keep[kMaxDumps];   // newest first, constant memory
    int keepCount = 0;
    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(patternW, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;

    // Pass 1: stream every entry, retaining only the newest kMaxDumps. The
    // old fixed array of 64 stopped after 64 entries, so once more than 64
    // dumps existed pruning never converged back to 3.
    do {
        DmpFile cur;
        _snwprintf_s(cur.name, MAX_PATH, _TRUNCATE, L"%s", fd.cFileName);
        cur.ft = ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32)
               | fd.ftLastWriteTime.dwLowDateTime;
        bool insert = false;
        int at = 0;
        if (keepCount < kMaxDumps) { insert = true; at = keepCount; }
        else if (cur.ft > keep[kMaxDumps - 1].ft) { insert = true; at = kMaxDumps - 1; }
        if (!insert) continue;
        keep[at] = cur;   // `at` is either the next free slot or the last slot
        if (keepCount < kMaxDumps) ++keepCount;
        // Bubble the new entry toward the front (newest first).
        for (int i = at; i > 0 && keep[i].ft > keep[i - 1].ft; --i) {
            DmpFile t = keep[i];
            keep[i] = keep[i - 1];
            keep[i - 1] = t;
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);

    if (keepCount < kMaxDumps) return;   // nothing beyond the keep set

    // Pass 2: delete EVERY file not in the keep set. No count ceiling, no
    // enumeration-order assumption - converges to exactly kMaxDumps.
    hFind = FindFirstFileW(patternW, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        bool inKeep = false;
        for (int i = 0; i < keepCount; ++i) {
            if (wcscmp(fd.cFileName, keep[i].name) == 0) { inKeep = true; break; }
        }
        if (inKeep) continue;
        wchar_t fullW[MAX_PATH * 2];
        swprintf_s(fullW, sizeof(fullW) / sizeof(wchar_t), L"%s\\%s", dirW, fd.cFileName);
        DeleteFileW(fullW);
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
}

LONG WINAPI CrashHandler(PEXCEPTION_POINTERS ep) {
    // The error mode is per-thread: the faulting thread may not be the one
    // that called install(). Re-assert it here so the OS does not raise the
    // second, redundant WER "Unknown Hard Error" popup on top of our own
    // report box (on a stack overflow that popup is all the user would see).
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);

    unsigned code = (unsigned)ep->ExceptionRecord->ExceptionCode;
    const void *addr = ep->ExceptionRecord->ExceptionAddress;

    // Build identity: compile time of this binary + file timestamp.
    char timeBuf[64] = "";
    {
        wchar_t exePath[MAX_PATH];
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (GetFileAttributesExW(exePath, GetFileExInfoStandard, &fad)) {
            FILETIME ft = fad.ftLastWriteTime;
            FILETIME local;
            FileTimeToLocalFileTime(&ft, &local);
            SYSTEMTIME st;
            FileTimeToSystemTime(&local, &st);
            snprintf(timeBuf, sizeof(timeBuf),
                     " (%04u-%02u-%02u %02u:%02u:%02u)",
                     st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        }
    }

    // Stack addresses - resolve against the matching release PDB/MAP and
    // the loaded module base recorded in the minidump.
    void *bt[32];
    int n = (int)RtlCaptureStackBackTrace(0, 32, bt, nullptr);

    char ts[32];
    stampFile(ts, sizeof(ts));

    // 文本报告（时间戳命名，独立文件，含操作日志尾部）
    writeCrashFile(ts, code, addr, bt, n, timeBuf);

    // MiniDump in temp/ (timestamped, never overwritten).
    {
        wchar_t dir[MAX_PATH];
        tempDir(dir, MAX_PATH);
        wchar_t dmpPath[MAX_PATH + 32];
        // %hs = narrow (char*) argument in a wide format string.
        swprintf_s(dmpPath, L"%s\\%hs_crash_%hs.dmp",
                   dir, g_tagCStr(), ts);
        HANDLE hFile = CreateFileW(dmpPath, GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile != INVALID_HANDLE_VALUE) {
            MINIDUMP_EXCEPTION_INFORMATION mei = {};
            mei.ThreadId = GetCurrentThreadId();
            mei.ExceptionPointers = ep;
            mei.ClientPointers = FALSE;
            MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(),
                              hFile, MiniDumpNormal, &mei, nullptr, nullptr);
            CloseHandle(hFile);
        }
    }
    pruneOldDumps();

    // Tell the user where the crash data went (bilingual; i18n may not
    // be initialized yet at crash time). MessageBoxW + \u escapes keep
    // the text correct on every ANSI code page (MessageBoxA would render
    // UTF-8 bytes as GBK mojibake on Chinese Windows).
    wchar_t msg[1024];
    swprintf_s(msg,
        L"%hs crashed.\n\n"
        L"Exception code: 0x%08X\nAddress: %p\n\n"
        L"Crash data saved to the temp folder next to this program:\n"
        L"  temp\\%hs_crash_*.dmp / .txt\n"
        L"Please send that folder's crash files to the developer.\n\n"
        L"%hs \u5d29\u6e83\u3002\n"
        L"\u5f02\u5e38\u4ee3\u7801: 0x%08X\n\u5730\u5740: %p\n\n"
        L"\u5d29\u6e83\u6570\u636e\u5df2\u4fdd\u5b58\u5728\u672c\u7a0b\u5e8f\u540c\u7ea7\u76ee\u5f55\u7684 temp \u6587\u4ef6\u5939:\n"
        L"  temp\\%hs_crash_*.dmp / .txt\n"
        L"\u8bf7\u5c06\u8be5\u6587\u4ef6\u5939\u4e2d\u7684\u5d29\u6e83\u6587\u4ef6\u53d1\u7ed9\u5f00\u53d1\u8005\u3002",
        g_tagCStr(), code, addr, g_tagCStr(),
        g_tagCStr(), code, addr, g_tagCStr());
    MessageBoxW(nullptr, msg, L"Pecia - Crash Report",
                MB_OK | MB_ICONERROR | MB_TASKMODAL);
    return EXCEPTION_EXECUTE_HANDLER;
}

} // namespace

void CrashReport::install(const char *exeTag) {
    if (exeTag)
        snprintf(g_tag, sizeof(g_tag), "%s", exeTag);
    // We bring our own unhandled-exception filter, so the OS error message box
    // (and the WER "Unknown Hard Error" dialog behind it) is pure noise: it
    // either duplicates our report box or hides it. Set it before installing
    // the filter so even a crash inside install() is quiet.
    SetErrorMode(SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
    SetUnhandledExceptionFilter(CrashHandler);
}
