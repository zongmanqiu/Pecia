// Config.cpp - INI-backed persistent settings (cross-platform)
#include "Config.h"
#include "core/OpLog.h"
#include "PathUtils.h"

#include <FL/Fl.H>              // Fl::set_fonts / Fl::get_font_name
#include <FL/Enumerations.H>   // FL_COURIER
#include <FL/fl_string_functions.h>  // fl_strlcpy

#include <string.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctime>
#include <atomic>
#include <fstream>
#include <sstream>
#include <iterator>
#include <algorithm>
#include <map>

#include <functional>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

static const char *SECTION = "Settings";
static const int MAX_RECENT = 10;

// Keys removed from every new write. Keep this as the single list used by
// startup cleanup, disk-file merging and in-memory cleanup.
static constexpr const char *const kDeprecatedConfigKeys[] = {
    "ui_menu_indent_px", "font_id", "font_size",
    // m021 decoupled the AI chat window from the Lua console; a user who
    // once bound the removed button leaves the key behind.
    "shortcut.win.button.tolua",
    // m037 deleted the Lua console window: its size and its two button
    // bindings are nothing to bind any more.
    "lua_win_w", "lua_win_h",
    "shortcut.win.button.toai", "shortcut.win.button.saveas",
    // m037 (M1c): the AI chat is a pane in the right zone - it has no
    // size of its own to remember.
    "aichat_win_w", "aichat_win_h",
    // m040: the chat pane's button row is down to Clear + Send, so the
    // To-Document and API bindings have nothing left to bind.
    "shortcut.win.button.todoc", "shortcut.win.button.settings",
    // the console's help button is gone with it (m037); the action row
    // stayed in the table until m040, so the dialog offered a binding
    // that had nothing behind it.
    "shortcut.win.button.help"
};

static bool isDeprecatedConfigKey(const std::string &key) {
    for (const char *deprecated : kDeprecatedConfigKeys) {
        if (key == deprecated) return true;
    }
    return false;
}

namespace fs = std::filesystem;

