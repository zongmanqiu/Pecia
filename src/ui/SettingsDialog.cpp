// SettingsDialog.cpp - preferences dialog implementation
#include "ui/SettingsDialog.h"
#include "core/Theme.h"
#include "core/I18n.h"
#include "core/ShortcutCore.h"
#include "ui/BlinkInput.h"    // 与主编辑器同周期闪烁的输入框
#include "ui/SettingsNav.h"
#include "ui/ThemeWidgets.h"
#include "ui/SmokeTest.h"
#include "ui/ConfirmDialog.h"
#include "core/Config.h"
#include "core/AiApiClient.h"   // aiIsLoopbackHost: shared loopback authority

#include <FL/Fl.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Scroll.H>
#include <FL/Fl_Scrollbar.H>
#include <FL/fl_draw.H>
#include <FL/platform.H>

#include <string.h>
#include <string>
#include <vector>
#include <cctype>
#include <cstdlib>
#include <shlobj.h>    // SHChangeNotify

#if defined(_WIN32)
#include <windows.h>
#endif


// (SettingsChoice moved to ThemeWidgets.h - shared with ParamDialog.)

// Registry helpers for system integration.
// Full list of extensions Pecia can register itself for in the "Open with"
// menu. Kept in a stable display order so the ExtensionsDialog checkboxes
// read naturally. All entries are plain-text formats Pecia can edit safely.
// Web files (.html/.htm/.css/.js) and source code (.c/.cpp/.java/...) are
// intentionally excluded - users expect those in browsers or IDEs, and
// Pecia's minimal nature doesn't fit their editing workflow.
static const wchar_t *kAssocExts[] = {
    // Plain text & data
    L".txt", L".text", L".md", L".log", L".csv", L".tsv",
    // Configuration
    L".ini", L".cfg", L".conf", L".properties", L".yaml", L".yml",
    // Data serialization
    L".json", L".xml",
    // Scripts
    L".bat", L".cmd", L".ps1", L".sh",
    // Other plain text
    L".tex", L".srt"
};
static const int kAssocExtCount = sizeof(kAssocExts) / sizeof(kAssocExts[0]);

// AI endpoints may be plain HTTP only for an explicitly trusted local server.
// Loopback detection is shared with the AI client (aiIsLoopbackHost in
// core/AiApiClient.h) - one authoritative copy so the settings warning and the
// client's empty-key allowance can never disagree about what "local" means.
// userinfo, fragments and non-HTTP schemes are still rejected below before
// the consent prompt.

// Normalize whitespace the same way the save path does, so the HTTP warning,
// the accepted-endpoint cache and the stored value all use one canonical URL.
// Leading spaces previously bypassed the "http://" prefix check.
static std::string trimAiEndpoint(const char *s) {
    std::string v = s ? s : "";
    size_t first = 0;
    while (first < v.size() && (v[first] == ' ' || v[first] == '\t')) ++first;
    size_t last = v.size();
    while (last > first && (v[last - 1] == ' ' || v[last - 1] == '\t')) --last;
    return v.substr(first, last - first);
}

// Bounded decimal parse for the integer fields. atoi() on an out-of-range
// string is undefined behaviour (MSVC clamps to INT_MAX); that value then
// reaches the long-line marker and makes its column * char-width painter
// overflow. strtol saturates at LONG_MIN/LONG_MAX, both outside these ranges,
// so the comparisons below turn every oversized input into the bound.
static int parseBoundedInt(const char *s, int lo, int hi) {
    if (!s || !*s) return lo;
    char *end = nullptr;
    const long v = std::strtol(s, &end, 10);
    if (end == s) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return static_cast<int>(v);
}

static bool aiEndpointNeedsHttpWarning(const std::string &rawUrl) {
    const std::string url = trimAiEndpoint(rawUrl.c_str());
    if (url.size() < 7) return false;
    std::string scheme = url.substr(0, 7);
    for (char &c : scheme)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (scheme != "http://") return false; // https/other handled by client
    size_t begin = 7;
    size_t end = url.find_first_of("/?#", begin);
    if (end == std::string::npos) end = url.size();
    std::string authority = url.substr(begin, end - begin);
    if (authority.empty() || authority.find('@') != std::string::npos)
        return true;
    // Strip an optional port. IPv6 literals use brackets.
    std::string host = authority;
    if (!host.empty() && host.front() == '[') {
        size_t close = host.find(']');
        if (close == std::string::npos) return true;
        host = host.substr(0, close + 1);
    } else {
        size_t colon = host.rfind(':');
        if (colon != std::string::npos) host.resize(colon);
    }
    return !aiIsLoopbackHost(host);
}

// Split a comma-separated extension list into individual entries.
// Each entry is returned as a std::wstring including the leading dot.
// Empty entries (e.g. from "a,,b" or a trailing comma) are skipped.
static std::vector<std::wstring> splitExts(const std::wstring &csv) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start <= csv.size()) {
        size_t end = csv.find(L',', start);
        std::wstring tok = (end == std::wstring::npos)
            ? csv.substr(start)
            : csv.substr(start, end - start);
        // Trim whitespace.
        while (!tok.empty() && (tok.front() == L' ' || tok.front() == L'\t')) tok.erase(0, 1);
        while (!tok.empty() && (tok.back()  == L' ' || tok.back()  == L'\t')) tok.pop_back();
        if (!tok.empty()) out.push_back(tok);
        if (end == std::wstring::npos) break;
        start = end + 1;
    }
    return out;
}

// Join a list of extensions back into a comma-separated string.
static std::wstring joinExts(const std::vector<std::wstring> &exts) {
    std::wstring out;
    for (size_t i = 0; i < exts.size(); ++i) {
        if (i) out += L",";
        out += exts[i];
    }
    return out;
}

static bool moduleFilePathW(std::wstring &path) {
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

static std::wstring getExePathW() {
    std::wstring path;
    if (!moduleFilePathW(path)) return {};
    return L"\"" + path + L"\" \"%1\"";
}

// Returns just the exe file name, e.g. "Pecia.exe".
static std::wstring getExeNameW() {
    std::wstring path;
    if (!moduleFilePathW(path)) return {};
    size_t pos = path.find_last_of(L"\\/");
    return (pos != std::wstring::npos) ? path.substr(pos + 1) : path;
}

// Registry values are untrusted, dynamically sized data. Query the required
// size, verify type and actual byte count, then NUL-terminate the result.
static bool queryRegString(HKEY hk, const wchar_t *name, std::wstring &out,
                           DWORD expectedType = REG_SZ) {
    out.clear();
    DWORD type = 0, size = 0;
    LONG rc = RegQueryValueExW(hk, name, nullptr, &type, nullptr, &size);
    if (rc == ERROR_FILE_NOT_FOUND) return true;   // absent = empty
    if ((rc != ERROR_SUCCESS && rc != ERROR_MORE_DATA) ||
        type != expectedType) return false;
    if (size > 64u << 20) return false;            // defend against absurd data
    std::vector<BYTE> bytes(size + sizeof(wchar_t), 0);
    DWORD got = size;
    rc = RegQueryValueExW(hk, name, nullptr, &type,
                          size ? bytes.data() : nullptr, &got);
    if (rc == ERROR_MORE_DATA && got > size && got <= (64u << 20)) {
        size = got;
        bytes.assign(static_cast<size_t>(size) + sizeof(wchar_t), 0);
        got = size;
        rc = RegQueryValueExW(hk, name, nullptr, &type, bytes.data(), &got);
    }
    if (rc != ERROR_SUCCESS || type != expectedType || got > size) return false;
    const size_t units = got / sizeof(wchar_t);
    out.assign(reinterpret_cast<const wchar_t *>(bytes.data()), units);
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    // A partial trailing WCHAR is malformed; do not expose it to callers.
    return (got % sizeof(wchar_t)) == 0;
}

// --- Explorer OpenWithList (first-level "Open with" submenu) ---
// Windows Explorer builds the right-click "Open with" submenu from
// HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\FileExts\.ext\
// OpenWithList, NOT from Software\Classes\.ext\OpenWithProgids. The latter
// only feeds the "Choose another app" dialog. To appear in the first-level
// submenu, we must add our exe name to the OpenWithList MRU list.
//
// The format: single-letter value names (a, b, c, ...) map to exe names,
// and "MRUList" is a string of those letters in most-recent-first order.

// Add exeName to the OpenWithList for the extension. Assigns the next
// available letter and appends it to MRUList.
static void addToOpenWithList(const std::wstring &ext, const std::wstring &exeName, DWORD sam) {
    std::wstring basePath = L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts\\"
                           + ext + L"\\OpenWithList";
    HKEY hk;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, basePath.c_str(), 0, nullptr,
                        REG_OPTION_NON_VOLATILE, KEY_READ | KEY_WRITE | sam,
                        nullptr, &hk, nullptr) != ERROR_SUCCESS)
        return;

    // Scan existing values: find if exeName is already listed, track used
    // letters, and read the current MRUList.
    bool used[26] = {};
    wchar_t existingLetter = 0;
    std::wstring mruList;
    // An unreadable/oversized/wrong-typed MRUList must not be replaced based
    // on an empty buffer. Preserve it and only add the exe value itself.
    const bool mruUsable = queryRegString(hk, L"MRUList", mruList, REG_SZ);

    wchar_t nameBuf[64]; DWORD nameSz;
    std::vector<BYTE> valBuf(32768); DWORD valSz; DWORD type;
    for (int i = 0; ; ++i) {
        nameSz = sizeof(nameBuf) / sizeof(nameBuf[0]);
        valSz = static_cast<DWORD>(valBuf.size());
        LONG rc = RegEnumValueW(hk, i, nameBuf, &nameSz, nullptr, &type,
                                valBuf.data(), &valSz);
        if (rc == ERROR_MORE_DATA) continue;   // 别人的长值名：跳过，别中断扫描
        if (rc != ERROR_SUCCESS) break;
        if (nameSz != 1 || valSz % sizeof(wchar_t) != 0) continue;
        const wchar_t *value = reinterpret_cast<const wchar_t *>(valBuf.data());
        const size_t units = valSz / sizeof(wchar_t);
        if (units == 0 || value[units - 1] != L'\0') continue;
        wchar_t ch = nameBuf[0];
        if (ch >= L'a' && ch <= L'z') used[ch - L'a'] = true;
        if (_wcsicmp(value, exeName.c_str()) == 0) existingLetter = ch;
    }

    // If not listed yet, assign the next free letter and write the value.
    wchar_t letter = existingLetter;
    if (letter == 0) {
        for (int i = 0; i < 26; ++i) {
            if (!used[i]) { letter = (wchar_t)(L'a' + i); break; }
        }
        if (letter) {
            wchar_t nm[2] = { letter, 0 };
            RegSetValueExW(hk, nm, 0, REG_SZ, (const BYTE*)exeName.c_str(),
                           (DWORD)((exeName.size() + 1) * sizeof(wchar_t)));
        }
    }

    // Ensure the letter appears in MRUList so Explorer shows it. Never rewrite
    // an unreadable MRUList from an assumed-empty value.
    if (letter && mruUsable && mruList.find(letter) == std::wstring::npos) {
        std::wstring newMru(mruList);
        newMru += letter;
        RegSetValueExW(hk, L"MRUList", 0, REG_SZ, (const BYTE*)newMru.c_str(),
                       (DWORD)((newMru.size() + 1) * sizeof(wchar_t)));
    }
    RegCloseKey(hk);
}

