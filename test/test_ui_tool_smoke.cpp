// test_ui_tool_smoke.cpp - construction-level smoke test for the AI chat
// tool window (in-process since m025). The Lua console tool window was
// removed in m037; do not resurrect it here.
//
// Constructs the AI chat pane through its real code path and destroys it.
// ui::g_smokeMode is set for the whole suite. A crash aborts the process,
// so ctest fails automatically if construction regresses.
#include <winsock2.h>
#include <ws2tcpip.h>

#include "test_assert.h"

#include "core/Config.h"
#include "core/Theme.h"
#include "core/I18n.h"
#include "ui/Layout.h"
#include "ui/SmokeTest.h"
#include "AIChat/AIChatPane.h"
#include "AIChat/AiChatLog.h"

#include <FL/Fl.H>
#include <FL/Fl_Preferences.H>
#include <FL/Fl_Text_Editor.H>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace ImeInPlace {
bool compositionShouldUpdate(bool resultOk, const std::wstring &compW);
int compositionCursorUnits(const std::wstring &compW, LONG cp);
}

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace fs = std::filesystem;

class AIChatPaneTestAccess {
public:
    static std::shared_ptr<std::atomic<bool>> cancelFlag(const AIChatPane &pane)
    {
        return pane.m_cancelRequested;
    }
    static std::wstring logPath(const AIChatPane &pane)
    {
        return pane.chatLogPath();
    }
};

namespace {

class BlockingAiServer {
public:
    BlockingAiServer()
    {
        m_wsaOk = WSAStartup(MAKEWORD(2, 2), &m_wsa) == 0;
        if (!m_wsaOk) return;
        m_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_listen == INVALID_SOCKET) return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        int len = sizeof(addr);
        if (bind(m_listen, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 ||
            listen(m_listen, 1) != 0 ||
            getsockname(m_listen, reinterpret_cast<sockaddr *>(&addr), &len) != 0)
            return;
        m_port = ntohs(addr.sin_port);
        m_thread = std::thread([this] { run(); });
    }

    ~BlockingAiServer()
    {
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_release = true;
        }
        m_cv.notify_all();
        if (m_listen != INVALID_SOCKET) closesocket(m_listen);
        if (m_thread.joinable()) m_thread.join();
        if (m_wsaOk) WSACleanup();
    }

    bool started() const { return m_port != 0; }
    std::string endpoint() const
    {
        return "http://127.0.0.1:" + std::to_string(m_port) + "/v1/chat/completions";
    }
    bool waitForRequest(DWORD timeoutMs = 5000)
    {
        std::unique_lock<std::mutex> lk(m_mutex);
        return m_cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                             [this] { return m_requestSeen; });
    }
    bool waitForDone(DWORD timeoutMs = 5000)
    {
        std::unique_lock<std::mutex> lk(m_mutex);
        return m_cv.wait_for(lk, std::chrono::milliseconds(timeoutMs),
                             [this] { return m_done; });
    }
    void release()
    {
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_release = true;
        }
        m_cv.notify_all();
    }

private:
    static void readRequest(SOCKET s)
    {
        char buf[4096];
        size_t used = 0;
        while (used + 1 < sizeof(buf)) {
            const int got = recv(s, buf + used, static_cast<int>(sizeof(buf) - used - 1), 0);
            if (got <= 0) return;
            used += static_cast<size_t>(got);
            buf[used] = '\0';
            if (std::strstr(buf, "\r\n\r\n")) return;
        }
    }

    void run()
    {
        SOCKET client = accept(m_listen, nullptr, nullptr);
        if (client == INVALID_SOCKET) {
            signalDone();
            return;
        }
        readRequest(client);
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_requestSeen = true;
        }
        m_cv.notify_all();
        {
            std::unique_lock<std::mutex> lk(m_mutex);
            m_cv.wait_for(lk, std::chrono::seconds(5), [this] { return m_release; });
        }
        closesocket(client);
        signalDone();
    }

    void signalDone()
    {
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_done = true;
        }
        m_cv.notify_all();
    }

    WSADATA m_wsa{};
    bool m_wsaOk = false;
    SOCKET m_listen = INVALID_SOCKET;
    unsigned short m_port = 0;
    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_requestSeen = false;
    bool m_release = false;
    bool m_done = false;
};

Fl_Text_Editor *findTextEditor(Fl_Widget *widget)
{
    if (!widget) return nullptr;
    if (auto *editor = dynamic_cast<Fl_Text_Editor *>(widget)) return editor;
    if (auto *group = dynamic_cast<Fl_Group *>(widget)) {
        for (int i = 0; i < group->children(); ++i) {
            if (auto *editor = findTextEditor(group->child(i))) return editor;
        }
    }
    return nullptr;
}

void settleAiResult()
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) Fl::wait(0.01);
}