namespace {

// settings.ini read-merge-replace transactions must be serialized across
// all Pecia processes sharing this executable directory. Waiting fails
// closed: no lock means no write, so m_dirtyKeys survives for a later retry.
class SettingsTransactionLock {
public:
#if defined(_WIN32)
    SettingsTransactionLock() {
        m_handle = CreateMutexW(nullptr, FALSE, L"Local\\Pecia.Settings");
        if (!m_handle) return;
        const DWORD r = WaitForSingleObject(m_handle, 10000);
        m_locked = (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED);
    }
    ~SettingsTransactionLock() {
        if (m_handle) {
            if (m_locked) ReleaseMutex(m_handle);
            CloseHandle(m_handle);
        }
    }
    bool locked() const { return m_locked; }
private:
    HANDLE m_handle = nullptr;
    bool m_locked = false;
#else
    // Pecia's supported multi-process platform is Windows. POSIX test runs
    // retain the existing single-host behavior; the in-process m_ioMutex
    // still serializes threads.
    SettingsTransactionLock() = default;
    bool locked() const { return true; }
#endif
};

#if defined(_WIN32)

constexpr DWORD kConfigPreserveAttrs =
    FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM |
    FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_TEMPORARY |
    FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED;

static std::wstring stripWin32ExtendedPrefix(std::wstring path) {
    if (path.compare(0, 8, L"\\\\?\\UNC\\") == 0)
        return L"\\\\" + path.substr(8);
    if (path.compare(0, 4, L"\\\\?\\") == 0)
        return path.substr(4);
    if (path.compare(0, 4, L"\\??\\") == 0)
        return path.substr(4);
    return path;
}

// V-28: resolve symlinks / reparse points to the final target so saves land
// in the target's directory (same volume for ReplaceFileW) and never replace
// the link itself. A plain path is returned unchanged.
static std::wstring resolveSaveTargetW(const std::wstring &input, bool &ok) {
    ok = true;
    const DWORD attrs = GetFileAttributesW(input.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
        return input;

    HANDLE h = CreateFileW(input.c_str(), FILE_READ_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        ok = false;
        return std::wstring();
    }
    std::wstring buf(1024, L'\0');
    DWORD got = GetFinalPathNameByHandleW(
        h, &buf[0], static_cast<DWORD>(buf.size()),
        FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (got >= buf.size()) {
        buf.assign(static_cast<size_t>(got) + 1, L'\0');
        got = GetFinalPathNameByHandleW(
            h, &buf[0], static_cast<DWORD>(buf.size()),
            FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    CloseHandle(h);
    if (got == 0 || got >= buf.size()) {
        ok = false;
        return std::wstring();
    }
    buf.resize(got);
    std::wstring resolved = stripWin32ExtendedPrefix(std::move(buf));
    if (resolved.empty()) {
        ok = false;
        return std::wstring();
    }
    return resolved;
}

#endif

} // namespace

static bool backupUnreadableConfig(const fs::path &source, fs::path &backup) {
    static std::atomic<unsigned long> s_backupSeq{0};
    const unsigned long seq = ++s_backupSeq;
    unsigned long pid = 0;
#if defined(_WIN32)
    pid = static_cast<unsigned long>(::GetCurrentProcessId());
#endif
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char stamp[32] = "unknown";
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &local);

    for (unsigned long attempt = 0; attempt < 100; ++attempt) {
        fs::path candidate = source;
        candidate += ".failed." + std::string(stamp) + "." +
                     std::to_string(pid) + "." + std::to_string(seq + attempt);
        std::error_code ec;
        if (fs::exists(candidate, ec)) continue;
#if defined(_WIN32)
        if (!::MoveFileExW(source.wstring().c_str(), candidate.wstring().c_str(),
                           MOVEFILE_WRITE_THROUGH))
            return false;
#else
        fs::rename(source, candidate, ec);
        if (ec) return false;
#endif
        backup = std::move(candidate);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

fs::path Config::getExeDir() const {
    // NOTE: must use pathutil::exeDirPath(), not fs::path(exeDir()).
    // fs::path(const std::string&) decodes bytes as the ANSI codepage, so a
    // UTF-8 exeDir() would be mojibake'd on Chinese paths (see PathUtils.h).
    return pathutil::exeDirPath();
}

void Config::refreshFileTime() {
    std::error_code ec;
    auto t = fs::last_write_time(m_iniPath, ec);
    if (ec) {
        m_lastWriteTime = fs::file_time_type{};
    } else {
        m_lastWriteTime = t;
    }
}

// ---------------------------------------------------------------------------
// INI escaping (V-32#3): keys can contain '=' (e.g. shortcut.script.my=tool)
// and values can contain newlines or leading/trailing whitespace. Encode only
// those characters with %XX so ordinary keys and Windows paths (C:\new, %s)
// stay byte-identical. Decoding is single-pass and leaves unknown %XX alone.
// ---------------------------------------------------------------------------
static std::string encodeConfigKey(const std::string &key) {
    std::string out;
    out.reserve(key.size() + 8);
    for (unsigned char c : key) {
        if (c == '%') out += "%25";
        else if (c == '=') out += "%3D";
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

static std::string decodeConfigKey(const std::string &key) {
    std::string out;
    out.reserve(key.size());
    for (size_t i = 0; i < key.size();) {
        if (key[i] == '%' && i + 2 < key.size()) {
            const char h = key[i + 1], l = key[i + 2];
            if (h == '3' && (l == 'D' || l == 'd')) {
                out.push_back('=');
                i += 3;
                continue;
            }
            if (h == '2' && l == '5') {
                out.push_back('%');
                i += 3;
                continue;
            }
        }
        out.push_back(key[i]);
        ++i;
    }
    return out;
}

static std::string encodeConfigValue(const std::string &value) {
    size_t leadEnd = 0;
    while (leadEnd < value.size() &&
           (value[leadEnd] == ' ' || value[leadEnd] == '\t'))
        ++leadEnd;
    size_t trailStart = value.size();
    while (trailStart > 0 &&
           (value[trailStart - 1] == ' ' || value[trailStart - 1] == '\t'))
        --trailStart;

    std::string out;
    out.reserve(value.size() + 8);
    for (size_t i = 0; i < value.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(value[i]);
        if (c == '%') out += "%25";
        else if (c == '\r') out += "%0D";
        else if (c == '\n') out += "%0A";
        else if ((c == ' ' || c == '\t') &&
                 (i < leadEnd || i >= trailStart)) {
            out += (c == ' ') ? "%20" : "%09";
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

static std::string decodeConfigValue(const std::string &value) {
    std::string v = value;
    std::string lead, trail;
    // Boundary whitespace is encoded only at the two ends. Interior %20/%09
    // are left untouched so URL-encoded text keeps its meaning.
    auto takeLead = [&](const char *token, char ch) {
        while (v.size() >= 3 && v.compare(0, 3, token) == 0) {
            lead.push_back(ch);
            v.erase(0, 3);
        }
    };
    auto takeTrail = [&](const char *token, char ch) {
        while (v.size() >= 3 && v.compare(v.size() - 3, 3, token) == 0) {
            trail.insert(trail.begin(), ch);
            v.erase(v.size() - 3);
        }
    };
    for (;;) {
        const size_t before = v.size();
        takeLead("%20", ' ');
        takeLead("%09", '\t');
        takeTrail("%20", ' ');
        takeTrail("%09", '\t');
        if (v.size() == before) break;
    }

    std::string mid;
    mid.reserve(v.size());
    for (size_t i = 0; i < v.size();) {
        if (v[i] == '%' && i + 2 < v.size()) {
            const char h = v[i + 1], l = v[i + 2];
            if (h == '2' && l == '5') { mid.push_back('%'); i += 3; continue; }
            if (h == '0' && l == 'A') { mid.push_back('\n'); i += 3; continue; }
            if (h == '0' && l == 'D') { mid.push_back('\r'); i += 3; continue; }
        }
        mid.push_back(v[i]);
        ++i;
    }
    return lead + mid + trail;
}

// ---------------------------------------------------------------------------
// INI load / save (platform-agnostic, no Win32 dependency)
// ---------------------------------------------------------------------------

bool Config::loadAll(std::vector<std::pair<std::string, std::string>> &entries) {
    entries.clear();
    std::error_code ec;
    const bool exists = fs::exists(m_iniPath, ec);
    if (ec) return false;
    if (!exists) return true;
    std::ifstream in(m_iniPath, std::ios::binary);
    if (!in.is_open()) return false;

    // UTF-16 (BOM FF FE / FE FF) is not an INI we can parse: treat it as
    // corrupted so initFromDisk takes the backup-and-recover path (matches the
    // HISTORY promise). UTF-8 BOM is a normal hand-edited file: strip it on
    // the first line so its keys still load instead of being overwritten.
    {
        unsigned char b0 = 0, b1 = 0;
        if (in.get((char &)b0) && in.get((char &)b1)) {
            if ((b0 == 0xFF && b1 == 0xFE) || (b0 == 0xFE && b1 == 0xFF))
                return false;
        }
        in.clear();
        in.seekg(0, std::ios::beg);
    }

    // V-32#1: normalize CRLF and lone CR to LF before line splitting. A
    // CR-only settings.ini used to become one giant line, fail the [Settings]
    // section check and get backed up + reset to defaults.
    std::string raw((std::istreambuf_iterator<char>(in)),
                    std::istreambuf_iterator<char>());
    if (in.bad()) return false;
    std::string content;
    content.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == '\r') {
            if (i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
            content.push_back('\n');
        } else {
            content.push_back(c);
        }
    }
    std::istringstream lines(content);

    std::vector<std::pair<std::string, std::string>> parsed;
    bool inSection = false;
    bool firstLine = true;
    bool meaningfulLine = false;
    bool sawSettingsSection = false;
    std::string line;
    while (std::getline(lines, line)) {
        if (firstLine) {
            firstLine = false;
            if (line.size() >= 3 && (unsigned char)line[0] == 0xEF &&
                (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF)
                line.erase(0, 3);   // UTF-8 BOM from a hand-edited file
        }

        // Trim the WHOLE line before recognizing a section. Otherwise
        // "[Settings] " never reaches the parser and every following key is
        // ignored while loadAll() still reports a successful empty load.
        auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\r'; };
        size_t begin = 0;
        while (begin < line.size() && isSpace(line[begin])) ++begin;
        size_t end = line.size();
        while (end > begin && isSpace(line[end - 1])) --end;
        line = line.substr(begin, end - begin);

        // Skip blank lines and comments (including indented comments).
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        meaningfulLine = true;

        if (line.front() == '[') {
            // A section header must end with ']' after whole-line trimming.
            // Headers other than [Settings] are ignored: Pecia is the only
            // writer of this file, so unknown sections cannot hold data this
            // version must preserve. Treating them as unreadable used to reset
            // every setting just because one stray section was present.
            if (line.size() < 2 || line.back() != ']') {
                inSection = false;
                continue;
            }
            std::string sec = line.substr(1, line.size() - 2);
            size_t sb = 0;
            while (sb < sec.size() && (sec[sb] == ' ' || sec[sb] == '\t')) ++sb;
            size_t se = sec.size();
            while (se > sb && (sec[se - 1] == ' ' || sec[se - 1] == '\t')) --se;
            sec = sec.substr(sb, se - sb);
            inSection = sec.size() == std::string(SECTION).size();
            if (inSection) {
                for (size_t k = 0; k < sec.size(); ++k) {
                    const unsigned char a = static_cast<unsigned char>(sec[k]);
                    const unsigned char b = static_cast<unsigned char>(SECTION[k]);
                    if (tolower(a) != tolower(b)) { inSection = false; break; }
                }
            }
            if (inSection) {
                sawSettingsSection = true;
            }
            continue;
        }

        // Anything outside [Settings] is ignored rather than fatal.
        if (!inSection) {
            continue;
        }

        // key=value. A malformed non-comment line is skipped for the same
        // reason: losing one unparsable line is preferable to discarding the
        // whole configuration into a .failed backup.
        auto eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        std::string key = line.substr(0, eq);
        std::string value = line.substr(eq + 1);

        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        size_t ks = 0;
        while (ks < key.size() && (key[ks] == ' ' || key[ks] == '\t')) ++ks;
        key = key.substr(ks);

        while (!value.empty() && (value.back() == ' ' || value.back() == '\t'))
            value.pop_back();
        size_t vs = 0;
        while (vs < value.size() && (value[vs] == ' ' || value[vs] == '\t')) ++vs;
        value = value.substr(vs);

        if (key.empty()) {
            continue;
        }
        parsed.emplace_back(decodeConfigKey(key), decodeConfigValue(value));
    }
    if (lines.bad() || (!lines.eof() && lines.fail())) return false;
    if (in.bad()) return false;

    // A zero-byte/whitespace/comment-only file may be initialized normally.
    // Non-empty content with no valid [Settings] section at all is not an
    // empty configuration (likely another program's file): report failure so
    // the caller backs it up instead of overwriting it with defaults.
    if (meaningfulLine && !sawSettingsSection)
        return false;

    entries.swap(parsed);
    return true;
}

Config::LoadRecovery Config::takeLoadRecovery() {
    LoadRecovery result = m_loadRecovery;
    m_loadRecovery = {};
    return result;
}

// Chinese one-line description of a settings.ini key, written as a "# "
// comment line directly above the key when saveAll() writes the file, so a
// user opening settings.ini can see what each parameter does. Unknown keys
// return nullptr (no comment). The parser already ignores '#' lines.
static const char *configKeyDesc(const char *key) {
    if (!key) return nullptr;
    if (strcmp(key,"ai_api_key")==0) return "大模型 API 密钥（留空不发请求）";
    if (strcmp(key,"ai_endpoint")==0) return "大模型接口地址";
    if (strcmp(key,"ai_model")==0) return "大模型名称";
    if (strcmp(key,"always_on_top")==0) return "窗口是否总是置顶 (1=是 0=否)";
    if (strcmp(key,"auto_indent")==0) return "是否自动缩进 (1=是 0=否)";
    if (strcmp(key,"auto_preview_md")==0) return "打开 .md/.markdown 文件时自动开启预览 (1=是 0=否)";
    if (strcmp(key,"auto_save_interval")==0) return "自动保存间隔（秒）";
    if (strcmp(key,"bar_height")==0) return "标题栏/工具栏高度（像素）";
    if (strcmp(key,"btn_height")==0) return "按钮高度（像素）";
    if (strcmp(key,"cleanup_temp_old")==0) return "退出时清理 7 天前的临时文件 (1=是 0=否)";
    if (strcmp(key,"detect_urls")==0) return "是否自动识别并高亮网址 (1=是 0=否)";
    if (strcmp(key,"paste_media_path")==0) return "粘贴图片/文件时插入路径并复制素材到文档目录 (1=是 0=否)";
    if (strcmp(key,"dialog_pad")==0) return "对话框内容边距（像素）";
    if (strcmp(key,"editor_font")==0) return "编辑器字体名";
    if (strcmp(key,"editor_zoom_size")==0) return "编辑区缩放字号（0=未缩放，跟随界面字号）";
    if (strcmp(key,"expand_tabs_on_save")==0) return "保存时是否把 Tab 转为空格 (1=是 0=否)";
    if (strcmp(key,"fixed_startup_doc")==0) return "无其它 Pecia 进程时，启动直接打开 exe 同级目录的 Test.txt (1=是 0=否)";
    if (strcmp(key,"highlight_current_line")==0) return "是否高亮当前行 (1=是 0=否)";
    if (strcmp(key,"lang")==0) return "界面语言 (en / zh-CN)";
    if (strcmp(key,"last_dir")==0) return "上次打开/保存文件的目录";
    if (strcmp(key,"line_numbers")==0) return "是否显示行号 (1=是 0=否)";
    if (strcmp(key,"long_line_marker")==0) return "长行标记列数 (0=关闭)";
    if (strcmp(key,"multi_tab")==0) return "是否启用多标签页 (1=是 0=否)";
    if (strcmp(key,"preview_auto_refresh")==0) return "Markdown 预览自动刷新间隔（毫秒，0=关闭）";
    if (strcmp(key,"preview_scroll_sync")==0) return "预览与编辑滚动是否同步 (1=是 0=否)";
    if (strcmp(key,"rounded_corners")==0) return "窗口圆角 (1=圆角 0=直角; Win8/10/11 通用)";
    if (strcmp(key,"window_shadow")==0)  return "窗口外发光/阴影 (1=开启 0=关闭; 所有 Pecia 窗口)";
    if (strcmp(key,"scheme")==0) return "FLTK 界面风格 (gtk+)";
    if (strcmp(key,"search_engine_url")==0) return "搜索引擎 URL 模板（%s 为选中内容）";
    if (strcmp(key,"show_statusbar")==0) return "是否显示状态栏 (1=是 0=否)";
    if (strcmp(key,"show_toolbar")==0) return "是否显示脚本/工具栏 (1=是 0=否)";
    if (strcmp(key,"show_whitespace")==0) return "是否显示空格符号 (1=是 0=否)";
    if (strcmp(key,"tab_width")==0) return "Tab 宽度（空格数）";
    if (strcmp(key,"text_bar_height")==0) return "文字栏高度（像素）";
    if (strcmp(key,"theme.name")==0) return "当前主题名（颜色见 theme/ 文件夹，如 light/dark/green）";
    if (strcmp(key,"trim_ending_blank")==0) return "保存时是否删除行尾多余空行 (1=是 0=否)";
    if (strcmp(key,"trim_leading_blank")==0) return "保存时是否删除行首空行 (1=是 0=否)";
    if (strcmp(key,"trim_trailing_whitespace")==0) return "保存时是否删除行尾空白 (1=是 0=否)";
    if (strcmp(key,"ui_font_size")==0) return "界面字号";
    if (strcmp(key,"update_source")==0) return "检查更新使用的源 (0=Gitee 1=GitHub)";
    if (strcmp(key,"update_url_gitee")==0) return "Gitee 更新清单 update.json 地址（空=禁用该源）";
    if (strcmp(key,"update_url_github")==0) return "GitHub 更新清单 update.json 地址（空=禁用该源）";
    if (strcmp(key,"win_x")==0) return "主窗口 X 坐标";
    if (strcmp(key,"win_y")==0) return "主窗口 Y 坐标";
    if (strcmp(key,"win_w")==0) return "主窗口宽度";
    if (strcmp(key,"win_h")==0) return "主窗口高度";
    if (strcmp(key,"win_flags")==0) return "主窗口标志位";
    if (strcmp(key,"main_win_w")==0) return "主窗口宽度";
    if (strcmp(key,"main_win_h")==0) return "主窗口高度";
    if (strcmp(key,"main_win_x")==0) return "主窗口 X 坐标（上次退出时的位置）";
    if (strcmp(key,"main_win_y")==0) return "主窗口 Y 坐标（上次退出时的位置）";
    if (strcmp(key,"main_win_max")==0) return "上次退出时是否最大化 (1=是 0=否)";
    if (strcmp(key,"wrap")==0) return "是否自动换行 (1=是 0=否)";
    return nullptr;
}

std::string Config::lastSaveError() const {
    std::lock_guard<std::mutex> lock(m_ioMutex);
    return m_lastSaveError;
}

void Config::setLastSaveError(const std::string &error) {
    m_lastSaveError = error;
}

void Config::saveAll() {
    std::lock_guard<std::mutex> lock(m_ioMutex);
    saveAllLocked();
}

bool Config::saveAllLocked() {
    if (m_readOnlyProbe) {
        setLastSaveError({});
        return true;   // 临时只读探测：绝不写 settings.ini
    }
    if (m_writeBlocked) {
        setLastSaveError("configuration writes are blocked until the file can be read");
        return false;
    }

    // Make sure the parent directory exists. On a normal install the
    // exe lives in its own directory which is already there, but for
    // portability (and to support things like running from a build
    // folder that was just created) we create it if missing.
    std::error_code ec;
    fs::create_directories(m_iniPath.parent_path(), ec);
    ec.clear();

    // Merge strategy: settings.ini is shared by several processes. Only
    // keys this process actually modified (m_dirtyKeys) may overwrite
    // the on-disk value; every other key keeps the current file content.
    // This prevents a stale in-memory snapshot from clobbering settings
    // another process just wrote (e.g. the AI window must never reset
    // the UI language back to English).
    // Deprecated keys are filtered from both disk and m_entries below.
    SettingsTransactionLock transaction;
    if (!transaction.locked()) {
        setLastSaveError("timed out waiting for the settings transaction lock");
        return false;
    }

    const bool fileExists = fs::exists(m_iniPath, ec);
    if (ec) {
        setLastSaveError("cannot inspect settings.ini: " + ec.message());
        return false;
    }
    std::map<std::string, std::string> merged;
    if (fileExists) {
        std::vector<std::pair<std::string, std::string>> disk;
        if (!loadAll(disk)) {
            setLastSaveError("settings.ini cannot be safely merged; refusing to replace it");
            return false;
        }
        for (auto &kv : disk) {
            if (!isDeprecatedConfigKey(kv.first))
                merged[kv.first] = kv.second;
        }
    }
    for (auto &kv : m_entries) {
        if (isDeprecatedConfigKey(kv.first)) continue;
        // Write whitelist (AI process): only touch the allowed keys.
        // Ignored when the file does not exist so a full default file
        // is generated from scratch.
        if (!m_writeWhitelist.empty() && fileExists &&
            std::find(m_writeWhitelist.begin(), m_writeWhitelist.end(),
                      kv.first) == m_writeWhitelist.end()) {
            continue;
        }
        const bool dirty = m_dirtyKeys.count(kv.first) != 0;
        if (dirty) {
            merged[kv.first] = kv.second;
        } else if (!fileExists && merged.find(kv.first) == merged.end()) {
            // First creation only: seed the complete default file. Once a
            // disk file exists, non-dirty memory must never resurrect a key
            // absent from the freshly merged disk (another process may have
            // written/removed it after this instance's startup snapshot).
            merged[kv.first] = kv.second;
        }
    }
    // NOTE: m_dirtyKeys is cleared only after the file was actually
    // replaced (end of this function). Clearing it here would mark the
    // pending changes as saved even when the open/write/rename below
    // fails, letting the next saveAll() overwrite them with the disk
    // values.

    // Atomic replace: write to a temp file first, then rename over the
    // real path. Other processes watch this file with
    // FindFirstChangeNotification, which fires the moment the first byte
    // is written - without the rename they would reload a half-written
    // file and lose keys (e.g. lang, reverting the UI to English).
    // The temp name is unique per save (pid + sequence): the old fixed
    // ".tmp" name let concurrent processes clobber each other's temp file
    // mid-write.
    static std::atomic<unsigned long> s_saveSeq{0};
    unsigned long seq = ++s_saveSeq;
    unsigned long pid = 0;
#if defined(_WIN32)
    pid = (unsigned long)GetCurrentProcessId();
#endif
    // V-28: put the temp file next to the resolved target so ReplaceFileW
    // stays on the same volume and a symlink at m_iniPath stays untouched.
    fs::path targetPath = m_iniPath;
#if defined(_WIN32)
    bool resolveOk = true;
    const std::wstring wResolved = resolveSaveTargetW(m_iniPath.wstring(), resolveOk);
    if (!resolveOk) {
        setLastSaveError("cannot resolve settings.ini reparse point");
        return false;
    }
    targetPath = fs::path(wResolved);
#endif
    fs::path tmpPath = targetPath;
    tmpPath += ".tmp." + std::to_string(pid) + "." + std::to_string(seq);
    std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        setLastSaveError("cannot create temporary settings file");
        return false;
    }
    out << "[" << SECTION << "]\n";
    for (const auto &kv : merged) {
        if (const char *desc = configKeyDesc(kv.first.c_str()))
            out << "# " << desc << "\n";
        out << encodeConfigKey(kv.first) << "=" << encodeConfigValue(kv.second) << "\n";
    }
    out.flush();
    bool writeOk = out.good();
    out.close();
    if (!writeOk) {
        // Write failed (disk full / antivirus lock): do NOT overwrite
        // settings.ini with a truncated/empty temp file, which would
        // silently destroy all settings (incl. the API key).
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        setLastSaveError("failed to write the temporary settings file");
        return false;
    }

    bool replaced = false;
    unsigned long winError = 0;
#if defined(_WIN32)
    const std::wstring wTmp = tmpPath.wstring();
    const std::wstring wTarget = targetPath.wstring();
    // Readers use ordinary ifstream shares, which can briefly block delete/
    // rename even though the writer transaction lock is held. Retry only
    // transient sharing/lock conflicts; never bypass them with a truncate.
    for (int attempt = 0; attempt < 20; ++attempt) {
        const DWORD attrs = GetFileAttributesW(wTarget.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            // Target does not exist: atomic creation. Without
            // MOVEFILE_REPLACE_EXISTING a link appearing mid-race cannot be
            // silently overwritten.
            if (MoveFileExW(wTmp.c_str(), wTarget.c_str(),
                            MOVEFILE_WRITE_THROUGH)) {
                replaced = true;
                break;
            }
            winError = ::GetLastError();
        } else if (attrs & FILE_ATTRIBUTE_READONLY) {
            // Keep the existing read-only failure contract.
            winError = ERROR_ACCESS_DENIED;
            break;
        } else {
            const DWORD preserve = attrs & kConfigPreserveAttrs;
            if (preserve) SetFileAttributesW(wTmp.c_str(), preserve);
            // ReplaceFileW preserves the original DACL, creation time and
            // streams while swapping the contents atomically.
            if (ReplaceFileW(wTarget.c_str(), wTmp.c_str(), nullptr,
                             0, nullptr, nullptr)) {
                if (preserve) {
                    const DWORD cur = GetFileAttributesW(wTarget.c_str());
                    if (cur != INVALID_FILE_ATTRIBUTES &&
                        (cur & preserve) != preserve)
                        SetFileAttributesW(wTarget.c_str(), cur | preserve);
                }
                replaced = true;
                break;
            }
            winError = ::GetLastError();
        }
        if ((winError != ERROR_SHARING_VIOLATION &&
             winError != ERROR_LOCK_VIOLATION &&
             winError != ERROR_UNABLE_TO_REMOVE_REPLACED &&
             winError != ERROR_UNABLE_TO_MOVE_REPLACEMENT &&
             winError != ERROR_UNABLE_TO_MOVE_REPLACEMENT_2) || attempt == 19)
            break;
        ::Sleep(25);
    }
#else
    ec.clear();
    fs::rename(tmpPath, targetPath, ec);
    if (!ec) replaced = true;
#endif
    if (!replaced) {
        // Never fall back to truncating the real INI in place: that reopens
        // the partial-write window atomic replacement exists to close.
        // The original file remains intact and dirty keys stay pending for
        // the next retry (after the locking process exits, for example).
        std::error_code rmEc;
        fs::remove(tmpPath, rmEc);
        setLastSaveError("atomic settings replace failed (error " +
                         std::to_string(winError) +
                         "); pending changes were retained");
        return false;
    }

    m_dirtyKeys.clear();
    for (const char *deprecated : kDeprecatedConfigKeys)
        m_entries.erase(deprecated);
    setLastSaveError({});
    refreshFileTime();
    return true;
}

void Config::setWriteWhitelist(std::initializer_list<const char *> keys) {
    m_writeWhitelist.clear();
    for (const char *k : keys) m_writeWhitelist.push_back(k ? k : "");
}

void Config::mergeDiskEntries(
    const std::vector<std::pair<std::string, std::string>>& disk) {
    const bool recovering = m_writeBlocked;
    for (const auto &kv : disk) {
        if (isDeprecatedConfigKey(kv.first)) continue;
        const bool sessionChange = m_dirtyKeys.count(kv.first) &&
                                   !m_defaultDirtyKeys.count(kv.first);
        if (!sessionChange) m_entries[kv.first] = kv.second;
    }
    for (const char *deprecated : kDeprecatedConfigKeys)
        m_entries.erase(deprecated);
    if (recovering) {
        m_defaultDirtyKeys.clear();
        m_writeBlocked = false;
    }
}

void Config::reloadFromDisk() {
    std::lock_guard<std::mutex> lock(m_ioMutex);
    SettingsTransactionLock transaction;
    if (!transaction.locked()) return;
    std::vector<std::pair<std::string, std::string>> disk;
    if (!loadAll(disk)) return;
    mergeDiskEntries(disk);
}

// ---------------------------------------------------------------------------
// Read / write helpers
//
// All settings are cached in an in-memory std::map (m_entries). Each
// getter does a single map lookup; each setter updates the map and
// rewrites the entire INI file. The full rewrite is fast (a few dozen
// lines) and avoids the partial-write race that bit-by-bit updates
// would have across multiple processes / windows.
// ---------------------------------------------------------------------------

int Config::readInt(const char *key, int fallback) const {
    std::lock_guard<std::mutex> lock(m_ioMutex);
    auto it = m_entries.find(key);
    if (it == m_entries.end()) return fallback;
    try {
        return std::stoi(it->second);
    } catch (...) {
        return fallback;
    }
}

void Config::readStr(const char *key, char *buf, int len, const char *fallback) const {
    std::lock_guard<std::mutex> lock(m_ioMutex);
    auto it = m_entries.find(key);
    if (it == m_entries.end()) {
        fl_strlcpy(buf, fallback ? fallback : "", len);
        return;
    }
    fl_strlcpy(buf, it->second.c_str(), len);
}

void Config::writeInt(const char *key, int value) {
    std::lock_guard<std::mutex> lock(m_ioMutex);
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", value);
    m_entries[key] = buf;
    m_dirtyKeys.insert(key);
    m_defaultDirtyKeys.erase(key);
    saveAllLocked();
}

void Config::writeStr(const char *key, const char *value) {
    std::lock_guard<std::mutex> lock(m_ioMutex);
    m_entries[key] = value ? value : "";
    m_dirtyKeys.insert(key);
    m_defaultDirtyKeys.erase(key);
    saveAllLocked();
}

bool Config::validateKey(const char *key, int fallback, int minVal, int maxVal) {
    auto it = m_entries.find(key);
    if (it == m_entries.end()) {
        // Missing key — insert default.
        m_entries[key] = std::to_string(fallback);
        m_dirtyKeys.insert(key);
        return true;
    }
    if (minVal == 0 && maxVal == 0) return false;  // string key, no range check
    // Parse and validate.
    int val = 0;
    try { val = std::stoi(it->second); }
    catch (...) { val = fallback - 1; }  // force repair on parse failure
    if (val < minVal || val > maxVal) {
        m_entries[key] = std::to_string(fallback);
        m_dirtyKeys.insert(key);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

static std::filesystem::path &defaultConfigDirOverride()
{
    static std::filesystem::path dir;
    return dir;
}

void Config::setDefaultDirForTests(const std::filesystem::path &configDir)
{
    defaultConfigDirOverride() = configDir;
}

Config::Config() {
    const std::filesystem::path root = defaultConfigDirOverride();
    m_iniPath = (root.empty() ? getExeDir() : root) / "settings.ini";
    m_recentFilePath = (root.empty() ? getExeDir() : root) / "recent file.ini";
    initFromDisk(false);
}

// Short-lived read-only dialogs: same paths as Config(), but a failed read
// must not rename/overwrite the user's settings.ini (P2#7).
Config::Config(ReadOnlyProbe) {
    const std::filesystem::path root = defaultConfigDirOverride();
    m_iniPath = (root.empty() ? getExeDir() : root) / "settings.ini";
    m_recentFilePath = (root.empty() ? getExeDir() : root) / "recent file.ini";
    m_readOnlyProbe = true;
    initFromDisk(true);
}

// Test hook: point the config at a scratch directory so unit tests never
// touch the real settings.ini next to Pecia.exe.
Config::Config(const fs::path &configDir) {
    m_iniPath = configDir / "settings.ini";
    m_recentFilePath = configDir / "recent file.ini";
    initFromDisk(false);
}

void Config::initFromDisk(bool readOnlyProbe) {
    // Startup validation and its default repair are also a read-merge-write
    // transaction. Without the same lock as saveAll(), two processes starting
    // together could validate against stale snapshots and overwrite each
    // other's newly written values. Read-only probes never repair/write, but
    // taking the lock also avoids reading during another writer's replace.
    SettingsTransactionLock transaction;
    const bool transactionLocked = transaction.locked();
    if (!transactionLocked && !readOnlyProbe) {
        m_writeBlocked = true;
        m_loadRecovery.failed = true;
    }

    // Step 1: Load existing INI entries from disk.
    std::error_code ec;
    bool fileExisted = fs::exists(m_iniPath, ec);
    std::vector<std::pair<std::string, std::string>> entries;
    if (ec) {
        if (!readOnlyProbe) m_loadRecovery.failed = true;
        m_writeBlocked = true;
    } else if (fileExisted) {
        if (!loadAll(entries)) {
            // Read-only probes never touch the real file: no backup/rename,
            // no defaults written, no recovery reported. Keep values in
            // memory only and block writes.
            if (readOnlyProbe) {
                m_writeBlocked = true;
            } else {
                m_loadRecovery.failed = true;
                if (transactionLocked &&
                    backupUnreadableConfig(m_iniPath, m_loadRecovery.backupPath)) {
                    m_loadRecovery.backupCreated = true;
                    fileExisted = false;
                } else {
                    m_writeBlocked = true;
                }
            }
        }
    }
    // V-32#2: duplicate keys must use the same last-wins semantics as the
    // save merge and watcher merge (operator[]) instead of map::insert,
    // which silently kept the FIRST value at startup.
    for (auto &kv : entries) {
        m_entries[kv.first] = std::move(kv.second);
    }

    // Step 2: Ensure all known keys exist with valid values.
    // If the file didn't exist, this generates the default file.
    // If keys are missing or invalid, they get repaired.
    bool needSave = !fileExisted;
    needSave |= validateKey("ui_font_size",  16,         10, 24);
    needSave |= validateKey("wrap",          1,          0,  1);
    needSave |= validateKey("line_numbers",  1,          0,  1);
    needSave |= validateKey("dialog_pad",    16,         0,  64);
    needSave |= validateKey("bar_height",    32,         20, 48);
    needSave |= validateKey("btn_height",    24,         16, 40);
    needSave |= validateKey("text_bar_height", 24,      16, 32);
    needSave |= validateKey("tab_width",     kDefaultTabWidth,
                             kMinTabWidth, kMaxTabWidth);
    needSave |= validateKey("auto_indent",   0,          0,  1);
    needSave |= validateKey("show_statusbar",1,          0,  1);
    needSave |= validateKey("multi_tab",     0,          0,  1);
    needSave |= validateKey("always_on_top", 0,          0,  1);
    needSave |= validateKey("rounded_corners", 0,        0,  1);
    // Default on: the glow is part of the window look, not an extra.
    needSave |= validateKey("window_shadow",   1,        0,  1);
    needSave |= validateKey("long_line_marker", 0,       0,  999);
    needSave |= validateKey("highlight_current_line", 1, 0, 1);
    needSave |= validateKey("show_whitespace", 1,        0,  1);
    needSave |= validateKey("trim_trailing_whitespace", 0, 0, 1);
    needSave |= validateKey("trim_leading_blank", 0,        0,  1);
    needSave |= validateKey("trim_ending_blank", 0,        0,  1);
    needSave |= validateKey("expand_tabs_on_save", 0,      0,  1);
    // Same 0..3600 window as getAutoSaveInterval()/setAutoSaveInterval():
    // a hand-edited 600 used to be reset to the default on next startup.
    needSave |= validateKey("auto_save_interval", 30,    0, 3600);
    needSave |= validateKey("detect_urls",   1,          0,  1);
    needSave |= validateKey("paste_media_path", 0,       0,  1);
    needSave |= validateKey("fixed_startup_doc", 0,      0,  1);

    // AI chat configuration (endpoint URL / model / API key) - ensure the
    // keys always exist in settings.ini so the AI chat tool reads them
    // from there. The key is a string (empty by default: user must fill
    // it in); endpoint/model get their defaults.
    if (m_entries.find("ai_endpoint") == m_entries.end()) {
        m_entries["ai_endpoint"] = Config::kDefaultAiEndpoint;
        m_dirtyKeys.insert("ai_endpoint");
        needSave = true;
    }
    if (m_entries.find("ai_model") == m_entries.end()) {
        m_entries["ai_model"] = Config::kDefaultAiModel;
        m_dirtyKeys.insert("ai_model");
        needSave = true;
    }
    if (m_entries.find("ai_api_key") == m_entries.end()) {
        m_entries["ai_api_key"] = "";
        m_dirtyKeys.insert("ai_api_key");
        needSave = true;
    }

    // Update manifest URLs get seeded (not left absent) so the user can see and
    // edit what the check actually uses; an empty value means "source disabled".
    if (m_entries.find("update_url_gitee") == m_entries.end()) {
        m_entries["update_url_gitee"] =
            "https://gitee.com/qiuzongman/pecia/raw/main/docs/update.json";
        m_dirtyKeys.insert("update_url_gitee");
        needSave = true;
    }
    if (m_entries.find("update_url_github") == m_entries.end()) {
        m_entries["update_url_github"] =
            "https://raw.githubusercontent.com/zongmanqiu/Pecia/refs/heads/main/docs/update.json";
        m_dirtyKeys.insert("update_url_github");
        needSave = true;
    }
    needSave |= validateKey("update_source", 0, 0, 1);

    // Remove every deprecated key, not just the original font trio. The
    // save merge filters the same list from disk so a stale value cannot be
    // reinserted after this in-memory erase.
    for (const char *deprecated : kDeprecatedConfigKeys) {
        if (m_entries.erase(deprecated) > 0) needSave = true;
    }

    if (m_writeBlocked) m_defaultDirtyKeys = m_dirtyKeys;
    if (needSave) saveAllLocked();

    refreshFileTime();
    recentLoad();
}

Config::~Config() {
    // Retire the awake token first: a notification already sitting in FLTK's
    // awake queue (there is no Fl::remove_awake) must not reach a half-dead
    // config whose owner window is gone. Then join the watcher.
    m_alive->alive.store(false);
    // Ensure the watcher thread is always stopped before destruction.
    // If startWatcher() was never called this is a no-op.
    stopWatcher();

    // Make sure any in-memory state is on disk. (saveAll already runs
    // on every write, so this is just a safety net.)
    {
        std::lock_guard<std::mutex> lock(m_ioMutex);
        if (!m_entries.empty()) saveAllLocked();
    }
}

// ---------------------------------------------------------------------------
// File-change detection
// ---------------------------------------------------------------------------

bool Config::checkChanged() {
    std::lock_guard<std::mutex> lock(m_ioMutex);
    std::error_code ec;
    auto t = fs::last_write_time(m_iniPath, ec);
    if (ec) return false;
    return t != m_lastWriteTime;
}

void Config::reload() {
    std::lock_guard<std::mutex> lock(m_ioMutex);
    SettingsTransactionLock transaction;
    if (!transaction.locked()) return;
    std::vector<std::pair<std::string, std::string>> entries;
    if (!loadAll(entries)) return;
    // Merge, never drop keys: the file-change notification fires while
    // another process is still writing (or right after an atomic
    // replace), so clearing m_entries first could lose keys the file
    // doesn't contain yet (e.g. lang, reverting the UI to English).
    mergeDiskEntries(entries);
    refreshFileTime();
}

// ---------------------------------------------------------------------------
// Window geometry
// ---------------------------------------------------------------------------

void Config::getWindow(int &x, int &y, int &w, int &h, int &flags) const {
    x = readInt("win_x", -1);
    y = readInt("win_y", -1);
    w = readInt("win_w", 900);
    h = readInt("win_h", 650);
    flags = readInt("win_flags", 0);
}

void Config::setWindow(int x, int y, int w, int h, int flags) {
    writeInt("win_x", x);
    writeInt("win_y", y);
    writeInt("win_w", w);
    writeInt("win_h", h);
    writeInt("win_flags", flags);
}

void Config::getToolSize(const char *prefix, int &w, int &h,
                         int defW, int defH) const {
    std::string keyW = std::string(prefix) + "_win_w";
    std::string keyH = std::string(prefix) + "_win_h";
    w = readInt(keyW.c_str(), defW);
    h = readInt(keyH.c_str(), defH);
}

void Config::setToolSize(const char *prefix, int w, int h) {
    std::string keyW = std::string(prefix) + "_win_w";
    std::string keyH = std::string(prefix) + "_win_h";
    writeInt(keyW.c_str(), w);
    writeInt(keyH.c_str(), h);
}

void Config::getWindowPos(int &x, int &y) const {
    x = readInt("main_win_x", 0);
    y = readInt("main_win_y", 0);
}

void Config::setWindowPos(int x, int y) {
    writeInt("main_win_x", x);
    writeInt("main_win_y", y);
}

bool Config::getWindowMax() const {
    return readInt("main_win_max", 0) != 0;
}

void Config::setWindowMax(bool on) {
    writeInt("main_win_max", on ? 1 : 0);
}

// ---------------------------------------------------------------------------
// Font
// ---------------------------------------------------------------------------

// Legacy font_id/font_size keys: FLTK font id 4 = FL_COURIER, but these
// keys never had a writer (setFont was never called by any UI), so
// font_id sat at its seeded default forever. The editor font's single
// source of truth is `editor_font` (a font NAME, View > Font); this
// getter resolves that name to a FLTK font id at call time.
namespace {
int fontNameToFlId(const char *name) {
    if (!name || !name[0]) return FL_COURIER;
    // "*" = 全部字符集（无参版本只收录 ANSI，会漏掉中文/日文字体）。
    int num = Fl::set_fonts("*");
    for (int i = 0; i < num; ++i) {
        int attr = 0;
        const char *fn = Fl::get_font_name(i, &attr);
        if (!fn) continue;
        // ASCII case-insensitive compare (same rule as FontUtils).
        const char *a = fn, *b = name;
        while (*a && *b) {
            char ca = *a, cb = *b;
            if (ca >= 'A' && ca <= 'Z') ca += 32;
            if (cb >= 'A' && cb <= 'Z') cb += 32;
            if (ca != cb) break;
            ++a; ++b;
        }
        if (*a == *b) return i;
    }
    // Common fallback mapping (mirrors FontUtils::fontNameToId).
    if (_stricmp(name, "Courier New") == 0 || _stricmp(name, "Courier") == 0)
        return FL_COURIER;
    if (_stricmp(name, "Helvetica") == 0) return FL_HELVETICA;
    if (_stricmp(name, "Times") == 0 || _stricmp(name, "Times New Roman") == 0)
        return FL_TIMES;
    // 名字在系统里找不到 → 回退默认字体 Consolas，而不是 Courier。
    // 理由同 FontUtils::fontNameToId：Courier 是"能用但没人会主动选"的字体，
    // 静默落到它上面会把配置错误藏起来（本机 editor_font=Gulim 时编辑器一直
    // 按 Courier 渲染，用户完全无感知）。
    for (int i = 0; i < num; ++i) {
        int attr = 0;
        const char *fn = Fl::get_font_name((Fl_Font)i, &attr);
        if (fn && attr == 0 && _stricmp(fn, "Consolas") == 0) return i;
    }
    return FL_COURIER;
}
} // namespace

void Config::getFont(int &font, int &size) const {
    char name[64];
    getEditorFont(name, sizeof(name));
    font = fontNameToFlId(name);
    // Tool-window text size follows the UI font size (the old font_size
    // key was equally dead - always its seeded default of 16).
    size = getUiFontSize();
    if (size < 6) size = 6;
    if (size > 48) size = 48;
}

void Config::setFont(int /*font*/, int /*size*/) {
    // Intentional no-op: the editor font's single source of truth is
    // `editor_font` (a font NAME, View > Font). This legacy writer used
    // to feed the dead font_id/font_size keys; kept only for the
    // SettingsProvider ABI so no caller can resurrect those keys.
}

// ---------------------------------------------------------------------------
// Scheme (theme)
// ---------------------------------------------------------------------------

void Config::getScheme(char *buf, int len, const char *fallback) const {
    const char *def = fallback ? fallback : "gtk+";
    readStr("scheme", buf, len, def);
}

void Config::setScheme(const char *name) {
    writeStr("scheme", name ? name : "gtk+");
}

// ---------------------------------------------------------------------------
// Editor options
// ---------------------------------------------------------------------------

bool Config::getWrap() const {
    return readInt("wrap", 1) != 0;
}

void Config::setWrap(bool on) {
    writeInt("wrap", on ? 1 : 0);
}

bool Config::getLineNumbers() const {
    return readInt("line_numbers", 1) != 0;
}

void Config::setLineNumbers(bool on) {
    writeInt("line_numbers", on ? 1 : 0);
}

int Config::getTabWidth() const {
    int v = readInt("tab_width", kDefaultTabWidth);
    if (v < kMinTabWidth) v = kMinTabWidth;
    if (v > kMaxTabWidth) v = kMaxTabWidth;
    return v;
}

void Config::setTabWidth(int w) {
    if (w < kMinTabWidth) w = kMinTabWidth;
    if (w > kMaxTabWidth) w = kMaxTabWidth;
    writeInt("tab_width", w);
}

bool Config::getAutoIndent() const {
    return readInt("auto_indent", 0) != 0;  // default off
}

void Config::setAutoIndent(bool on) {
    writeInt("auto_indent", on ? 1 : 0);
}

// ---------------------------------------------------------------------------
// View menu toggles
// ---------------------------------------------------------------------------

bool Config::getShowStatusbar() const {
    return readInt("show_statusbar", 1) != 0;
}

void Config::setShowStatusbar(bool on) {
    writeInt("show_statusbar", on ? 1 : 0);
}

bool Config::getShowToolbar() const {
    return readInt("show_toolbar", 1) != 0;
}

void Config::setShowToolbar(bool on) {
    writeInt("show_toolbar", on ? 1 : 0);
}

bool Config::getShowMenuBar() const {
    return readInt("show_menu_bar", 1) != 0;
}

void Config::setShowMenuBar(bool on) {
    writeInt("show_menu_bar", on ? 1 : 0);
}

bool Config::getMultiTab() const {
    return readInt("multi_tab", 0) != 0;
}

void Config::setMultiTab(bool on) {
    writeInt("multi_tab", on ? 1 : 0);
}

int Config::getAutoPreviewMode() const {
    // 新键优先（0/1/2）。旧键 auto_preview_md 是布尔，只读兜底：老用户的
    // "开" 必须解释成 1（分屏预览），不能退回"无操作"。
    if (hasKey("auto_preview_md_mode")) {
        const int m = readInt("auto_preview_md_mode", 0);
        return (m == 1 || m == 2) ? m : 0;
    }
    return readInt("auto_preview_md", 0) != 0 ? AutoPreviewSplit : AutoPreviewNone;
}

void Config::setAutoPreviewMode(int mode) {
    if (mode != AutoPreviewSplit && mode != AutoPreviewOnly) mode = AutoPreviewNone;
    writeInt("auto_preview_md_mode", mode);
    // 同步旧布尔键：降级回 1.1.x 时至少还知道"要不要预览"
    writeInt("auto_preview_md", mode != AutoPreviewNone ? 1 : 0);
}

bool Config::getSidePanel() const {
    return readInt("side_panel", 0) != 0;
}

void Config::setSidePanel(bool on) {
    writeInt("side_panel", on ? 1 : 0);
}

int Config::getSidePanelWidth() const {
    int v = readInt("side_panel_width", 0);
    if (v < 0) v = 0;   // sanitize
    return v;
}

void Config::setSidePanelWidth(int px) {
    if (px < 0) px = 0;
    writeInt("side_panel_width", px);
}

bool Config::getAlwaysOnTop() const {
    return readInt("always_on_top", 0) != 0;
}

void Config::setAlwaysOnTop(bool on) {
    writeInt("always_on_top", on ? 1 : 0);
}

bool Config::getRoundedCorners() const {
    return readInt("rounded_corners", 0) != 0;
}

void Config::setRoundedCorners(bool on) {
    writeInt("rounded_corners", on ? 1 : 0);
}

bool Config::getWindowShadow() const {
    return readInt("window_shadow", 1) != 0;
}

void Config::setWindowShadow(bool on) {
    writeInt("window_shadow", on ? 1 : 0);
}

int Config::getLongLineMarker() const {
    int v = readInt("long_line_marker", 0);
    if (v < 0) v = 0;      // sanitize (same range as validateKey at load)
    if (v > 999) v = 999;
    return v;
}

void Config::setLongLineMarker(int col) {
    if (col < 0) col = 0;
    if (col > 999) col = 999;
    writeInt("long_line_marker", col);
}

int Config::getDialogPad() const {
    int v = readInt("dialog_pad", 16);
    if (v < 0) v = 0;   // sanitize
    return v;
}

void Config::setDialogPad(int px) {
    writeInt("dialog_pad", px < 0 ? 0 : px);
}

int Config::getBarHeight() const {
    int v = readInt("bar_height", 32);
    if (v < 20) v = 20;
    if (v > 48) v = 48;
    return v;
}

int Config::getBtnHeight() const {
    int v = readInt("btn_height", 24);
    if (v < 16) v = 16;
    if (v > 40) v = 40;
    return v;
}

int Config::getTextBarHeight() const {
    int v = readInt("text_bar_height", 24);
    if (v < 16) v = 16;
    if (v > 32) v = 32;
    return v;
}

// Keyboard shortcuts: stored as "shortcut.<actionId>" = canonical combo
// text ("Ctrl+F", "Esc", or "" = none). Shared by all three processes
// (main window, Lua tool, AI chat) via the same settings.ini.
std::string Config::getShortcut(const char *id) const {
    char key[160];
    snprintf(key, sizeof(key), "shortcut.%s", id ? id : "");
    char buf[256] = "";
    readStr(key, buf, sizeof(buf), "");
    return std::string(buf);
}

void Config::setShortcut(const char *id, const std::string &combo) {
    char key[160];
    snprintf(key, sizeof(key), "shortcut.%s", id ? id : "");
    writeStr(key, combo.c_str());
}

bool Config::hasKey(const char *key) const {
    std::lock_guard<std::mutex> lock(m_ioMutex);
    return key && m_entries.find(key) != m_entries.end();
}

bool Config::getHighlightCurrentLine() const {
    return readInt("highlight_current_line", 1) != 0;
}

void Config::setHighlightCurrentLine(bool on) {
    writeInt("highlight_current_line", on ? 1 : 0);
}

bool Config::getShowWhitespace() const {
    return readInt("show_whitespace", 1) != 0;
}

void Config::setShowWhitespace(bool on) {
    writeInt("show_whitespace", on ? 1 : 0);
}

bool Config::getTrimTrailingWhitespace() const {
    return readInt("trim_trailing_whitespace", 0) != 0;
}

void Config::setTrimTrailingWhitespace(bool on) {
    writeInt("trim_trailing_whitespace", on ? 1 : 0);
}

bool Config::getTrimLeadingBlank() const {
    return readInt("trim_leading_blank", 0) != 0;
}

void Config::setTrimLeadingBlank(bool on) {
    writeInt("trim_leading_blank", on ? 1 : 0);
}

bool Config::getTrimEndingBlank() const {
    return readInt("trim_ending_blank", 0) != 0;
}

void Config::setTrimEndingBlank(bool on) {
    writeInt("trim_ending_blank", on ? 1 : 0);
}

bool Config::getExpandTabsOnSave() const {
    return readInt("expand_tabs_on_save", 0) != 0;
}

void Config::setExpandTabsOnSave(bool on) {
    writeInt("expand_tabs_on_save", on ? 1 : 0);
}

int Config::getAutoSaveInterval() const {
    int v = readInt("auto_save_interval", 30);  // default 30s
    if (v < 0) v = 0;
    if (v > 3600) v = 3600;
    return v;
}

void Config::setAutoSaveInterval(int secs) {
    if (secs < 0) secs = 0;
    if (secs > 3600) secs = 3600;
    writeInt("auto_save_interval", secs);
}

bool Config::getDetectUrls() const {
    return readInt("detect_urls", 1) != 0;  // default on
}

// 退出时清理 7 天前的临时文件（build/temp 残留）
bool Config::getCleanupTempOld() const {
    return readInt("cleanup_temp_old", 1) != 0;  // default on
}

void Config::setCleanupTempOld(bool on) {
    writeInt("cleanup_temp_old", on ? 1 : 0);
}

// 固定启动文档（见 Config.h）：无其它 Pecia 进程时启动直接打开 Test.txt
bool Config::getFixedStartupDoc() const {
    return readInt("fixed_startup_doc", 0) != 0;  // default off
}

void Config::setFixedStartupDoc(bool on) {
    writeInt("fixed_startup_doc", on ? 1 : 0);
}

int Config::getUiFontSize() const {
    return readInt("ui_font_size", 16);  // default 16
}

void Config::setUiFontSize(int size) {
    if (size < 10) size = 10;
    if (size > 24) size = 24;
    writeInt("ui_font_size", size);
}

int Config::getPreviewAutoRefreshMs() const {
    int v = readInt("preview_auto_refresh", 5000);  // default 5s
    // 校验合法档位（防御历史垃圾值，如曾误写入的指针垃圾）
    switch (v) {
    case 0: case 1000: case 5000: case 10000: case 30000:
        return v;
    default:
        return 5000;
    }
}

void Config::setPreviewAutoRefreshMs(int ms) {
    if (ms < 0) ms = 0;
    writeInt("preview_auto_refresh", ms);
}

bool Config::getPreviewScrollSync() const {
    return readInt("preview_scroll_sync", 0) != 0;  // default off
}

void Config::setPreviewScrollSync(bool on) {
    writeInt("preview_scroll_sync", on ? 1 : 0);
}

void Config::setDetectUrls(bool on) {
    writeInt("detect_urls", on ? 1 : 0);
}

// 粘贴图片/文件时插入路径：默认关（会真实建目录、写文件，见 Config.h）
bool Config::getPasteMediaPath() const {
    return readInt("paste_media_path", 0) != 0;   // default off
}

void Config::setPasteMediaPath(bool on) {
    writeInt("paste_media_path", on ? 1 : 0);
}

void Config::getEditorFont(char *buf, int len, const char *fallback) const {
    const char *def = fallback ? fallback : "Consolas";
    readStr("editor_font", buf, len, def);
}

void Config::setEditorFont(const char *name) {
    writeStr("editor_font", name ? name : "Consolas");
}

int Config::getEditorZoomSize() const {
    // 0 = 从未缩放（跟随 ui_font_size 基准）。
    return readInt("editor_zoom_size", 0);
}

void Config::setEditorZoomSize(int size) {
    writeInt("editor_zoom_size", size);
}

// 搜索选中内容的搜索引擎 URL 模板（%s = 选中内容，默认 Bing）
void Config::getSearchEngineUrl(char *buf, int len) const {
    readStr("search_engine_url", buf, len,
            "https://www.bing.com/search?q=%s");
}

void Config::setSearchEngineUrl(const char *url) {
    writeStr("search_engine_url",
             (url && *url) ? url : "https://www.bing.com/search?q=%s");
}

// ---------------------------------------------------------------------------
// Update source + manifest URLs
// ---------------------------------------------------------------------------

int Config::getUpdateSource() const {
    return readInt("update_source", 0);
}

void Config::setUpdateSource(int source) {
    writeInt("update_source", (source == 1) ? 1 : 0);
}

void Config::getUpdateUrlGitee(char *buf, int len) const {
    readStr("update_url_gitee", buf, len,
            "https://gitee.com/qiuzongman/pecia/raw/main/docs/update.json");
}

void Config::setUpdateUrlGitee(const char *url) {
    // Unlike the search engine template, an EMPTY value is meaningful here:
    // it disables that source (checkUpdate skips empty URLs).
    writeStr("update_url_gitee", url ? url : "");
}

void Config::getUpdateUrlGithub(char *buf, int len) const {
    readStr("update_url_github", buf, len,
            "https://raw.githubusercontent.com/zongmanqiu/Pecia/refs/heads/main/docs/update.json");
}

void Config::setUpdateUrlGithub(const char *url) {
    writeStr("update_url_github", url ? url : "");
}

// ---------------------------------------------------------------------------
// Language
// ---------------------------------------------------------------------------

void Config::getLang(char *buf, int len, const char *fallback) const {
    const char *def = fallback ? fallback : "en";
    readStr("lang", buf, len, def);
    // Accept ANY non-empty stored language code. The set of real languages
    // is dynamic (lang/*.ini, scanned by I18n::scanLanguages()), so this
    // must NOT hard-code a whitelist -- previously only {"en","zh-CN"} were
    // allowed, which silently reset every other added language to English
    // on restart. Whether a stored code actually has a matching file is
    // validated later by I18n::load(), which falls back to English when the
    // file is missing. We only guard against an empty value here.
    if (buf[0] == '\0') fl_strlcpy(buf, def, len);
}

void Config::setLang(const char *code) {
    writeStr("lang", code ? code : "en");
}

void Config::getAiKey(char *buf, int len, const char *fallback) const {
    readStr("ai_api_key", buf, len, fallback ? fallback : "");
}

void Config::setAiKey(const char *key) {
    writeStr("ai_api_key", key ? key : "");
}

void Config::getAiModel(char *buf, int len, const char *fallback) const {
    readStr("ai_model", buf, len, fallback ? fallback : Config::kDefaultAiModel);
}

void Config::setAiModel(const char *model) {
    writeStr("ai_model", model ? model : Config::kDefaultAiModel);
}

void Config::getAiEndpoint(char *buf, int len, const char *fallback) const {
    readStr("ai_endpoint", buf, len,
            fallback ? fallback : Config::kDefaultAiEndpoint);
}

void Config::setAiEndpoint(const char *url) {
    writeStr("ai_endpoint",
             url ? url : Config::kDefaultAiEndpoint);
}

int Config::getAiContextTurns() const {
    int v = readInt("ai_context_turns", Config::kDefaultAiContextTurns);
    if (v < Config::kMinAiContextTurns) return Config::kMinAiContextTurns;
    if (v > Config::kMaxAiContextTurns) return Config::kMaxAiContextTurns;
    return v;
}

void Config::setAiContextTurns(int turns) {
    if (turns < Config::kMinAiContextTurns) turns = Config::kMinAiContextTurns;
    if (turns > Config::kMaxAiContextTurns) turns = Config::kMaxAiContextTurns;
    writeInt("ai_context_turns", turns);
}

// ---------------------------------------------------------------------------
// Last directory
// ---------------------------------------------------------------------------

void Config::getLastDir(char *buf, int len, const char *fallback) const {
    readStr("last_dir", buf, len, fallback ? fallback : "");
}

void Config::setLastDir(const char *dir) {
    writeStr("last_dir", dir ? dir : "");
}

// ---------------------------------------------------------------------------
// Recent files (max MAX_RECENT, most recent first)
//
// Stored in a separate "recent file.ini" next to the exe. The file
// format is:
//
//     File1=/absolute/path/to/file1.txt
//     File2=/absolute/path/to/file2.txt
//     ...
//
// Parsing is deliberately tolerant: blank lines, '#' comments, a UTF-8 BOM
// and any unrecognised line are skipped, so a partially written or
// hand-edited file never costs the user the whole history. Entries with an
// empty value are silently dropped on load.
//
// The list is shared by every running Pecia window. I/O goes through
// std::ifstream/ofstream opened with the filesystem::path itself: fl_fopen()
// expects UTF-8, but path::string() returns ANSI on Windows, so the old
// fl_fopen(path::string()) pair silently failed whenever Pecia was installed
// in a directory with a non-ASCII name (the file was never created).
// recentAdd() also re-reads the file and merges instead of writing this
// process's startup snapshot back: in single-tab mode each opened file runs
// in a separate process, and the snapshot write erased the entries the other
// windows had just added (visible as "Recent Files only ever has one item").
// ---------------------------------------------------------------------------

namespace {

// Serializes the read-merge-write transaction in recentAdd()/recentClear()
// across Pecia processes (single-tab mode runs one process per opened file).
// A named mutex is enough: the transaction is short and only touches a
// handful of paths.
class RecentFileLock {
public:
    bool locked() const { return m_locked; }
#if defined(_WIN32)
    RecentFileLock() {
        m_handle = CreateMutexW(nullptr, FALSE, L"Local\\Pecia.RecentFiles");
        if (!m_handle) {
            // No mutex available at all: keep the pre-lock (single-process)
            // behavior rather than silently losing every recent-file write.
            m_locked = true;
            return;
        }
        const DWORD r = WaitForSingleObject(m_handle, 5000);
        // Only a real acquisition (or an abandoned mutex we now own) may
        // proceed. WAIT_TIMEOUT/WAIT_FAILED must ABANDON the read-merge-write
        // transaction: proceeding unlocked defeats cross-process protection.
        m_locked = (r == WAIT_OBJECT_0 || r == WAIT_ABANDONED);
    }
    ~RecentFileLock() {
        if (m_handle) {
            if (m_locked) ReleaseMutex(m_handle);
            CloseHandle(m_handle);
        }
    }
private:
    HANDLE m_handle = nullptr;
    bool   m_locked = false;
#else
    RecentFileLock() : m_locked(true) {}   // no cross-process lock on POSIX
private:
    bool m_locked = true;
#endif
};

} // namespace

bool Config::readRecentList(std::vector<std::string> &out) {
    std::vector<std::string> parsed;

    std::ifstream in(m_recentFilePath);
    if (!in.is_open()) {
        std::error_code ec;
        if (!fs::exists(m_recentFilePath, ec)) {
            out.clear();    // No file yet: an empty list, not an error.
            return true;
        }
        return false;       // Exists but unreadable (lock/permissions).
    }

    std::string line;
    bool firstLine = true;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (firstLine) {
            firstLine = false;
            if (line.size() >= 3 &&
                (unsigned char)line[0] == 0xEF &&
                (unsigned char)line[1] == 0xBB &&
                (unsigned char)line[2] == 0xBF) {
                line.erase(0, 3);   // UTF-8 BOM from a hand-edited file
            }
        }

        if (line.empty()) continue;

        const char *p = line.c_str();
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '#') continue;

        if (strncmp(p, "File", 4) != 0) continue;
        p += 4;

        const char *digitStart = p;
        while (*p >= '0' && *p <= '9') ++p;
        if (p == digitStart || *p != '=') continue;
        ++p;

        if (*p) parsed.push_back(std::string(p));
    }

    if (in.bad()) return false;

    if ((int)parsed.size() > MAX_RECENT) parsed.resize(MAX_RECENT);
    out = std::move(parsed);
    return true;
}

void Config::recentLoad() {
    // Never create the file here: several Pecia processes start at the same
    // time (one per opened file), and an eager empty write would race with
    // and erase a list another process just saved. recentSave() creates it
    // on the first add instead.
    if (!readRecentList(m_recentFiles)) m_recentFiles.clear();
}

void Config::recentSave() {
    // Atomic replace: other Pecia windows may be reading the list right now.
    // Write a uniquely named temp file first, then rename over the real one
    // so a reader never sees a half-written list.
    static std::atomic<unsigned long> s_recentSaveSeq{0};
    unsigned long pid = 0;
#if defined(_WIN32)
    pid = (unsigned long)GetCurrentProcessId();
#endif
    fs::path tmp = m_recentFilePath;
    tmp += ".tmp." + std::to_string(pid) + "." +
           std::to_string(++s_recentSaveSeq);

    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return;
        for (size_t i = 0; i < m_recentFiles.size(); ++i) {
            out << "File" << (int)(i + 1) << "=" << m_recentFiles[i] << "\n";
        }
        out.flush();
        if (!out.good()) {
            out.close();
            std::error_code rmEc;
            fs::remove(tmp, rmEc);
            return;
        }
    }

    std::error_code ec;
    fs::rename(tmp, m_recentFilePath, ec);
    if (ec) {
        // Old #26: do NOT fall back to an in-place truncating rewrite, which
        // exposes readers to a half-written list and contradicts the atomic
        // replace contract above. Keep the previous file intact.
        std::error_code rmEc;
        fs::remove(tmp, rmEc);
    }
}

int Config::recentCount() {
    return (int)m_recentFiles.size();
}

void Config::recentGet(int index, char *buf, int len) {
    if (index < 0 || index >= (int)m_recentFiles.size()) {
        if (len > 0) buf[0] = 0;
        return;
    }
    fl_strlcpy(buf, m_recentFiles[index].c_str(), len);
}

void Config::recentAdd(const char *path) {
    if (!path || !path[0]) return;

    RecentFileLock lock;
    if (!lock.locked()) return;   // timed out: never read-merge-write unlocked

    // Rebase on the on-disk list: another Pecia window may have added
    // entries since this process started (see the block comment above).
    // If the file cannot be read, fall back to this process's view so an
    // I/O hiccup does not drop what is already known here.
    std::vector<std::string> disk;
    const std::vector<std::string> &base =
        readRecentList(disk) ? disk : m_recentFiles;

    std::vector<std::string> merged;
    merged.reserve(base.size() + 1);
    merged.push_back(std::string(path));
    for (const auto &p : base) {
        if (p == path) continue;
        bool dup = false;
        for (const auto &q : merged) {
            if (q == p) { dup = true; break; }
        }
        if (!dup) merged.push_back(p);
    }

    if ((int)merged.size() > MAX_RECENT) merged.resize(MAX_RECENT);

    m_recentFiles = std::move(merged);
    recentSave();
}

void Config::recentClear() {
    RecentFileLock lock;
    if (!lock.locked()) return;   // timed out: abandon, do not clobber disk
    m_recentFiles.clear();
    recentSave();
}

void Config::recentSync() {
    std::vector<std::string> disk;
    if (!readRecentList(disk)) return;   // keep current cache on I/O error
    m_recentFiles = std::move(disk);
}

// ---------------------------------------------------------------------------
// File-change callback handler (runs on the UI thread, posted by the watcher)
// ---------------------------------------------------------------------------

void Config::awakeChange(void *data) {
    const std::unique_ptr<ChangeMsg> msg(static_cast<ChangeMsg *>(data));
    // The token outlives a dead Config (the message holds a reference), so a
    // notification queued before the window closed stops here instead of
    // calling into a destroyed owner's callback.
    if (!msg || !msg->alive || !msg->alive->alive.load()) return;
    std::function<void()> callback;
    {
        std::lock_guard<std::mutex> lock(msg->self->m_callbackMutex);
        callback = msg->self->m_changeCallback;
    }
    if (callback) {
        // Red line 6: this runs as an Fl::awake callback inside the event
        // loop; an escaping exception would fastfail the whole process.
        try {
            callback();
        } catch (...) {
            opLog("Config::awakeChange: swallowed exception in change callback");
        }
    }
}

// ---------------------------------------------------------------------------
// File-change watcher (ReadDirectoryChangesW on Windows)
// ---------------------------------------------------------------------------

void Config::setChangeCallback(std::function<void()> callback) {
    std::lock_guard<std::mutex> lock(m_callbackMutex);
    m_changeCallback = std::move(callback);
}

#if defined(_WIN32)

#include <FL/Fl.H>

void Config::startWatcher() {
    if (m_watcherRunning.load()) return;
    m_watcherRunning.store(true);
    m_watcherThread = std::thread(&Config::watcherThreadFunc, this);
}

void Config::stopWatcher() {
    m_watcherRunning.store(false);
    if (m_watcherThread.joinable()) {
        m_watcherThread.join();
    }
}

// Red line 6: a thread entry must swallow its own exceptions, otherwise one
// escaping throw becomes a 0xC0000409 fastfail that bypasses the crash
// handler. The change handle is wrapped in RAII so every exit path - normal
// stop, early return or exception - closes it exactly once.
struct ChangeHandleGuard {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~ChangeHandleGuard() {
        if (h != INVALID_HANDLE_VALUE) FindCloseChangeNotification(h);
    }
};

void Config::watcherThreadFunc() {
    try {
        // Use the wide-char API: the old FindFirstChangeNotificationA mangles
        // UTF-8/wide paths, so hot-reload silently never fired when Pecia sat
        // in a directory whose name contains non-ASCII characters.
        std::wstring dirPath = m_iniPath.parent_path().wstring();
        ChangeHandleGuard guard;
        guard.h = FindFirstChangeNotificationW(
            dirPath.c_str(),
            FALSE,
            FILE_NOTIFY_CHANGE_LAST_WRITE
        );

        if (guard.h == INVALID_HANDLE_VALUE) {
            return;
        }

        while (m_watcherRunning.load()) {
            DWORD waitResult = WaitForSingleObject(guard.h, 1000);
            if (waitResult == WAIT_OBJECT_0) {
                if (checkChanged()) {
                    reload();
                    reloadFromDisk();   // refresh the in-memory cache too
                    bool hasCallback = false;
                    {
                        std::lock_guard<std::mutex> lock(m_callbackMutex);
                        hasCallback = static_cast<bool>(m_changeCallback);
                    }
                    if (hasCallback) {
                        // Fl::awake() returns 0 once registered, -1 when its
                        // 1024-entry ring is full - then nobody else frees it.
                        ChangeMsg *msg = new ChangeMsg{ this, m_alive };
                        if (Fl::awake(awakeChange, msg) != 0) delete msg;
                    }
                }
                FindNextChangeNotification(guard.h);
            }
        }
    } catch (...) {
        // Never let an exception escape a thread entry (red line 6).
        opLog("Config::watcherThreadFunc: swallowed exception in file-change watcher");
    }
}

#else

// POSIX fallback: simple polling
void Config::startWatcher() {}
void Config::stopWatcher() {}

#endif