static bool regKeyExists(HKEY hive, const wchar_t *subKey, const wchar_t *value = nullptr) {
    HKEY hk = nullptr;
    LONG ret = RegOpenKeyExW(hive, subKey, 0, KEY_READ | KEY_WOW64_64KEY, &hk);
    if (ret != ERROR_SUCCESS) return false;
    if (!value) { RegCloseKey(hk); return true; }
    DWORD type = 0, sz = 0;
    ret = RegQueryValueExW(hk, value, nullptr, &type, nullptr, &sz);
    RegCloseKey(hk);
    // Existence, not content: any successfully queried value (including an
    // empty REG_SZ or a large value) is present. ERROR_MORE_DATA also proves
    // existence; the old fixed 2-byte buffer reported it as missing.
    return ret == ERROR_SUCCESS || ret == ERROR_MORE_DATA;
}

// Apply / remove the "New > Text Document" shell entry.
//
// Ownership rule (audit P2-36): a pre-existing NullFile or FriendlyTypeName
// cannot be attributed to Pecia. Enabling must not overwrite them; disabling
// must not delete them. New installations write a companion marker and only
// remove values whose data still matches what Pecia wrote. We never touch
// .txt's default ProgID: forcing "txtfile" can steal a real association.
static const wchar_t *kShellNewOwnerValue = L"PeciaOwner";
static const wchar_t *kFriendlyValue = L"Text Document";
static const wchar_t *kFriendlyOwnerValue = L"Pecia.TextDocument.v1";

static void applyNewTxtRegistry(bool doNewTxt) {
    auto regWrite = [&](DWORD sam) {
        if (doNewTxt) {
            HKEY hk = nullptr;
            const wchar_t *shellNewPath = L"Software\\Classes\\.txt\\ShellNew";
            if (RegCreateKeyExW(HKEY_CURRENT_USER, shellNewPath, 0, nullptr,
                                REG_OPTION_NON_VOLATILE, KEY_READ | KEY_WRITE | sam,
                                nullptr, &hk, nullptr) == ERROR_SUCCESS) {
                // Only create NullFile when it is absent. If another owner's
                // value exists or its type/content cannot be read, leave it
                // and its ownership untouched.
                std::wstring existing;
                DWORD type = 0, size = 0;
                LONG rc = RegQueryValueExW(hk, L"NullFile", nullptr, &type,
                                           nullptr, &size);
                const bool absent = rc == ERROR_FILE_NOT_FOUND;
                std::wstring owner;
                const bool oursAlready = queryRegString(
                    hk, kShellNewOwnerValue, owner) && owner == L"Pecia.v1";
                const bool readableEmpty = rc == ERROR_SUCCESS &&
                    queryRegString(hk, L"NullFile", existing, REG_SZ) &&
                    existing.empty();
                if (absent) {
                    RegSetValueExW(hk, L"NullFile", 0, REG_SZ,
                                   reinterpret_cast<const BYTE *>(L""),
                                   sizeof(wchar_t));
                    RegSetValueExW(hk, kShellNewOwnerValue, 0, REG_SZ,
                                   reinterpret_cast<const BYTE *>(L"Pecia.v1"),
                                   sizeof(L"Pecia.v1"));
                } else if (readableEmpty && oursAlready) {
                    // Repair only our own missing/damaged marker state.
                    RegSetValueExW(hk, kShellNewOwnerValue, 0, REG_SZ,
                                   reinterpret_cast<const BYTE *>(L"Pecia.v1"),
                                   sizeof(L"Pecia.v1"));
                }
                // A pre-existing unmarked NullFile belongs to another owner:
                // neither overwrite it nor claim ownership.
                RegCloseKey(hk);
            }

            // Update Explorer's disposable ShellNew class cache only after a
            // successful read. An unreadable value is left alone.
            if (RegCreateKeyExW(HKEY_CURRENT_USER,
                    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Discardable\\PostSetup\\ShellNew",
                    0, nullptr, REG_OPTION_NON_VOLATILE, KEY_READ | KEY_WRITE | sam,
                    nullptr, &hk, nullptr) == ERROR_SUCCESS) {
                std::wstring classes;
                if (queryRegString(hk, L"Classes", classes, REG_SZ) &&
                    classes.find(L".txt") == std::wstring::npos) {
                    if (!classes.empty()) classes += L" ";
                    classes += L".txt";
                    RegSetValueExW(hk, L"Classes", 0, REG_SZ,
                                   reinterpret_cast<const BYTE *>(classes.c_str()),
                                   static_cast<DWORD>((classes.size() + 1) * sizeof(wchar_t)));
                }
                RegCloseKey(hk);
            }

            if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\txtfile",
                                0, nullptr, REG_OPTION_NON_VOLATILE,
                                KEY_READ | KEY_WRITE | sam, nullptr, &hk,
                                nullptr) == ERROR_SUCCESS) {
                DWORD type = 0, size = 0;
                LONG rc = RegQueryValueExW(hk, L"FriendlyTypeName", nullptr,
                                           &type, nullptr, &size);
                if (rc == ERROR_FILE_NOT_FOUND) {
                    RegSetValueExW(hk, L"FriendlyTypeName", 0, REG_SZ,
                                   reinterpret_cast<const BYTE *>(kFriendlyValue),
                                   static_cast<DWORD>((wcslen(kFriendlyValue) + 1) * sizeof(wchar_t)));
                    RegSetValueExW(hk, kFriendlyOwnerValue, 0, REG_SZ,
                                   reinterpret_cast<const BYTE *>(L"1"),
                                   sizeof(wchar_t) * 2);
                }
                RegCloseKey(hk);
            }
        } else {
            HKEY hk = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\.txt\\ShellNew",
                              0, KEY_READ | KEY_SET_VALUE | sam, &hk) == ERROR_SUCCESS) {
                std::wstring owner, nullFile;
                const bool owned = queryRegString(hk, kShellNewOwnerValue, owner) &&
                                   owner == L"Pecia.v1";
                const bool knownNull = queryRegString(hk, L"NullFile", nullFile) &&
                                       nullFile.empty();
                if (owned && knownNull) {
                    RegDeleteValueW(hk, L"NullFile");
                    RegDeleteValueW(hk, kShellNewOwnerValue);
                }
                RegCloseKey(hk);
            }
            if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\txtfile",
                              0, KEY_READ | KEY_SET_VALUE | sam, &hk) == ERROR_SUCCESS) {
                DWORD ownerType = 0, ownerSize = 0;
                LONG ownerRc = RegQueryValueExW(hk, kFriendlyOwnerValue, nullptr,
                                                &ownerType, nullptr, &ownerSize);
                std::wstring friendly;
                if (ownerRc == ERROR_SUCCESS && ownerType == REG_SZ &&
                    queryRegString(hk, L"FriendlyTypeName", friendly) &&
                    friendly == kFriendlyValue) {
                    RegDeleteValueW(hk, L"FriendlyTypeName");
                    RegDeleteValueW(hk, kFriendlyOwnerValue);
                }
                RegCloseKey(hk);
            }
        }
    };

    regWrite(0);
    regWrite(KEY_WOW64_64KEY);

    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