void test_destroy_cancels_inflight_ai_request(
    Config &cfg, const std::filesystem::path &logPath)
{
    BlockingAiServer server;
    CHECK(server.started());
    if (!server.started()) return;

    cfg.setAiKey("test-key");
    cfg.setAiModel("test-model");
    cfg.setAiEndpoint(server.endpoint().c_str());
    Theme theme;
    theme.load(cfg);

    std::unique_ptr<AIChatPane> pane(
        new AIChatPane(&cfg, &theme, 800, 600, logPath.wstring()));
    CHECK(AIChatPaneTestAccess::logPath(*pane) == logPath.wstring());
    if (AIChatPaneTestAccess::logPath(*pane) != logPath.wstring()) {
        pane.reset();
        return;
    }
    Fl_Text_Editor *input = findTextEditor(pane.get());
    CHECK(input != nullptr);
    if (!input) return;
    input->buffer()->text("cancel on close");
    Fl::e_keysym = FL_Enter;
    Fl::e_state = FL_CTRL;
    CHECK(pane->handle(FL_KEYDOWN) == 1);
    Fl::e_keysym = 0;
    Fl::e_state = 0;
    CHECK(server.waitForRequest());
    std::shared_ptr<std::atomic<bool>> cancelFlag =
        AIChatPaneTestAccess::cancelFlag(*pane);
    CHECK(cancelFlag && !cancelFlag->load());

    pane.reset();
    CHECK(cancelFlag && cancelFlag->load());
    server.release();
    CHECK(server.waitForDone());
    settleAiResult();
    std::error_code ec;
    CHECK(std::filesystem::exists(logPath, ec));
    if (std::filesystem::exists(logPath, ec)) {
        std::ifstream in(logPath, std::ios::binary);
        const std::string data((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        CHECK(data.find("cancel on close") != std::string::npos);
    }
}

static void test_ime_composition_decisions() {
    CHECK(!ImeInPlace::compositionShouldUpdate(false, L""));
    CHECK(!ImeInPlace::compositionShouldUpdate(true, L""));
    CHECK(ImeInPlace::compositionShouldUpdate(false, L"shijie"));
    CHECK(ImeInPlace::compositionShouldUpdate(true, L"shijie"));
    CHECK_EQ(ImeInPlace::compositionCursorUnits(L"shijie", -1), 6);
    CHECK_EQ(ImeInPlace::compositionCursorUnits(L"你shijie", -1), 9);
    CHECK_EQ(ImeInPlace::compositionCursorUnits(L"shijie", 2), 2);
}

} // namespace

int main() {
    // 便携：与 Pecia 入口一致，禁止 FLTK 核心在 exe 之外读写 prefs。
    // 构造控件会触发 Fl::option()，否则会在 %APPDATA%/%ProgramData% 下
    // 生成 fltk.org/fltk.prefs。必须在任何 FLTK 调用之前设置。
    Fl_Preferences::file_access(Fl_Preferences::APP_OK);
    Fl::visual(FL_DOUBLE | FL_RGB);

    // 启动序列必须与主窗口入口一致（见开发指南十节 §7）：
    // 少了这两步，工具窗会退回 FLTK 原始控件边框、中文字体也不枚举，
    // 测出来的"窗口"与用户看到的不再是同一个东西。两步都断言，防止空调用。
    Fl_Box_Draw_F *borderBefore = Fl::get_boxtype(FL_BORDER_BOX);
    const int fontCount = Fl::set_fonts("*");
    theme_registerBorderBox();
    CHECK(fontCount > 100);                                 // CJK 字体已枚举
    CHECK(Fl::get_boxtype(FL_BORDER_BOX) != borderBefore);  // 主题边框已安装

    Fl::scheme("gtk+");
    ui::g_smokeMode = true;   // no detached threads / blocking modal loops

    const fs::path scratch = fs::temp_directory_path() /
        ("pecia-ai-smoke-" + std::to_string(GetCurrentProcessId()) + "-" +
         std::to_string(GetTickCount64()));
    const fs::path logPath = scratch / "ai_chat.txt";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch, ec);
    CHECK(!ec);
    {
        Config cfg(scratch);
        initLayoutHeights(cfg);
        I18n::load("en");     // 只加载一次：失败也不重试，避免掩盖语言包缺失

        // ── AI chat ──
        {
            Theme theme;
            theme.load(cfg);
            AIChatPane win(&cfg, &theme, 800, 600, logPath.wstring());
            CHECK(win.w() > 0 && win.h() > 0);
            CHECK(AIChatPaneTestAccess::logPath(win) == logPath.wstring());
        }

        test_destroy_cancels_inflight_ai_request(cfg, logPath);
        test_ime_composition_decisions();
    }
    fs::remove_all(scratch, ec);

    if (test::failCount() == 0) {
        printf("test_ui_tool_smoke: AI chat pane constructed without crashing\n");
        return 0;
    }
    fprintf(stderr, "test_ui_tool_smoke: %d/%d checks FAILED\n",
            test::failCount(), test::checkCount());
    return 1;
}
