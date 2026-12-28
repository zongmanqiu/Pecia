// test_ai_log_concurrency.cpp - dynamic gate for ai_chat_log's cross-process
// primitives (LogLock / RequestClaim / appendBlockChecked). These have no
// single-process unit test: the whole point is concurrent processes, so this
// exe spawns several copies of ITSELF against one shared log and verifies:
//   1. concurrent appends lose no bytes and duplicate no tagged turn
//   2. parseChatLog still parses the merged file (no torn/interleaved blocks)
//   3. RequestClaim is exclusive: exactly one process wins at a time
// Uses the REAL AiChatLog.h (all inline) - not a re-implementation.
//
// Self-invocation modes:
//   <exe> worker <logpath> <id> <count>   append `count` tagged user turns
//   <exe> claim  <logpath> <id>           try RequestClaim; winner drops a marker
//   <exe>                                 orchestrator (default, no args)

#include "AIChat/AiChatLog.h"

#include <windows.h>
#include <shellapi.h>   // CommandLineToArgvW

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "test_assert.h"

namespace {

int workerAppend(const std::wstring &logPath, int id, int count) {
    for (int i = 0; i < count; ++i) {
        char text[96];
        std::snprintf(text, sizeof(text), "TAG_W%d_I%d_payload", id, i);
        const std::string block = ai_chat_log::serializeTurn("user", nullptr, text);
        if (!ai_chat_log::appendBlockChecked(logPath, block)) {
            std::fprintf(stderr, "worker %d append %d failed\n", id, i);
            return 2;
        }
    }
    return 0;
}

int claimProbe(const std::wstring &logPath, int id) {
    ai_chat_log::RequestClaim claim(logPath);
    if (!claim.owned()) return 0;  // expected for all but one
    // Winner drops a marker file so the orchestrator can count exactly one.
    const std::wstring marker = logPath + L".winner." + std::to_wstring(id);
    FILE *m = _wfopen(marker.c_str(), L"wb");
    if (m) fclose(m);
    Sleep(150);  // hold long enough for real contention
    return 0;
}

DWORD runSelf(const std::wstring &exe, const std::wstring &args) {
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si{}; si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return 0xFFFFFFFFu;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

} // namespace

int main() {
    // Use the wide command line directly: self-invocation passes UTF-16 paths.
    int wargc = 0;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (!wargv) { std::fprintf(stderr, "CommandLineToArgvW failed\n"); return 1; }

    if (wargc >= 5 && std::wcscmp(wargv[1], L"worker") == 0) {
        const int rc = workerAppend(wargv[2], _wtoi(wargv[3]), _wtoi(wargv[4]));
        LocalFree(wargv);
        return rc;
    }
    if (wargc >= 4 && std::wcscmp(wargv[1], L"claim") == 0) {
        const int rc = claimProbe(wargv[2], _wtoi(wargv[3]));
        LocalFree(wargv);
        return rc;
    }

    wchar_t exeBuf[32768];
    const DWORD exeLen = GetModuleFileNameW(nullptr, exeBuf, 32768);
    LocalFree(wargv);
    if (exeLen == 0 || exeLen >= 32768) {
        std::fprintf(stderr, "GetModuleFileNameW failed\n");
        return 1;
    }
    const std::wstring exe(exeBuf, exeLen);
    wchar_t tempDir[MAX_PATH] = {};
    const DWORD tempLen = GetTempPathW(MAX_PATH, tempDir);
    const std::wstring dir = (tempLen > 0 && tempLen < MAX_PATH)
        ? std::wstring(tempDir)
        : std::wstring(L"C:\\Windows\\Temp\\");
    const std::wstring log = dir + L"pecia_ai_log_concurrency_" +
                             std::to_wstring(GetCurrentProcessId()) + L".log";
    const auto cleanupLog = [&log]() {
        DeleteFileW(log.c_str());
        DeleteFileW((log + L".lock").c_str());
        DeleteFileW((log + L".claim").c_str());
    };

    constexpr int kWorkers = 6;
    constexpr int kPerWorker = 120;
    constexpr int kRounds = 4;

    for (int round = 0; round < kRounds; ++round) {
        cleanupLog();

        // Phase 1: concurrent appends.
        std::vector<HANDLE> procs;
        for (int w = 0; w < kWorkers; ++w) {
            const std::wstring args = L"worker \"" + log + L"\" " +
                                      std::to_wstring(w) + L" " + std::to_wstring(kPerWorker);
            std::wstring cmd = L"\"" + exe + L"\" " + args;
            STARTUPINFOW si{}; si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            CHECK(CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE,
                                 CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
            procs.push_back(pi.hProcess);
            CloseHandle(pi.hThread);
        }
        for (HANDLE h : procs) {
            WaitForSingleObject(h, INFINITE);
            DWORD code = 0;
            GetExitCodeProcess(h, &code);
            CHECK_EQ(code, 0u);
            CloseHandle(h);
        }

        // Phase 2: verify no loss / duplication / corruption via the real parser.
        FILE *f = _wfopen(log.c_str(), L"rb");
        CHECK(f != nullptr);
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        const long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        std::string buf((size_t)sz, '\0');
        const size_t got = sz > 0 ? fread(&buf[0], 1, (size_t)sz, f) : 0;
        fclose(f);
        CHECK_EQ((long)got, sz);

        const auto entries = ai_chat_log::parseChatLog(buf);
        CHECK_EQ((int)entries.size(), kWorkers * kPerWorker);
        for (int w = 0; w < kWorkers; ++w) {
            for (int i = 0; i < kPerWorker; ++i) {
                char tag[64];
                std::snprintf(tag, sizeof(tag), "TAG_W%d_I%d_payload", w, i);
                int hits = 0;
                for (const auto &e : entries)
                    if (e.content.find(tag) != std::string::npos) ++hits;
                CHECK_EQ(hits, 1);
            }
        }

        // Phase 3: concurrent RequestClaim - exactly one winner.
        for (int w = 0; w < kWorkers; ++w)
            DeleteFileW((log + L".winner." + std::to_wstring(w)).c_str());
        procs.clear();
        for (int w = 0; w < kWorkers; ++w) {
            const std::wstring args = L"claim \"" + log + L"\" " + std::to_wstring(w);
            std::wstring cmd = L"\"" + exe + L"\" " + args;
            STARTUPINFOW si{}; si.cb = sizeof(si);
            PROCESS_INFORMATION pi{};
            CHECK(CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, FALSE,
                                 CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
            procs.push_back(pi.hProcess);
            CloseHandle(pi.hThread);
        }
        for (HANDLE h : procs) {
            WaitForSingleObject(h, INFINITE);
            CloseHandle(h);
        }
        int winners = 0;
        for (int w = 0; w < kWorkers; ++w) {
            const std::wstring marker = log + L".winner." + std::to_wstring(w);
            if (GetFileAttributesW(marker.c_str()) != INVALID_FILE_ATTRIBUTES) ++winners;
            DeleteFileW(marker.c_str());
        }
        CHECK_EQ(winners, 1);
    }

    cleanupLog();
    const int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n", test::checkCount(), fails);
    return fails ? 1 : 0;
}