// Add Pecia to the "Open with" menu for the given extensions.
// This is an add-only operation - existing entries are never removed.
// Two mechanisms work together:
//  1) Explorer OpenWithList (Explorer\FileExts\.ext\OpenWithList):
//     This is what Windows reads to build the FIRST-LEVEL "Open
//     with" submenu. We add "Pecia.exe" to the MRU list for each
//     selected extension.
//  2) OpenWithProgids (Software\Classes\.ext\OpenWithProgids):
//     This feeds the "Choose another app" dialog. We register a
//     ProgID "Pecia" with our shell\open\command and add a REG_NONE
//     entry for each extension. Works for ALL extensions, even
//     those with no existing file association (e.g. .py, .srt).
// We also keep Applications\Pecia.exe as a fallback for the
// "Choose another app" dialog.
static void applyOpenWithRegistry(const std::wstring &openWithExts) {
    std::wstring exeCmd = getExePathW();
    std::wstring exeName = getExeNameW();
    // Never register an empty/truncated command after module-path failure.
    if (exeCmd.empty() || exeName.empty()) return;
    std::vector<std::wstring> exts = splitExts(openWithExts);

    auto regWrite = [&](DWORD sam) {
        HKEY hk;
        // Register the ProgID command line.
        if (RegCreateKeyExW(HKEY_CURRENT_USER,
                            L"Software\\Classes\\Pecia\\shell\\open\\command",
                            0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE | sam, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
            RegSetValueExW(hk, nullptr, 0, REG_SZ, (const BYTE*)exeCmd.c_str(),
                           (DWORD)((exeCmd.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(hk);
        }
        // Also register under Applications\Pecia.exe (used by the
        // "Choose another app" dialog as a fallback).
        if (RegCreateKeyExW(HKEY_CURRENT_USER,
                            L"Software\\Classes\\Applications\\Pecia.exe\\shell\\open\\command",
                            0, nullptr, REG_OPTION_NON_VOLATILE, KEY_WRITE | sam, nullptr, &hk, nullptr) == ERROR_SUCCESS) {
            RegSetValueExW(hk, nullptr, 0, REG_SZ, (const BYTE*)exeCmd.c_str(),
                           (DWORD)((exeCmd.size() + 1) * sizeof(wchar_t)));
            RegCloseKey(hk);
        }
        // Add OpenWithProgids entries for the selected extensions.
        // REG_NONE with zero bytes is the standard type used by Windows
        // and other apps (Positron, QoderCN, etc.) for these entries.
        for (const auto &ext : exts) {
            // NOTE: the trailing separator matters - without it the key
            // became "Software\Classes.txt\OpenWithProgids" (ext starts
            // with a dot, not a backslash), so these entries never landed
            // where Windows looks for them.
            std::wstring key = L"Software\\Classes\\" + ext + L"\\OpenWithProgids";
            HKEY extHk;
            if (RegCreateKeyExW(HKEY_CURRENT_USER, key.c_str(), 0, nullptr,
                                REG_OPTION_NON_VOLATILE, KEY_WRITE | sam, nullptr, &extHk, nullptr) == ERROR_SUCCESS) {
                RegSetValueExW(extHk, L"Pecia", 0, REG_NONE, nullptr, 0);
                RegCloseKey(extHk);
            }
        }
        // Add Pecia.exe to the Explorer OpenWithList for each selected
        // extension. This is what makes Pecia appear in the FIRST-LEVEL
        // "Open with" submenu (right-click → Open with → Pecia).
        // OpenWithProgids alone only puts us in "Choose another app".
        for (const auto &ext : exts) {
            addToOpenWithList(ext, exeName, sam);
        }
    };

    regWrite(0);
    regWrite(KEY_WOW64_64KEY);

    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
}

// Tab widths offered in the settings dialog (in spaces).
// The INI value is constrained to one of these; any other value
// read back from settings.ini falls back to 4 (the default).
static const int g_tabWidths[] = { 2, 4, 8 };
static const int g_tabWidthCount = sizeof(g_tabWidths) / sizeof(g_tabWidths[0]);

// Height of the custom-drawn title bar (mirrors InfoWindow / main window).
SettingsDialog::SettingsDialog(int w, int h, const char *title, const Theme *theme,
                       int uiFontSize, int pad)
    : DialogBase(w, h + TITLE_H, title, theme, uiFontSize, ModalDialog), m_theme(theme), m_uiFontSize(uiFontSize), m_pad(pad) {
    // ---- 宽度自适应（必须在 initShell 之前定下来）------------------------
    // 两列各按当前语言实测最长的文案定宽，而不是写死数字：
    //   · 标签列原来固定 110px，翻译后的法/德/意/俄标签（"À l'ouverture des
    //     fichiers .md"）比它宽一倍多，直接被裁掉；
    //   · 控件列原来固定 440px，是按法语复选框（"Nettoyer les fichiers
    //     temporaires de plus de 7 jours"）配的，于是中文界面下"搜索引擎"
    //     输入框也宽到 442px —— 用户 2026-10-31 反馈"太宽了"。
    // 现在两列都按 fl_width 实测，中文界面自然收窄（约 490px），法/俄自动变宽。
    // 注意：只能在这里改宽度，标题栏/按钮栏/滚动区都是按 w() 建的。
    // Measuring text needs a selected font: fl_width() before fl_font() makes
    // FLTK look up size 0, fl_find_font() answers -1 and fc_face() reads
    // fonts[-1] - a crash, not a wrong number.
    fl_font(FL_HELVETICA, uiFontSize);
    static const char *kLabelKeys[] = {
        "settings.tabwidth", "settings.longline", "settings.searchurl",
        "settings.autosave", "settings.autopreviewmd",
    };
    // 占据控件列的复选框文案（Fl_Check_Button 的标签不换行，宽度不够就被裁）
    // m040 S3: the switcher column is part of the width the rows need, and it
    // is measured the same way here as in the layout below (same cap).
    // The rail measures itself: the dialog asks for the width instead of
    // repeating the label arithmetic (two copies drift, and the rail clips
    // its own labels).
    const std::vector<std::string> navLabels = SettingsNav::pageLabels();
    const int navNeed = SettingsNav::widthFor(navLabels, uiFontSize);

    static const char *kCtrlKeys[] = {
        "settings.autoindent",   "settings.detecturls",   "settings.cleanuptemp",
        "settings.trimtrailing", "settings.trimleading",  "settings.trimending",
        "settings.expandtabs",   "settings.multitab",     "settings.fixedstartupdoc",
        "settings.newtxtdoc",    "settings.pastemedia",
    };
    int labelNeed = 110;
    for (const char *k : kLabelKeys) {
        const int px = (int)(fl_width(I18n::get(k)) + 0.5f) + 12;
        if (px > labelNeed) labelNeed = px;
    }
    if (labelNeed > 250) labelNeed = 250;   // 再长就截断，不无限撑窗

    // 控件列：320 是输入框（搜索引擎 URL 模板）的可读下限；超过 520 就截断，
    // 否则一个超长翻译会把整个对话框撑到屏幕外。
    int ctrlNeed = 320;
    for (const char *k : kCtrlKeys) {
        const int px = (int)(fl_width(I18n::get(k)) + 0.5f) + 28;   // 复选框方块+间距
        if (px > ctrlNeed) ctrlNeed = px;
    }
    if (ctrlNeed > 520) ctrlNeed = 520;

    const int minW = 12 * 2 + navNeed + 16 + labelNeed + 20 + ctrlNeed;
    const int grownW = (w < minW) ? minW : w;

    begin();
    initShell(title);
    // The width is decided above but applied only now: DialogBase::resize()
    // refreshes the rounded-corner region and the window shadow, and neither
    // exists before initShell() has built the chrome. (This call used to be
    // unreachable - minW stayed under the 480/520 the callers pass; the
    // switcher column pushed it over, and the window died on the shadow.)
    // ParamDialog already resizes after initShell for the same reason.
    if (grownW != w) {
        w = grownW;
        size(w, h + TITLE_H);
    }

    int margin = 12;
    int rowH = 24;

    // Height: the TALLEST page decides the content height (kRowsPerGroup
    // below), and the window is that tall - no cap, no scrollbar. Row counts
    // must match the actual controls per page (currently 21: edit 6,
    // save&exit 6, interface&system 5 - one of them with a +4 gap, AI 4),
    // m040 S3: vertical pages instead of one long scrolling column. The
    // window is as tall as its TALLEST page (6 rows today) and never scrolls -
    // the user asked for the browser-style switcher and accepted a fixed
    // height over a scrollbar that hid half of every page.
    static const int kRowsPerGroup[] = { 6, 6, 5, 4 };   // edit / save / ui+sys / AI
    int maxRows = 0;
    for (int r : kRowsPerGroup) if (r > maxRows) maxRows = r;
    const int pageRowsH = maxRows * (rowH + 6);
    // m_pad above and below the rows, plus the bottom button bar: the page
    // area has to be at least as tall as the tallest page or its last row
    // would sit under the button bar.
    const int needH = pageRowsH + 2 * m_pad + gBarH;
    // Height is DERIVED, not a request: one page is six rows, and the 480 the
    // callers used to pass would leave half the window empty below it.
    if (h != needH) {
        h = needH;
        size(w, h + TITLE_H);
    }

    int labelW = labelNeed;
    // Rows sit right of the switcher: rowMargin is the left edge of a row's
    // label column inside a page (the old flat layout used `margin` here).
    // There is no divider column any more - the rail and the page are told
    // apart by their tone alone, so the gap is plain padding.
    const int rowMargin = navNeed + margin;
    int ctrlW = w - rowMargin - margin - labelW - 20;
    if (ctrlW < 120) ctrlW = 120;

    int btnH = gBtnH;
    // Bottom button bar: same height as the title bar, buttons centered.
    // Flush to the very bottom of the window.
    int btnBarY = TITLE_H + h - gBarH;      // bottom bar top (window coords)
    // Flush under the title bar: the rail is part of this area, and starting
    // the area one pad lower left a white band between the title bar and the
    // switcher (user 2026-11-27: "顶部白色不要了"). The rows keep their own
    // padding inside it via rowsY.
    const int contentY = TITLE_H;
    const int contentH = btnBarY - contentY;
    const int rowsY = contentY + m_pad;

    Fl_Group *content = new Fl_Group(0, contentY, w, contentH);
    m_content = content;
    content->box(FL_FLAT_BOX);
    content->color(theme ? theme->colors().background1 : FL_WHITE);
    content->begin();

    int y = rowsY;                    // row cursor, reset per page

    const int pageX = rowMargin;
    const int pageY = rowsY;
    const int pageW = w - rowMargin - margin;
    const int pageH = contentH - 2 * m_pad;

    m_nav = new SettingsNav(0, contentY, navNeed, contentH, theme, uiFontSize);
    m_nav->setItems(navLabels);

    // One page per group. beginPage() closes the previous page and puts the
    // row cursor back at the page top; every `new` in between parents itself
    // into the page that is current.
    auto beginPage = [&](int idx) {
        // Closing the previous page hands 'current' back to `content`, which
        // is where the next page group is parented.
        if (!m_pages.empty()) m_pages.back()->end();
        Fl_Group *pg = new Fl_Group(pageX, pageY, pageW, pageH);
        pg->box(FL_NO_BOX);
        pg->begin();
        m_pages.push_back(pg);
        y = pageY;
        (void)idx;
    };

    beginPage(0);

    // One tone for every field in this dialog, taken from the shared helper
    // so the fields here match the main window's inputs (square corners).
    static const ThemeColors kNoTheme;
    const ThemeColors &inkTone = theme ? theme->colors() : kNoTheme;

    // --- Tab width (2 / 4 / 8 spaces) ---
    new Fl_Box(FL_NO_BOX, rowMargin, y, labelW, rowH, I18n::get("settings.tabwidth"));
    m_tabWidthChoice = new SettingsChoice(rowMargin + labelW, y, 80, rowH);
    for (int i = 0; i < g_tabWidthCount; ++i) {
        char buf[8];
        snprintf(buf, sizeof(buf), "%d", g_tabWidths[i]);
        m_tabWidthChoice->add(buf);
    }
    y += rowH + 6;

    // --- Long line marker (0 = off, >0 = column) ---
    new Fl_Box(FL_NO_BOX, rowMargin, y, labelW, rowH, I18n::get("settings.longline"));
    m_longLineInput = new BlinkIntInput(rowMargin + labelW, y, 80, rowH);
    applyInputTone(m_longLineInput, inkTone);
    m_longLineInput->value("0");
    y += rowH + 6;

    // --- Search engine URL template (%s = selection) ---
    new Fl_Box(FL_NO_BOX, rowMargin, y, labelW, rowH, I18n::get("settings.searchurl"));
    m_searchUrlInput = new ThemedInput(rowMargin + labelW, y, ctrlW, rowH, inkTone);
    y += rowH + 6;

    // --- Auto indent（编辑行为，属编辑分组）---
    m_autoIndentChk = new Fl_Check_Button(rowMargin + labelW, y, ctrlW, rowH,
                                            I18n::get("settings.autoindent"));
    y += rowH + 6;

    // --- Detect URLs（编辑行为，属编辑分组）---
    m_detectUrlsChk = new Fl_Check_Button(rowMargin + labelW, y, ctrlW, rowH,
        I18n::get("settings.detecturls"));
    y += rowH + 6;

    // --- 粘贴图片/文件时插入路径（唯一会建目录+写文件的编辑动作，默认关）---
    // 素材目录名不设选项：它恒等于"文档名去后缀"（bba.txt → bba\），
    // 一旦允许多篇文档共用一个目录，拷走一篇就带不走图了。
    m_pasteMediaChk = new Fl_Check_Button(rowMargin + labelW, y, ctrlW, rowH,
        I18n::get("settings.pastemedia"));
    y += rowH + 6;

    beginPage(1);
    new Fl_Box(FL_NO_BOX, rowMargin, y, labelW, rowH, I18n::get("settings.autosave"));
    m_autoSaveChoice = new SettingsChoice(rowMargin + labelW, y, 120, rowH);
    m_autoSaveChoice->add(I18n::get("settings.autosaveitems"));
    y += rowH + 6;

    // --- Clean temp files older than 7 days (exit) ---
    m_cleanupTempChk = new Fl_Check_Button(rowMargin + labelW, y, ctrlW, rowH,
        I18n::get("settings.cleanuptemp"));
    y += rowH + 6;

    // --- Trim trailing whitespace on save ---
    m_trimTrailingChk = new Fl_Check_Button(rowMargin + labelW, y, ctrlW, rowH,
                                              I18n::get("settings.trimtrailing"));
    y += rowH + 6;

    // --- Trim leading blank (document start) ---
    m_trimLeadingChk = new Fl_Check_Button(rowMargin + labelW, y, ctrlW, rowH,
        I18n::get("settings.trimleading"));
    y += rowH + 6;

    // --- Trim ending blank (document end) ---
    m_trimEndingChk = new Fl_Check_Button(rowMargin + labelW, y, ctrlW, rowH,
        I18n::get("settings.trimending"));
    y += rowH + 6;

    // --- Expand tabs on save ---
    m_expandTabsChk = new Fl_Check_Button(rowMargin + labelW, y, ctrlW, rowH,
        I18n::get("settings.expandtabs"));
    y += rowH + 6;

    beginPage(2);

    // --- Multi tab ---
    m_multiTabChk = new Fl_Check_Button(rowMargin + labelW, y, ctrlW, rowH,
                                          I18n::get("settings.multitab"));
    y += rowH + 6;

    // --- 固定启动文档：无其它 Pecia 进程时，启动直接打开 exe 同级目录的 Test.txt ---
    m_fixedStartupDocChk = new Fl_Check_Button(rowMargin + labelW, y, ctrlW, rowH,
                                               I18n::get("settings.fixedstartupdoc"));
    y += rowH + 6;

    // --- 打开 .md/.markdown 时做什么：无操作 / 分屏预览 / 仅预览 ---
    // 三态而不是开关：选"仅预览"就等于把 Pecia 当 Markdown 阅读器用（没有
    // 编辑区）。"无操作"保留原来的默认行为（不主动开预览）。
    // 只对"新打开的文件"生效（MainWindow::openFile 末尾），切标签页 /
    // 另存为 / 重新打开已开的文件都不触发。渲染延后一帧执行，避免大文档把
    // "打开"这一步本身拖成白屏无响应。
    new Fl_Box(FL_NO_BOX, rowMargin, y, labelW, rowH,
               I18n::get("settings.autopreviewmd"));
    m_autoPreviewChoice = new SettingsChoice(rowMargin + labelW, y, 160, rowH);
    m_autoPreviewChoice->add(I18n::get("settings.autopreviewitems"));
    y += rowH + 6;

    // --- System Integration ---
    m_integNewTxt = new Fl_Check_Button(rowMargin + labelW, y, ctrlW, rowH,
        I18n::get("settings.newtxtdoc"));
    y += rowH + 4;
    // "Add to file Open with menu" button opens the ExtensionsDialog.
    // Width auto-fits the label text (so it adapts to language changes),
    // left-aligned with the other checkboxes (same X as Multi tab etc.).
    // Label is centered inside.
    {
        fl_font(FL_HELVETICA, uiFontSize);
        const char *kLabel = I18n::get("settings.addopenwith");
        int txtW = (int)(fl_width(kLabel) + 0.5);
        int btnW = txtW + 16;  // 8px padding on each side
        int btnX = rowMargin + labelW;  // left-align with checkboxes
        m_chooseExtsBtn = new HoverButton(btnX, y, btnW, rowH, kLabel);
    }
    m_chooseExtsBtn->callback(cbChooseExts, this);
    m_chooseExtsBtn->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
    y += rowH + 6;

    // 这三个键的唯一写入口。对话栏以前自己开一个窗写同一批键，两处写
    // 一处读就是两套口径；现在对话栏只读，改配置回到选项窗。
    beginPage(3);

    new Fl_Box(FL_NO_BOX, rowMargin, y, labelW, rowH, I18n::get("ai.endpoint"));
    m_aiEndpoint = new ThemedInput(rowMargin + labelW, y, ctrlW, rowH, inkTone);
    y += rowH + 6;

    new Fl_Box(FL_NO_BOX, rowMargin, y, labelW, rowH, I18n::get("ai.model"));
    m_aiModel = new ThemedInput(rowMargin + labelW, y, ctrlW, rowH, inkTone);
    y += rowH + 6;

    new Fl_Box(FL_NO_BOX, rowMargin, y, labelW, rowH, I18n::get("ai.key"));
    const int showKeyW = 64;
    const int keyGap = 6;
    m_aiKey = new ThemedInput(rowMargin + labelW, y,
                              ctrlW - showKeyW - keyGap, rowH, inkTone);
    m_aiKey->type(FL_SECRET_INPUT);
    m_aiKeyShow = new HoverButton(rowMargin + labelW + m_aiKey->w() + keyGap,
                                  y, showKeyW, rowH,
                                  I18n::get("ai.show"));
    // Match the other HoverButtons (OK/Cancel): same themed face, hover and
    // press feedback. Previously it kept FLTK's default grey, standing out.
    m_aiKeyShow->color(theme ? theme->colors().background2 : FL_BACKGROUND2_COLOR);
    m_aiKeyShow->selection_color(theme ? theme->colors().highlight1 : FL_SELECTION_COLOR);
    if (auto *hb = dynamic_cast<HoverButton *>(m_aiKeyShow))
        hb->setPressColor(theme ? theme->colors().highlight2 : 0);
    m_aiKeyShow->callback(cbToggleAiKeyVisible, this);
    m_aiKeyShow->labelsize(uiFontSize);
    m_aiKeyShow->labelcolor(theme ? theme->colors().text1 : FL_BLACK);
    y += rowH + 6;

    // Context depth (r042d): in conversation turns; the chat pane converts
    // to messages. Same int-input pattern as the long-line ruler on page 0.
    new Fl_Box(FL_NO_BOX, rowMargin, y, labelW, rowH, I18n::get("ai.context"));
    m_aiContext = new BlinkIntInput(rowMargin + labelW, y, 80, rowH);
    applyInputTone(m_aiContext, inkTone);
    m_aiContext->value("25");
    y += rowH + 6;
    // No "where do I get a key" button here: the page names the vendor in
    // neither its title nor its fields, and a link baked into the app points
    // at one supplier for everybody (m041, user asked for it gone).

    if (!m_pages.empty()) m_pages.back()->end();
    content->end();

    // Every control now lives in a page, so the shared styling passes walk
    // the pages - not a single flat list. A control that ended up in no page
    // would be invisible here and is what the gate counts on purpose.
    Fl_Color fg = theme ? theme->colors().text1 : FL_BLACK;
    for (Fl_Group *pg : m_pages) {
        if (!pg) continue;
        for (int i = 0; i < pg->children(); ++i) {
            Fl_Widget *wdg = pg->child(i);
            wdg->labelsize(uiFontSize);
            wdg->labelcolor(fg);
            // Label column is right-aligned; controls (x == rowMargin + labelW)
            // keep their own alignment.
            if (wdg->x() == rowMargin && dynamic_cast<Fl_Box *>(wdg))
                wdg->align(FL_ALIGN_RIGHT | FL_ALIGN_INSIDE);
        }
    }

    m_nav->setOnSelect([this](int i) { showPage(i); });
    showPage(0);

    // Style all checkboxes — same as FindReplace "Match case".
    Fl_Color chkBg = theme ? theme->colors().background1 : FL_WHITE;
    Fl_Color chkFg = theme ? theme->colors().text1 : FL_BLACK;
    auto styleChk = [&](Fl_Check_Button *cb) {
        cb->box(FL_NO_BOX);
        cb->down_box(FL_BORDER_BOX);
        cb->color(chkBg);
        cb->selection_color(theme ? theme->colors().highlight2 : FL_SELECTION_COLOR);
        cb->labelcolor(chkFg);
        cb->labelsize(uiFontSize);
    };
    styleChk(m_autoIndentChk);
    styleChk(m_multiTabChk);
    styleChk(m_fixedStartupDocChk);
    styleChk(m_trimTrailingChk);
    styleChk(m_trimLeadingChk);
    styleChk(m_trimEndingChk);
    styleChk(m_expandTabsChk);
    styleChk(m_integNewTxt);
    styleChk(m_detectUrlsChk);
    styleChk(m_pasteMediaChk);
    styleChk(m_cleanupTempChk);

    // "Add to file Open with menu" button - flat border, matching chrome color.
    {
        Fl_Color chromeCol = theme ? theme->colors().background2 : FL_BACKGROUND2_COLOR;
        m_chooseExtsBtn->color(chromeCol);
        m_chooseExtsBtn->selection_color(theme ? theme->colors().highlight1 : FL_SELECTION_COLOR);
        m_chooseExtsBtn->labelsize(uiFontSize);
        m_chooseExtsBtn->labelcolor(theme ? theme->colors().text1 : FL_BLACK);
    }

    // Choice boxes: rectangular flat border
    Fl_Color choiceBg = theme ? theme->colors().background1 : FL_WHITE;
    Fl_Color choiceFg = theme ? theme->colors().text1 : FL_BLACK;
    for (auto *ch : { m_tabWidthChoice, m_autoSaveChoice, m_autoPreviewChoice }) {
        ch->box(FL_BORDER_BOX);
        ch->down_box(FL_BORDER_BOX);
        ch->color(choiceBg);
        ch->textcolor(choiceFg);
        ch->labelsize(uiFontSize);
        ch->selection_color(theme ? theme->colors().highlight2 : FL_SELECTION_COLOR);
    }
    m_longLineInput->box(FL_BORDER_BOX);
    m_longLineInput->color(choiceBg);
    m_longLineInput->textcolor(choiceFg);
    m_longLineInput->cursor_color(choiceFg);   // caret matches the main editor
    m_longLineInput->labelsize(uiFontSize);
    m_longLineInput->selection_color(theme ? theme->colors().highlight2 : FL_SELECTION_COLOR);
    m_searchUrlInput->box(FL_BORDER_BOX);          // 与长行标记同款式
    m_searchUrlInput->color(choiceBg);
    m_searchUrlInput->textcolor(choiceFg);
    m_searchUrlInput->cursor_color(choiceFg);      // caret matches the main editor
    m_searchUrlInput->labelsize(uiFontSize);
    m_searchUrlInput->selection_color(theme ? theme->colors().highlight2 : FL_SELECTION_COLOR);

    // --- Bottom button bar (bgChrome like status bar) ---
    Fl_Color chromeCol = theme ? theme->colors().background2 : FL_BACKGROUND2_COLOR;
    Fl_Group *btnBar = new Fl_Group(0, btnBarY, w, gBarH);
    btnBar->box(FL_FLAT_BOX);
    btnBar->color(chromeCol);

    int btnY = btnBarY + (gBarH - btnH) / 2;
    const int gap = 8;
    m_okBtn = new HoverButton(0, btnY, 0, btnH, I18n::get("settings.ok"));
    m_okBtn->color(chromeCol);
    m_okBtn->selection_color(theme ? theme->colors().highlight1 : FL_SELECTION_COLOR);
    if (auto *hb = dynamic_cast<HoverButton *>(m_okBtn))
        hb->setPressColor(theme ? theme->colors().highlight2 : 0);
    m_okBtn->labelsize(uiFontSize);
    m_okBtn->labelcolor(theme ? theme->colors().text1 : FL_BLACK);
    m_okBtn->callback(cbOk, this);

    m_cancelBtn = new HoverButton(0, btnY, 0, btnH, I18n::get("settings.cancel"));
    m_cancelBtn->color(chromeCol);
    m_cancelBtn->selection_color(theme ? theme->colors().highlight1 : FL_SELECTION_COLOR);
    if (auto *hb = dynamic_cast<HoverButton *>(m_cancelBtn))
        hb->setPressColor(theme ? theme->colors().highlight2 : 0);
    m_cancelBtn->labelsize(uiFontSize);
    m_cancelBtn->labelcolor(theme ? theme->colors().text1 : FL_BLACK);
    m_cancelBtn->callback(cbCancel, this);

    // Auto-width right-aligned row: [OK] [Cancel].
    fitButtonRow({m_okBtn, m_cancelBtn}, w, btnBarY + gBarH / 2, margin, gap);

    btnBar->resizable(nullptr);
    btnBar->end();

    // The shared title bar is created by DialogBase (initShell).
    end();
    finalizeShell();
}

SettingsDialog::~SettingsDialog() = default;

void SettingsDialog::loadFrom(const Config &cfg) {
    // Tab width: map the persisted value to one of {2, 4, 8}.
    // Anything else (e.g. edited manually in settings.ini) falls back
    // to 4, which is also the default for a fresh install.
    int tw = cfg.getTabWidth();
    int twIdx = 1;  // default = 4
    for (int i = 0; i < g_tabWidthCount; ++i) {
        if (g_tabWidths[i] == tw) { twIdx = i; break; }
    }
    m_tabWidthChoice->value(twIdx);

    m_autoIndentChk->value(cfg.getAutoIndent() ? 1 : 0);
    m_multiTabChk->value(cfg.getMultiTab() ? 1 : 0);
    m_fixedStartupDocChk->value(cfg.getFixedStartupDoc() ? 1 : 0);
    // 打开 .md 时做什么：0=无操作 1=分屏预览 2=仅预览（枚举下标与选项同序）
    m_autoPreviewChoice->value(cfg.getAutoPreviewMode());
    m_trimTrailingChk->value(cfg.getTrimTrailingWhitespace() ? 1 : 0);
    m_trimLeadingChk->value(cfg.getTrimLeadingBlank() ? 1 : 0);
    m_trimEndingChk->value(cfg.getTrimEndingBlank() ? 1 : 0);
    m_expandTabsChk->value(cfg.getExpandTabsOnSave() ? 1 : 0);

    // Auto-save interval: map 0,30,60,120,300 → index 0..4
    int as = cfg.getAutoSaveInterval();
    static const int asVals[] = { 0, 30, 60, 120, 300 };
    int asIdx = 0;
    for (int i = 0; i < 5; ++i) { if (asVals[i] == as) { asIdx = i; break; } }
    m_autoSaveChoice->value(asIdx);

    // System integration: read current registry state.
    // The "New > Text Document" entry is enabled if .txt\ShellNew\NullFile
    // exists. The "Open with" master switch is enabled if at least one
    // extension (preset OR custom from the INI) has a Pecia entry under
    // OpenWithProgids.
    m_integNewTxt->value(regKeyExists(HKEY_CURRENT_USER, L"Software\\Classes\\.txt\\ShellNew", L"NullFile") ? 1 : 0);
    m_initialNewTxt = m_integNewTxt->value() != 0;

    // The extension selection is deliberately NOT restored from the INI:
    // registering Pecia in the "Open with" menu is a one-shot, overwrite
    // -style action that only ever happens when the user presses OK in the
    // ExtensionsDialog. Restoring a previous selection (or defaulting to all
    // 20 presets) would make merely opening the dialog look like "these are
    // already associated", which is exactly what we must avoid.
    m_openWithExts.clear();

    m_detectUrlsChk->value(cfg.getDetectUrls() ? 1 : 0);
    m_pasteMediaChk->value(cfg.getPasteMediaPath() ? 1 : 0);
    m_cleanupTempChk->value(cfg.getCleanupTempOld() ? 1 : 0);

    char urlBuf[512];
    cfg.getSearchEngineUrl(urlBuf, sizeof(urlBuf));
    m_searchUrlInput->value(urlBuf);

    char llBuf[16];
    snprintf(llBuf, sizeof(llBuf), "%d", cfg.getLongLineMarker());
    m_longLineInput->value(llBuf);

    char aiBuf[512];
    cfg.getAiEndpoint(aiBuf, sizeof(aiBuf), "");
    m_aiEndpoint->value(aiBuf);
    m_aiHttpAcceptedEndpoint = aiEndpointNeedsHttpWarning(aiBuf)
        ? trimAiEndpoint(aiBuf) : "";
    cfg.getAiModel(aiBuf, sizeof(aiBuf), "");
    m_aiModel->value(aiBuf);
    cfg.getAiKey(aiBuf, sizeof(aiBuf), "");
    m_aiKey->value(aiBuf);

    char ctxBuf[16];
    snprintf(ctxBuf, sizeof(ctxBuf), "%d", cfg.getAiContextTurns());
    m_aiContext->value(ctxBuf);
}

bool SettingsDialog::confirmAiHttpIfNeeded() {
    const std::string ep = trimAiEndpoint(
        m_aiEndpoint && m_aiEndpoint->value() ? m_aiEndpoint->value() : "");
    if (!aiEndpointNeedsHttpWarning(ep)) return true;
    if (m_aiHttpAcceptedEndpoint == ep) return true;
    if (ui::g_smokeMode) {
        m_aiHttpAcceptedEndpoint = ep;
        return true;
    }
    const bool chinese = strncmp(I18n::currentCode(), "zh", 2) == 0;
    const char *title = chinese ? "不安全的 AI 连接" : "Insecure AI connection";
    const char *message = chinese
        ? "该 API 地址不是本机回环地址，却使用明文 HTTP。\nAPI Key 和对话内容可能被网络中的其他方读取或篡改。\n\n仍要保存并使用吗？"
        : "This non-loopback API endpoint uses plain HTTP.\nThe API key and conversation may be read or modified on the network.\n\nSave and use it anyway?";
    const char *yes = chinese ? "仍然使用" : "Use anyway";
    const char *no = chinese ? "返回修改" : "Go back";
    ConfirmDialog confirm(title, message, yes, no, nullptr,
                          m_theme, m_uiFontSize);
    if (confirm.run() != 0) return false;
    m_aiHttpAcceptedEndpoint = ep;
    return true;
}

bool SettingsDialog::confirmShellNewIfNeeded() {
    const bool requested = m_integNewTxt && m_integNewTxt->value() != 0;
    if (requested == m_initialNewTxt || m_shellNewAccepted) return true;
    HKEY hk = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
                      L"Software\\Classes\\.txt\\ShellNew", 0,
                      KEY_READ | KEY_WOW64_64KEY, &hk) != ERROR_SUCCESS)
        return true; // absent: Pecia may create its own marked values
    std::wstring owner;
    const bool ours = queryRegString(hk, kShellNewOwnerValue, owner) &&
                      owner == L"Pecia.v1";
    RegCloseKey(hk);
    const bool hasNull = regKeyExists(
        HKEY_CURRENT_USER, L"Software\\Classes\\.txt\\ShellNew", L"NullFile");
    if (ours || !hasNull) return true;

    if (ui::g_smokeMode) {
        m_shellNewAccepted = true;
        return true;
    }
    const bool chinese = strncmp(I18n::currentCode(), "zh", 2) == 0;
    ConfirmDialog confirm(
        chinese ? "新建文本文档" : "New Text Document",
        chinese
            ? "系统中已存在其他程序创建的 .txt 新建菜单值。\nPecia 不会覆盖或删除这些值；继续也只会保留它们。\n\n是否继续？"
            : "An existing .txt New-menu value belongs to another program.\nPecia will not overwrite or remove it; continuing leaves it unchanged.\n\nContinue anyway?",
        chinese ? "继续" : "Continue",
        chinese ? "取消" : "Cancel", nullptr, m_theme, m_uiFontSize);
    if (confirm.run() != 0) return false;
    m_shellNewAccepted = true;
    return true;
}

bool SettingsDialog::saveTo(Config &cfg) {
    if (!confirmAiHttpIfNeeded() || !confirmShellNewIfNeeded()) return false;
    bool changed = false;

    // Tab width: 2 / 4 / 8 only. We always write back the chosen value
    // (even if it equals the previous one) so a stale INI entry like
    // tab_width=6 gets normalized to 4 on the next save.
    int twIdx = m_tabWidthChoice->value();
    int tw = (twIdx >= 0 && twIdx < g_tabWidthCount) ? g_tabWidths[twIdx] : 4;
    if (cfg.getTabWidth() != tw) {
        cfg.setTabWidth(tw);
        changed = true;
    }

    bool ai = m_autoIndentChk->value() != 0;
    if (cfg.getAutoIndent() != ai) {
        cfg.setAutoIndent(ai);
        changed = true;
    }

    bool mt = m_multiTabChk->value() != 0;
    if (cfg.getMultiTab() != mt) {
        // The actual UI switch (detaching tabs when turning OFF, or
        // switching layout when turning ON) is handled by the caller in
        // applySettings() - we only persist the choice here. If the
        // caller's detach fails (user cancels a Save As prompt), it
        // will revert this entry.
        cfg.setMultiTab(mt);
        changed = true;
    }

    // 固定启动文档：无其它 Pecia 进程时，启动直接打开 exe 同级目录的 Test.txt
    bool fsd = m_fixedStartupDocChk->value() != 0;
    if (cfg.getFixedStartupDoc() != fsd) {
        cfg.setFixedStartupDoc(fsd);
        changed = true;
    }

    // 打开 .md/.markdown 时做什么：纯持久化，实际生效在下次打开文件时。
    int apm = m_autoPreviewChoice->value();
    if (apm < Config::AutoPreviewNone || apm > Config::AutoPreviewOnly)
        apm = Config::AutoPreviewNone;
    if (cfg.getAutoPreviewMode() != apm) {
        cfg.setAutoPreviewMode(apm);
        changed = true;
    }

    bool tt = m_trimTrailingChk->value() != 0;
    if (cfg.getTrimTrailingWhitespace() != tt) {
        cfg.setTrimTrailingWhitespace(tt);
        changed = true;
    }

    bool tl = m_trimLeadingChk->value() != 0;
    if (cfg.getTrimLeadingBlank() != tl) {
        cfg.setTrimLeadingBlank(tl);
        changed = true;
    }

    bool te = m_trimEndingChk->value() != 0;
    if (cfg.getTrimEndingBlank() != te) {
        cfg.setTrimEndingBlank(te);
        changed = true;
    }

    bool ex = m_expandTabsChk->value() != 0;
    if (cfg.getExpandTabsOnSave() != ex) {
        cfg.setExpandTabsOnSave(ex);
        changed = true;
    }

    // Auto-save interval
    static const int asVals[] = { 0, 30, 60, 120, 300 };
    int asIdx = m_autoSaveChoice->value();
    int as = (asIdx >= 0 && asIdx < 5) ? asVals[asIdx] : 0;
    if (cfg.getAutoSaveInterval() != as) {
        cfg.setAutoSaveInterval(as);
        changed = true;
    }

    // System integration: apply "New > Text Document" registry changes.
    // The "Open with" registry entries are NOT touched here at all - they
    // are written only when the ExtensionsDialog is confirmed (see
    // cbChooseExts), so the Options dialog's OK can never associate
    // anything on its own.
    bool newTxt = m_integNewTxt->value() != 0;
    // Only touch the registry (and notify Explorer) when this switch
    // actually changed. It used to run unconditionally on every OK, so
    // closing Options always flashed the whole desktop - and with the
    // box off it also ran the cleanup branch, deleting .txt\\ShellNew
    // and forcing .txt back to txtfile even when nothing was edited.
    if (newTxt != m_initialNewTxt) {
        applyNewTxtRegistry(newTxt);
        m_initialNewTxt = newTxt;
        // Mark changed so the caller refreshes things even if only the
        // registry was updated (the INI value itself is unchanged).
        changed = true;
    }

    bool du = m_detectUrlsChk->value() != 0;
    if (cfg.getDetectUrls() != du) {
        cfg.setDetectUrls(du);
        changed = true;
    }

    // 粘贴图片/文件时插入路径（素材目录恒为"文档名去后缀"，无可配置项）
    bool pm = m_pasteMediaChk->value() != 0;
    if (cfg.getPasteMediaPath() != pm) {
        cfg.setPasteMediaPath(pm);
        changed = true;
    }

    bool ct = m_cleanupTempChk->value() != 0;
    if (cfg.getCleanupTempOld() != ct) {
        cfg.setCleanupTempOld(ct);
        changed = true;
    }

    // 搜索引擎 URL 模板（%s = 选中内容）。空串也是合法值：清空输入框必须
    // 写回，否则已保存的模板永远删不掉。
    const char *su = m_searchUrlInput->value();
    const char *url = su ? su : "";
    char cur[512];
    cfg.getSearchEngineUrl(cur, sizeof(cur));
    if (strcmp(cur, url) != 0) {
        cfg.setSearchEngineUrl(url);
        changed = true;
    }

    // Upper bound matches Config::validateKey("long_line_marker", 0, 0, 999):
    // a larger value would be repaired on the next startup and can overflow
    // the editor's column * char-width painter in the meantime.
    int ll = parseBoundedInt(m_longLineInput->value(), 0, 999);
    if (cfg.getLongLineMarker() != ll) {
        cfg.setLongLineMarker(ll);
        changed = true;
    }

    // m040: hand-typed endpoint/model/key are trimmed the way the old AI
    // dialog trimmed them - a trailing space in a URL is a silent 404.
    {
        char aiCur[512];
        const std::string ep = trimAiEndpoint(m_aiEndpoint->value());
        cfg.getAiEndpoint(aiCur, sizeof(aiCur), "");
        if (ep != aiCur) {
            cfg.setAiEndpoint(ep.c_str());
            changed = true;
        }
        const std::string md = trimAiEndpoint(m_aiModel->value());
        cfg.getAiModel(aiCur, sizeof(aiCur), "");
        if (md != aiCur) { cfg.setAiModel(md.c_str()); changed = true; }
        const std::string ky = trimAiEndpoint(m_aiKey->value());
        cfg.getAiKey(aiCur, sizeof(aiCur), "");
        if (ky != aiCur) { cfg.setAiKey(ky.c_str()); changed = true; }

        // Context turns: atoi of a garbage string is 0, which the setter
        // clamps to the minimum; a huge number clamps to the maximum. A
        // blank field stays blank-on-reload only if unchanged, so normalize
        // always (same policy as the tab-width normalization above).
        int ctx = parseBoundedInt(m_aiContext->value(),
                                  Config::kMinAiContextTurns,
                                  Config::kMaxAiContextTurns);
        int curCtx = cfg.getAiContextTurns();
        int clamped = ctx < Config::kMinAiContextTurns ? Config::kMinAiContextTurns
                    : ctx > Config::kMaxAiContextTurns ? Config::kMaxAiContextTurns
                                                       : ctx;
        cfg.setAiContextTurns(clamped);
        if (clamped != curCtx) changed = true;
    }

    return changed;
}

int SettingsDialog::handle(int event) {
    // User-assignable OK shortcut (Window > Button > OK): trigger the
    // OK button before any focused input widget eats the key.
    if (event == FL_KEYDOWN || event == FL_SHORTCUT) {
        if (dialogOkShortcutMatches(Fl::event_key(), Fl::event_state())) {
            cbOk(nullptr, this);
            return 1;
        }
    }
    return DialogBase::handle(event);
}

bool SettingsDialog::runModal() {
    // Center on screen (mirrors InfoWindow::show()).
    position((Fl::w() - w()) / 2, (Fl::h() - h()) / 2);

    m_okBtn->when(FL_WHEN_RELEASE);
    m_cancelBtn->when(FL_WHEN_RELEASE);
    // user_data holds the "accepted" flag (0 = cancelled). Reset it so
    // closing via the title bar X counts as cancel.
    user_data(reinterpret_cast<void *>((intptr_t)0));
    show();

#if defined(_WIN32)
    HWND hwnd = (HWND)fl_xid(this);
    // Make sure the dialog shows up on the taskbar like a real window.
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE,
                      GetWindowLongPtrW(hwnd, GWL_EXSTYLE) | WS_EX_APPWINDOW);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                 SWP_NOACTIVATE | SWP_FRAMECHANGED);

#endif

    while (shown()) Fl::wait();
    // After the loop exits, we check whether the OK button was clicked
    // by looking at user_data (stashed by cbOk / cbCancel). The title
    // bar close button just calls hide() without touching user_data, so
    // it correctly counts as cancel (user_data stays 0).
    return reinterpret_cast<intptr_t>(user_data()) != 0;
}

void SettingsDialog::cbOk(Fl_Widget * /*w*/, void *data) {
    SettingsDialog *self = static_cast<SettingsDialog *>(data);
    if (!self) return;
    // Confirm before hiding: "Go back"/Cancel must leave the options dialog
    // open and saveTo() must not write a partially accepted settings page.
    if (!self->confirmAiHttpIfNeeded() ||
        !self->confirmShellNewIfNeeded()) return;
    self->user_data(reinterpret_cast<void *>((intptr_t)1));
    self->hide();
}

void SettingsDialog::cbCancel(Fl_Widget * /*w*/, void *data) {
    SettingsDialog *self = static_cast<SettingsDialog *>(data);
    if (!self) return;
    self->user_data(reinterpret_cast<void *>((intptr_t)0));
    self->hide();
}

void SettingsDialog::cbToggleAiKeyVisible(Fl_Widget *, void *data) {
    auto *self = static_cast<SettingsDialog *>(data);
    if (!self || !self->m_aiKey || !self->m_aiKeyShow) return;
    const bool reveal = self->m_aiKey->type() == FL_SECRET_INPUT;
    self->m_aiKey->type(reveal ? FL_NORMAL_INPUT : FL_SECRET_INPUT);
    self->m_aiKeyShow->copy_label(reveal
        ? I18n::get("ai.hide")
        : I18n::get("ai.show"));
    self->m_aiKey->redraw();
    self->m_aiKeyShow->redraw();
}

// ---------------------------------------------------------------------------
// ExtensionsDialog - secondary modal dialog for choosing which file
// extensions Pecia registers itself for in the "Open with" menu.
// Listed as a single column of checkboxes with "Select All" / "None"
// shortcuts. A DialogBase modal dialog (shared title bar / border).
// ---------------------------------------------------------------------------
namespace {

struct ExtensionsDialog : DialogBase {
    std::vector<Fl_Check_Button*> m_checks;
    Fl_Input *m_customInput = nullptr;
    Fl_Box   *m_customHint = nullptr;   // grey example hint inside custom input
    HoverButton  *m_allBtn = nullptr;
    HoverButton  *m_okBtn = nullptr;   // for re-positioning allBtn on toggle
    const Theme *m_theme = nullptr;

    ExtensionsDialog(int W, int H, const char *title, const Theme *theme, int uiFontSize)
        : DialogBase(W, H + TITLE_H, title, theme, uiFontSize, ModalDialog), m_theme(theme) {
        begin();
        initShell(title);

        int margin = 12;
        int rowH = 22;
        int btnH = 22;
        // Bottom button bar sits flush against the window bottom and is
        // gBarH tall - the shared convention for every dialog (a bit taller
        // than the title bar, same as Settings/Param/Confirm/Shortcut).
        // Window height is H + TITLE_H (see the DialogBase base call).
        int btnY = TITLE_H + H - gBarH;  // bottom bar top (window coords)

        // Layout: scrollable checkbox area on top, custom input row
        // immediately below it, bottom button bar at the very bottom.
        // The custom input row height matches rowH for visual consistency
        // with the checkboxes.
        int customRowH = rowH + 8;  // a bit of breathing room above the input
        int customY = btnY - customRowH;
        int scrollH = customY - TITLE_H;

        Fl_Scroll *scroll = new Fl_Scroll(0, TITLE_H, W, scrollH);
        scroll->box(FL_FLAT_BOX);
        scroll->color(theme ? theme->colors().background1 : FL_WHITE);
        scroll->scrollbar_size(10);
        scroll->scrollbar.type(FL_VERT_SLIDER);
        scroll->scrollbar.box(FL_FLAT_BOX);
        scroll->scrollbar.color(theme ? theme->colors().background1 : fl_rgb_color(170,170,170));
        scroll->scrollbar.selection_color(theme ? theme->colors().background2 : fl_rgb_color(235,235,235));

        // Two-column layout: split kAssocExts into two halves. The first
        // half fills the left column top-to-bottom, the second half fills
        // the right column. This keeps related extensions (plain text,
        // config, code, ...) visually grouped.
        const int cols = 2;
        int perCol = (kAssocExtCount + cols - 1) / cols;  // ceil(20/2) = 10
        int colW = (W - margin * 2) / cols;

        fl_font(FL_HELVETICA, uiFontSize);
        for (int i = 0; i < kAssocExtCount; ++i) {
            int col = i / perCol;
            int row = i % perCol;
            int chkX = margin + col * colW;
            int y = TITLE_H + row * rowH;
            int chkW = colW - 8;

            // All extensions are ASCII - simple narrowing copy is safe.
            // copy_label() avoids the dangling-pointer trap of the
            // Fl_Check_Button constructor (which only stores the pointer).
            char label[16];
            int n = 0;
            for (const wchar_t *p = kAssocExts[i]; *p && n < 15; ++p)
                label[n++] = (char)*p;
            label[n] = 0;

            auto *cb = new Fl_Check_Button(chkX, y, chkW, rowH, "");
            cb->copy_label(label);
            cb->box(FL_NO_BOX);
            cb->down_box(FL_BORDER_BOX);
            cb->color(theme ? theme->colors().background1 : FL_WHITE);
            cb->selection_color(theme ? theme->colors().highlight2 : FL_SELECTION_COLOR);
            cb->labelsize(uiFontSize);
            cb->labelcolor(theme ? theme->colors().text1 : FL_BLACK);
            m_checks.push_back(cb);
        }
        scroll->end();

        // Custom extension input row. Lets the user add extensions that
        // aren't in the preset list (e.g. ".py .go .rs"). Entries are
        // space-separated; leading dots are optional.
        Fl_Color editorCol = theme ? theme->colors().background1 : FL_WHITE;
        Fl_Color textCol = theme ? theme->colors().text1 : FL_BLACK;
        Fl_Group *customBar = new Fl_Group(0, customY, W, customRowH);
        customBar->box(FL_FLAT_BOX);
        customBar->color(editorCol);
        fl_font(FL_HELVETICA, uiFontSize);
        const char *kCustomLbl = I18n::get("settings.custom");
        int lblW = (int)(fl_width(kCustomLbl) + 0.5) + 12;  // text + 12px padding
        int inputX = margin + lblW;
        int inputW = W - margin - inputX;
        int inputY = customY + (customRowH - btnH) / 2;
        Fl_Box *customLbl = new Fl_Box(margin, inputY, lblW, btnH, kCustomLbl);
        customLbl->box(FL_NO_BOX);
        customLbl->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        customLbl->labelsize(uiFontSize);
        customLbl->labelcolor(textCol);
        m_customInput = new BlinkInput(inputX, inputY, inputW, btnH, "");
        m_customInput->box(FL_BORDER_BOX);
        m_customInput->color(editorCol);
        m_customInput->textcolor(textCol);
        m_customInput->textsize(uiFontSize);
        m_customInput->labelsize(uiFontSize);
        // Grey example hint inside the input (like the find bar's "Find:"
        // note): tells the user how to list multiple suffixes, using the
        // secondary-text colour. Shown only while the input is empty.
        m_customHint = new Fl_Box(inputX + 4, inputY,
                                  inputW - 6, btnH,
                                  I18n::get("settings.customhint"));
        m_customHint->box(FL_NO_BOX);
        m_customHint->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
        m_customHint->labelsize(uiFontSize);
        m_customHint->labelcolor(theme ? theme->colors().text2 : fl_rgb_color(140, 140, 140));
        m_customHint->hide();
        m_customInput->callback([](Fl_Widget * /*w*/, void *d) {
            ExtensionsDialog *self = static_cast<ExtensionsDialog *>(d);
            if (!self || !self->m_customHint) return;
            if (self->m_customInput->value()[0])
                self->m_customHint->hide();
            else
                self->m_customHint->show();
            self->m_customInput->redraw();
        }, this);
        m_customInput->when(FL_WHEN_CHANGED);
        customBar->end();

        // Bottom bar: Select All (toggle) then OK, right-aligned to the
        // dialog margin (buttons elsewhere in Pecia sit on the right, e.g.
        // the AI dialog). Each button's width is sized to its label (plus
        // padding) so they don't waste horizontal space; the toggle keeps
        // the wider of its two labels so it never jumps while switching.
        Fl_Color chromeCol = theme ? theme->colors().background2 : FL_BACKGROUND2_COLOR;
        Fl_Group *btnBar = new Fl_Group(0, btnY, W, gBarH);
        btnBar->box(FL_FLAT_BOX);
        btnBar->color(chromeCol);

        const char *kAllLbl   = I18n::get("settings.selectall");
        int gap  = 8;
        int okY  = btnY + (gBarH - btnH) / 2;
        // created with zero width; fitButtonRow sizes + right-aligns below.
        HoverButton *allBtn = new HoverButton(0, okY, 0, btnH, kAllLbl);
        HoverButton *okBtn  = new HoverButton(0, okY, 0, btnH, I18n::get("settings.ok"));
        HoverButton *cancelBtn = new HoverButton(0, okY, 0, btnH,
                                                 I18n::get("settings.cancel"));
        m_allBtn = allBtn;
        m_okBtn = okBtn;
        for (auto *b : { allBtn, okBtn, cancelBtn }) {
            b->color(chromeCol);
            b->selection_color(theme ? theme->colors().highlight1 : FL_SELECTION_COLOR);
            b->setPressColor(theme ? theme->colors().highlight2 : 0);
            b->labelsize(uiFontSize);
            b->labelcolor(theme ? theme->colors().text1 : FL_BLACK);
        }
        // Select-All button starts at its current label width; refreshToggleLabel
        // re-fits it on every toggle (so it always matches the text shown).
        allBtn->copy_label(kAllLbl);
        allBtn->fit();
        // Right-align [OK] [Cancel] with the same shared helper the Options
        // dialog uses, then pin the Select-All toggle to the left of OK.
        fitButtonRow({okBtn, cancelBtn}, W, btnY + gBarH / 2, margin, gap);
        allBtn->position(okBtn->x() - gap - allBtn->w(), okY);
        allBtn->callback([](Fl_Widget*, void *data){
            auto *self = static_cast<ExtensionsDialog*>(data);
            // Toggle: everything selected -> clear all, otherwise select all.
            bool allSel = !self->m_checks.empty();
            for (auto *cb : self->m_checks)
                if (!cb->value()) { allSel = false; break; }
            for (auto *cb : self->m_checks) allSel ? cb->clear() : cb->set();
            self->refreshToggleLabel();
        }, this);
        okBtn->callback([](Fl_Widget*, void *data){
            auto *self = static_cast<ExtensionsDialog*>(data);
            self->user_data(reinterpret_cast<void*>((intptr_t)1));
            self->hide();
        }, this);
        // Cancel (and the title bar X) leave user_data at 0, which the
        // caller reads as "not confirmed" -> nothing is written.
        cancelBtn->callback([](Fl_Widget*, void *data){
            auto *self = static_cast<ExtensionsDialog*>(data);
            self->user_data(reinterpret_cast<void*>((intptr_t)0));
            self->hide();
        }, this);
        btnBar->end();

        // Title bar (created last so it sits on top).
        // The shared title bar is created by DialogBase.
        end();
        finalizeShell();
    }

    // Update the Select All button label to match the current state:
    // all checked -> "Deselect All", otherwise "Select All".
    void refreshToggleLabel() {
        if (!m_allBtn) return;
        bool allSel = !m_checks.empty();
        for (auto *cb : m_checks)
            if (!cb->value()) { allSel = false; break; }
        m_allBtn->copy_label(I18n::get(allSel ? "settings.deselectall" : "settings.selectall"));
        // Re-fit the width to the current label and re-anchor it to the OK
        // button so it never overflows the hover box when the text changes.
        if (m_okBtn) {
            m_allBtn->fit();
            int gap = 8;
            m_allBtn->position(m_okBtn->x() - gap - m_allBtn->w(), m_allBtn->y());
        }
        m_allBtn->redraw();
    }
};

// Parse the user's "Custom:" input into a list of normalized extensions.
// Rules:
//  - Whitespace and commas are both treated as separators.
//  - A leading dot is added if missing ("py" -> ".py").
//  - ASCII letters are lowercased so ".PY" and ".py" compare equal.
//  - Entries with non-alphanumeric characters (e.g. ".c++") are skipped.
//  - Duplicates (after normalization) are removed.
static std::vector<std::wstring> parseCustomExts(const char *text) {
    std::vector<std::wstring> out;
    std::string s(text ? text : "");
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && !isalnum((unsigned char)s[i])) ++i;
        size_t start = i;
        while (i < s.size() && isalnum((unsigned char)s[i])) ++i;
        if (i > start) {
            std::string tok = s.substr(start, i - start);
            for (auto &c : tok) c = (char)tolower((unsigned char)c);
            // Reconstruct as ".ext" (with leading dot).
            std::wstring w = L".";
            for (char c : tok) w += (wchar_t)(unsigned char)c;
            // Dedup.
            bool dup = false;
            for (const auto &e : out) if (e == w) { dup = true; break; }
            if (!dup) out.push_back(w);
        }
    }
    return out;
}

} // namespace

void SettingsDialog::openExtensionsForTest() {
    // Reuse the real ExtensionsDialog construction path (width/height/rows
    // identical to cbChooseExts) but display-only: no registry changes.
    const int dlgW = 400;
    const int rowH = 22;
    const int cols = 2;
    int perCol = (kAssocExtCount + cols - 1) / cols;
    int customRowH = rowH + 8;
    const int dlgH = perCol * rowH + customRowH + TITLE_H + 12;
    // A lightweight SettingsDialog owns the theme/fonts the extensions
    // dialog needs; `this` is already such an instance in the normal flow,
    // but for the Test Dialogs entry we may not have one, so use this.
    ExtensionsDialog dlg(dlgW, dlgH, I18n::get("settings.filetype"),
                         m_theme, m_uiFontSize);
    dlg.position((Fl::w() - dlgW) / 2, (Fl::h() - dlgH - TITLE_H) / 2);
    dlg.refreshToggleLabel();
    dlg.user_data(reinterpret_cast<void *>((intptr_t)0));
    dlg.show();
    if (ui::g_smokeMode) { dlg.hide(); return; }
    while (dlg.shown()) Fl::wait();
}

void SettingsDialog::showPage(int i) {
    // Keyboard focus must not stay on a control of a page that is about to
    // be hidden: FLTK still delivers FL_KEYBOARD to it, so the user would
    // silently edit a hidden setting that OK then persists. Move the focus
    // to the switcher when it currently sits inside another page.
    Fl_Widget *focused = Fl::focus();
    bool onHiddenPage = false;
    for (Fl_Widget *p = focused; p && !onHiddenPage; p = p->parent()) {
        for (size_t k = 0; k < m_pages.size(); ++k) {
            if (p == m_pages[k] && (int)k != i) {
                onHiddenPage = true;
                break;
            }
        }
    }
    if (onHiddenPage && m_nav) Fl::focus(m_nav);
    for (size_t k = 0; k < m_pages.size(); ++k) {
        Fl_Group *pg = m_pages[k];
        if (!pg) continue;
        if ((int)k == i) pg->show();
        else             pg->hide();
    }
    if (m_nav) m_nav->setActive(i);
    if (m_content) m_content->redraw();
    redraw();
}

void SettingsDialog::cbChooseExts(Fl_Widget * /*w*/, void *data) {
    SettingsDialog *self = static_cast<SettingsDialog *>(data);
    if (!self) return;

    // Dialog width: wide enough for two columns of checkboxes plus the
    // three auto-sized bottom buttons. Height fits 10 rows (one column's
    // worth for the 20-extension preset list) plus the custom input row
    // and the title bar, with a small margin so no scrollbar appears.
    const int dlgW = 400;
    const int rowH = 22;
    const int cols = 2;
    int perCol = (kAssocExtCount + cols - 1) / cols;
    int customRowH = rowH + 8;
    const int dlgH = perCol * rowH + customRowH + TITLE_H + 12;
    ExtensionsDialog dlg(dlgW, dlgH, I18n::get("settings.filetype"), self->m_theme, self->m_uiFontSize);
    dlg.position((Fl::w() - dlgW) / 2, (Fl::h() - dlgH - TITLE_H) / 2);

    // Every visit starts from an empty selection (see the note at the
    // m_openWithExts reset above): nothing is pre-checked and the Custom box
    // starts empty, so its grey example hint is visible.
    for (int i = 0; i < kAssocExtCount; ++i) dlg.m_checks[i]->value(0);
    dlg.refreshToggleLabel();
    dlg.m_customInput->value("");
    if (dlg.m_customHint) dlg.m_customHint->show();

    dlg.user_data(reinterpret_cast<void *>((intptr_t)0));
    dlg.show();
    while (dlg.shown()) Fl::wait();

    if (reinterpret_cast<intptr_t>(dlg.user_data()) != 1) return;  // cancelled

    // Read back the selection: preset checkboxes + parsed custom input.
    self->m_openWithExts.clear();
    for (int i = 0; i < kAssocExtCount; ++i) {
        if (dlg.m_checks[i]->value()) {
            self->m_openWithExts.push_back(kAssocExts[i]);
        }
    }
    auto parsed = parseCustomExts(dlg.m_customInput->value());
    for (const auto &e : parsed) {
        // Avoid duplicating an entry that's also checked in the preset.
        bool dup = false;
        for (const auto &existing : self->m_openWithExts) {
            if (existing == e) { dup = true; break; }
        }
        if (!dup) self->m_openWithExts.push_back(e);
    }

    // Nothing selected: touch nothing at all.
    // applyOpenWithRegistry() always creates the Pecia ProgID and
    // Applications\Pecia.exe (the shared "Choose another app" pool)
    // and ends with SHChangeNotify, so calling it with an empty list
    // would still register Pecia system-wide and flash the desktop
    // even though the user picked no format. Per the contract, an
    // empty selection must be a complete no-op.
    if (self->m_openWithExts.empty()) return;

    // Immediately register the selected extensions in the registry.
    // This is an add-only operation - unchecked extensions are left
    // as-is in the registry (Windows protects OpenWithList from cleanup).
    applyOpenWithRegistry(joinExts(self->m_openWithExts));
}
