// test_config.cpp - lock-in tests for Config: defaults, round-trip
// persistence, invalid-value repair, and recent-file list. Tests run in a
// scratch directory (Config::Config(path) test hook) so the real
// settings.ini next to Pecia.exe is never touched.
#include "test_assert.h"
#include "core/Config.h"
#include "core/OpLog.h"
#include "core/PathUtils.h"

#include <FL/filename.H>   // FL_PATH_MAX

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>       // GetCurrentProcessId()

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static fs::path g_scratch;

static std::string readBytes(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

static void writeBytes(const fs::path &path, const std::string &bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

class SharedLock {
public:
    explicit SharedLock(const fs::path &path, DWORD shareMode) {
        m_handle = ::CreateFileW(path.wstring().c_str(), GENERIC_READ, shareMode,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    ~SharedLock() {
        if (m_handle != INVALID_HANDLE_VALUE) ::CloseHandle(m_handle);
    }
    bool valid() const { return m_handle != INVALID_HANDLE_VALUE; }

private:
    HANDLE m_handle = INVALID_HANDLE_VALUE;
};

static void makeScratch() {
    // PID-keyed scratch dir (same convention as test_ui_smoke) so parallel
    // ctest runs never wipe each other's settings.ini.
    g_scratch = fs::temp_directory_path() /
                ("pecia_cfg_test_" + std::to_string(::GetCurrentProcessId()));
    fs::remove_all(g_scratch);
    fs::create_directories(g_scratch);
}

// ---------------------------------------------------------------------------
// Defaults
// ---------------------------------------------------------------------------

static void test_defaults() {
    Config c(g_scratch);
    CHECK(c.getWrap());
    CHECK(c.getLineNumbers());
    CHECK_EQ(c.getTabWidth(), 4);
    CHECK(!c.getAutoIndent());           // default off (2026-08 调整)
    CHECK(c.getShowStatusbar());
    CHECK(!c.getMultiTab());            // default 0
    CHECK(!c.getAlwaysOnTop());         // default 0
    CHECK_EQ(c.getLongLineMarker(), 0);
    CHECK_EQ(c.getDialogPad(), 16);
    CHECK(c.getHighlightCurrentLine());
    CHECK(c.getShowWhitespace());
    CHECK(!c.getTrimTrailingWhitespace());  // default 0
    CHECK_EQ(c.getAutoSaveInterval(), 30);
    CHECK(c.getDetectUrls());

    char buf[64];
    c.getScheme(buf, sizeof(buf));
    CHECK(strcmp(buf, "gtk+") == 0);
    c.getLang(buf, sizeof(buf));
    CHECK(strcmp(buf, "en") == 0);
    c.getEditorFont(buf, sizeof(buf));
    CHECK(strcmp(buf, "Consolas") == 0);

    int font = 0, size = 0;
    c.getFont(font, size);
    CHECK(size >= 6 && size <= 48);
}

// ---------------------------------------------------------------------------
// Round-trip persistence
// ---------------------------------------------------------------------------

static void test_roundtrip() {
    {
        Config c(g_scratch);
        c.setTabWidth(8);
        c.setWrap(false);
        c.setMultiTab(true);
        c.setAutoSaveInterval(120);
        c.setLang("zh-CN");
    }
    // New instance reads the persisted values back.
    Config c2(g_scratch);
    CHECK_EQ(c2.getTabWidth(), 8);
    CHECK(!c2.getWrap());
    CHECK(c2.getMultiTab());
    CHECK_EQ(c2.getAutoSaveInterval(), 120);
    char buf[64];
    c2.getLang(buf, sizeof(buf));
    CHECK(strcmp(buf, "zh-CN") == 0);
}

// ---------------------------------------------------------------------------
// Language persistence: any shipped language code (not just en/zh-CN) must
// survive a save -> reload round-trip. Regression test for the bug where a
// hard-coded whitelist in Config::getLang reset every other language to
// English on restart.
// ---------------------------------------------------------------------------

static void test_lang_persists_non_whitelisted_code() {
    {
        Config c(g_scratch);
        c.setLang("ja");          // Japanese, not in the old {en,zh-CN} set
    }
    Config c2(g_scratch);
    char buf[64];
    c2.getLang(buf, sizeof(buf), "en");
    CHECK(strcmp(buf, "ja") == 0);   // must NOT be reset to "en"

    // And an empty stored value still falls back to the provided default.
    {
        Config c(g_scratch);
        c.writeStr("lang", "");
    }
    Config c3(g_scratch);
    c3.getLang(buf, sizeof(buf), "en");
    CHECK(strcmp(buf, "en") == 0);
}

// ---------------------------------------------------------------------------
// Invalid-value repair (values outside [min,max] fall back to defaults)
// ---------------------------------------------------------------------------

static void test_invalid_repair() {
    {
        Config c(g_scratch);
        // Write out-of-range values directly to the INI.
        c.writeInt("tab_width", 999);
        c.writeInt("font_size", 1);    // below min 6
        c.writeInt("wrap", 7);         // not 0/1
        c.saveAll();
    }
    Config c2(g_scratch);
    CHECK_EQ(c2.getTabWidth(), 4);      // repaired to default
    int font = 0, size = 0;
    c2.getFont(font, size);
    CHECK(size >= 6 && size <= 48);
    CHECK(c2.getWrap());                // repaired to default 1
}

// ---------------------------------------------------------------------------
// Value whitespace trimming (hand-edited INI: stray spaces after '=')
// ---------------------------------------------------------------------------

static void test_value_trim() {
    // Hand-edited INI: raw surrounding spaces are still trimmed on read.
    const fs::path dir = g_scratch / "value-trim";
    fs::create_directories(dir);
    writeBytes(dir / "settings.ini",
               "[Settings]\nai_api_key=  abc123  \n");
    Config c2(dir);
    char buf[FL_PATH_MAX];
    c2.getAiKey(buf, sizeof(buf), "");
    CHECK(strcmp(buf, "abc123") == 0);
}

// V-32#1: a CR-only settings.ini must parse normally, not be judged corrupt
// and backed up/reset to defaults.
static void test_cr_only_settings_ini_loads() {
    const fs::path dir = g_scratch / "cr-only";
    fs::create_directories(dir);
    writeBytes(dir / "settings.ini",
               "[Settings]\rlang=ja\rtab_width=7\rai_api_key=KEEP\r");
    Config c(dir);
    const Config::LoadRecovery recovery = c.takeLoadRecovery();
    CHECK(!recovery.failed);
    CHECK(!recovery.backupCreated);
    CHECK_EQ(c.getTabWidth(), 7);
    char buf[FL_PATH_MAX];
    c.getLang(buf, sizeof(buf), "");
    CHECK(std::string(buf) == "ja");
    c.getAiKey(buf, sizeof(buf), "");
    CHECK(std::string(buf) == "KEEP");
}

// V-32#2: duplicate keys use last-wins consistently at startup AND when the
// merged file is written back (previously startup kept the first value while
// save/watcher merge kept the last, silently changing untouched settings).
static void test_duplicate_keys_last_wins() {
    const fs::path dir = g_scratch / "dup-keys";
    fs::create_directories(dir);
    writeBytes(dir / "settings.ini",
               "[Settings]\nlang=zh-CN\nlang=ja\ntab_width=5\ntab_width=9\n");
    Config c(dir);
    char buf[FL_PATH_MAX];
    c.getLang(buf, sizeof(buf), "");
    CHECK(std::string(buf) == "ja");
    CHECK_EQ(c.getTabWidth(), 9);

    // Saving an unrelated dirty key must not flip lang/tab_width to another
    // duplicate's value.
    c.setUiFontSize(18);
    Config c2(dir);
    c2.getLang(buf, sizeof(buf), "");
    CHECK(std::string(buf) == "ja");
    CHECK_EQ(c2.getTabWidth(), 9);
}

// V-32#3: keys containing '=' and values containing newlines, boundary
// whitespace or '%' survive a save/reload round-trip. Legacy values are not
// re-interpreted (Windows paths and %s templates stay intact).
static void test_key_value_escaping_roundtrip() {
    const fs::path dir = g_scratch / "escaping";
    fs::create_directories(dir);
    {
        Config c(dir);
        c.setShortcut("script.my=tool.lua", "F5");
        c.writeStr("custom_newline", "line1\nline2\r\nend");
        c.writeStr("custom_spaces", "  padded  ");
        c.writeStr("custom_percent", "100% %s C:\\new");
        c.saveAll();
    }
    const std::string raw = readBytes(dir / "settings.ini");
    CHECK(raw.find("shortcut.script.my%3Dtool.lua=F5") != std::string::npos);
    CHECK(raw.find("custom_newline=line1%0Aline2%0D%0Aend") != std::string::npos);
    CHECK(raw.find("custom_spaces=%20%20padded%20%20") != std::string::npos);

    Config c2(dir);
    CHECK(c2.getShortcut("script.my=tool.lua") == "F5");
    char buf[FL_PATH_MAX];
    c2.readStr("custom_newline", buf, sizeof(buf), "");
    CHECK(std::string(buf) == "line1\nline2\r\nend");
    c2.readStr("custom_spaces", buf, sizeof(buf), "");
    CHECK(std::string(buf) == "  padded  ");
    c2.readStr("custom_percent", buf, sizeof(buf), "");
    CHECK(std::string(buf) == "100% %s C:\\new");

    // Legacy hand-written values must not be decoded as escapes.
    writeBytes(dir / "settings.ini",
               "[Settings]\nsearch_engine_url=https://e.test/?q=%20%s&x=1\n"
               "last_dir=C:\\new\\tools\n");
    Config c3(dir);
    c3.getSearchEngineUrl(buf, sizeof(buf));
    CHECK(std::string(buf) == "https://e.test/?q=%20%s&x=1");
    c3.getLastDir(buf, sizeof(buf), "");
    CHECK(std::string(buf) == "C:\\new\\tools");

    // Alternating boundary whitespace: repeated load/save must not stack %25.
    {
        Config c(dir);
        c.writeStr("custom_mixed", " \t x");
        c.saveAll();
    }
    {
        Config c(dir);
        c.readStr("custom_mixed", buf, sizeof(buf), "");
        CHECK(std::string(buf) == " \t x");
        c.saveAll();
    }
    CHECK(readBytes(dir / "settings.ini").find("custom_mixed=%20%09%20x") != std::string::npos);
    {
        Config c(dir);
        c.readStr("custom_mixed", buf, sizeof(buf), "");
        CHECK(std::string(buf) == " \t x");
    }
}

static void test_oplog_long_root_override() {
    const std::string longRoot = "C:\\" + std::string(1100, 'a');
    opLogSetRootForTests(longRoot.c_str());
    const char *p = opLogPathForTests();
    CHECK(p != nullptr && *p != '\0');
    CHECK(p != nullptr && strlen(p) < 1024);
    opLogSetRootForTests("");
}

static void test_exe_dir_drive_root() {
    CHECK(pathutil::exeDirFromPath("C:\\pecia.exe") == "C:\\");
    CHECK(pathutil::exeDirFromPath("D:\\sub\\pecia.exe") == "D:\\sub");
    CHECK(pathutil::fromUtf8(pathutil::exeDirFromPath("C:\\pecia.exe")) / "temp" ==
          pathutil::fromUtf8("C:\\temp"));
}

// ---------------------------------------------------------------------------
// Recent-file list
// ---------------------------------------------------------------------------

static void test_recent_files() {
    {
        Config c(g_scratch);
        c.recentClear();
        c.recentAdd("C:\\work\\a.txt");
        c.recentAdd("C:\\work\\b.txt");
        c.recentAdd("C:\\work\\c.txt");
    }
    Config c2(g_scratch);
    char buf[FL_PATH_MAX];
    c2.recentGet(0, buf, sizeof(buf));
    CHECK(strcmp(buf, "C:\\work\\c.txt") == 0);   // most recent first
    c2.recentGet(1, buf, sizeof(buf));
    CHECK(strcmp(buf, "C:\\work\\b.txt") == 0);
    c2.recentGet(2, buf, sizeof(buf));
    CHECK(strcmp(buf, "C:\\work\\a.txt") == 0);
    c2.recentClear();
    c2.recentGet(0, buf, sizeof(buf));
    CHECK(buf[0] == '\0');
}

// Two Config objects model two Pecia windows (single-tab mode starts one
// process per opened file). recentAdd must merge with what is already on
// disk - the old code wrote this process's startup snapshot back and erased
// entries other windows had just added.
static void test_recent_files_multi_process() {
    {
        Config a(g_scratch);
        a.recentClear();
        Config b(g_scratch);                 // both saw an empty list
        a.recentAdd("C:\\work\\a.txt");
        b.recentAdd("C:\\work\\b.txt");
        Config c(g_scratch);
        c.recentAdd("C:\\work\\c.txt");
    }
    Config c(g_scratch);
    char buf[FL_PATH_MAX];
    c.recentGet(0, buf, sizeof(buf));
    CHECK(strcmp(buf, "C:\\work\\c.txt") == 0);
    c.recentGet(1, buf, sizeof(buf));
    CHECK(strcmp(buf, "C:\\work\\b.txt") == 0);
    c.recentGet(2, buf, sizeof(buf));
    CHECK(strcmp(buf, "C:\\work\\a.txt") == 0);
}

// A malformed line must not wipe the whole history (the old parser deleted
// "recent file.ini" on the first unrecognised line).
static void test_recent_files_tolerant_parse() {
    {
        Config c(g_scratch);
        c.recentClear();
        c.recentAdd("C:\\work\\keep.txt");
    }
    const fs::path p = g_scratch / "recent file.ini";
    {
        std::ofstream out(p, std::ios::binary | std::ios::app);
        out << "not a recent-file line\n";
        out << "File2=\n";
    }
    Config c(g_scratch);
    char buf[FL_PATH_MAX];
    CHECK_EQ(c.recentCount(), 1);
    c.recentGet(0, buf, sizeof(buf));
    CHECK(strcmp(buf, "C:\\work\\keep.txt") == 0);
    CHECK(fs::exists(p));                    // not deleted
}

// Non-ASCII config directory: fl_fopen(path::string()) treated the ANSI
// bytes as UTF-8 and failed silently, so the list file was never created.
static void test_recent_files_unicode_dir() {
    const fs::path dir = g_scratch / fs::path(L"\u6D4B\u8BD5\u76EE\u5F55");
    std::error_code ec;
    fs::create_directories(dir, ec);
    {
        Config c(dir);
        c.recentClear();
        c.recentAdd("C:\\work\\a.txt");
        c.recentAdd("C:\\work\\b.txt");
    }
    Config c2(dir);
    char buf[FL_PATH_MAX];
    CHECK_EQ(c2.recentCount(), 2);
    c2.recentGet(0, buf, sizeof(buf));
    CHECK(strcmp(buf, "C:\\work\\b.txt") == 0);
    CHECK(fs::exists(dir / "recent file.ini"));
}

// recentSync() lets a window pick up entries another window wrote while it
// was already running.
static void test_recent_sync() {
    Config stale(g_scratch);                 // startup snapshot
    {
        Config other(g_scratch);
        other.recentClear();
        other.recentAdd("C:\\work\\new.txt");
    }
    char buf[FL_PATH_MAX];
    stale.recentGet(0, buf, sizeof(buf));    // cache is still the old one
    CHECK(strcmp(buf, "C:\\work\\new.txt") != 0);
    stale.recentSync();
    stale.recentGet(0, buf, sizeof(buf));
    CHECK(strcmp(buf, "C:\\work\\new.txt") == 0);
}

// ---------------------------------------------------------------------------
// The factory AI defaults exist once: the seeding block, the getters'
// fallbacks and the setters' empty-value substitute all read Config's own
// constants, so the Options page and the chat pane cannot disagree.
// ---------------------------------------------------------------------------
static void test_ai_defaults_single_source() {
    Config c(g_scratch);
    char buf[512];

    c.getAiModel(buf, sizeof(buf), nullptr);
    CHECK(strcmp(buf, Config::kDefaultAiModel) == 0);
    c.getAiEndpoint(buf, sizeof(buf), nullptr);
    CHECK(strcmp(buf, Config::kDefaultAiEndpoint) == 0);

    // The keys are seeded into the file, so even a caller that passes its own
    // fallback gets the factory value back, not its own guess.
    c.getAiEndpoint(buf, sizeof(buf), "https://elsewhere.test/v1");
    CHECK(strcmp(buf, Config::kDefaultAiEndpoint) == 0);

    // Clearing the field in Options really stores an empty string: only a
    // C++ caller that passes nullptr gets the factory value substituted.
    // The chat pane then says "not configured" instead of silently
    // re-filling a vendor URL the user just deleted.
    c.setAiEndpoint("");
    c.setAiModel("");
    c.getAiEndpoint(buf, sizeof(buf), "https://elsewhere.test/v1");
    CHECK(buf[0] == '\0');
    c.getAiModel(buf, sizeof(buf), "other-model");
    CHECK(buf[0] == '\0');
}

// r042d: the context depth ships a factory default of 25 turns and clamps
// both the setter and the getter to 1..100 - the getter clamp is the second
// fence, so even a hand-edited settings.ini (ai_context_turns=9999) cannot
// push an unbounded message list into the request builder.
static void test_ai_context_turns_clamped() {
    Config c(g_scratch);
    CHECK_EQ(c.getAiContextTurns(), Config::kDefaultAiContextTurns);   // 25

    c.setAiContextTurns(0);      CHECK_EQ(c.getAiContextTurns(), 1);    // low clamp
    c.setAiContextTurns(-7);     CHECK_EQ(c.getAiContextTurns(), 1);
    c.setAiContextTurns(500);    CHECK_EQ(c.getAiContextTurns(), 100);   // high clamp
    c.setAiContextTurns(42);     CHECK_EQ(c.getAiContextTurns(), 42);   // in range sticks
    {
        // round-trip through the file, then poison it by hand: the getter
        // must clamp the raw value back into range
        c.saveAll();
        std::ofstream(g_scratch / "settings.ini", std::ios::trunc)
            << "[Settings]\nai_context_turns=9999\n";
        Config c2(g_scratch);
        CHECK_EQ(c2.getAiContextTurns(), 100);
    }
}

static void test_write_whitelist() {
    Config c(g_scratch);
    c.setWriteWhitelist({"ai_endpoint", "ai_model", "ai_api_key"});
    // Simulate another process having set the language to zh-CN on disk.
    c.setLang("en");                     // dirty: language (not whitelisted)
    c.saveAll();
    {
        // Rewrite the file by hand with a Chinese language, as the main
        // process would after a language switch.
        std::ofstream(g_scratch / "settings.ini", std::ios::trunc)
            << "[Settings]\n"
            << "lang=zh-CN\n"
            << "ai_model=glm-4-flash\n"
            << "ai_api_key=oldkey\n";
    }
    // AI process changes only its key; saveAll must keep zh-CN + oldkey.
    c.setAiKey("newkey");
    c.saveAll();
    {
        Config c2(g_scratch);
        char buf[FL_PATH_MAX];
        c2.getLang(buf, sizeof(buf), "");
        CHECK(strcmp(buf, "zh-CN") == 0);       // language untouched
        c2.getAiKey(buf, sizeof(buf), "");
        CHECK(strcmp(buf, "newkey") == 0);      // ai key written
    }
}

// ---------------------------------------------------------------------------
// Dirty-merge: a plain process must not overwrite disk values it did not
// change, even if its in-memory snapshot is stale
// ---------------------------------------------------------------------------

static void test_merge_preserves_disk() {
    {
        Config c(g_scratch);
        c.setTabWidth(4);
    }
    {
        // Simulate another process switching the language on disk.
        std::ofstream(g_scratch / "settings.ini", std::ios::trunc)
            << "[Settings]\n"
            << "tab_width=8\n"
            << "lang=zh-CN\n";
    }
    Config c(g_scratch);                 // loads zh-CN + tab_width=8
    // A stale snapshot (constructed before the switch) writes a value.
    Config c_stale(g_scratch);
    c_stale.setUiFontSize(20);           // dirty: ui_font_size only
    c_stale.saveAll();
    {
        Config c2(g_scratch);
        char buf[FL_PATH_MAX];
        c2.getLang(buf, sizeof(buf), "");
        CHECK(strcmp(buf, "zh-CN") == 0);       // kept from disk
        CHECK_EQ(c2.getTabWidth(), 8);          // kept from disk
        CHECK_EQ(c2.getUiFontSize(), 20);       // our write applied
    }
}

// ---------------------------------------------------------------------------
// Existing-but-unreadable settings.ini recovery
// ---------------------------------------------------------------------------

static void test_read_failure_backs_up_and_uses_defaults() {
    const fs::path dir = g_scratch / "recoverable";
    fs::create_directories(dir);
    const fs::path ini = dir / "settings.ini";
    const std::string original =
        "[Settings]\nlang=zh-CN\nai_api_key=secret\ncustom_key=keep\n";
    writeBytes(ini, original);

    Config::LoadRecovery recovery;
    {
        SharedLock lock(ini, FILE_SHARE_DELETE);
        CHECK(lock.valid());
        Config c(dir);
        recovery = c.takeLoadRecovery();
        CHECK(recovery.failed);
        CHECK(recovery.backupCreated);
        CHECK(fs::exists(recovery.backupPath));
    }
    CHECK(readBytes(recovery.backupPath) == original);
    Config fresh(dir);
    char buf[FL_PATH_MAX];
    fresh.getAiKey(buf, sizeof(buf), "");
    CHECK(buf[0] == '\0');
    CHECK(fs::exists(ini));
}

static void test_read_failure_without_backup_blocks_writes() {
    const fs::path dir = g_scratch / "locked";
    fs::create_directories(dir);
    const fs::path ini = dir / "settings.ini";
    const std::string original = "[Settings]\nlang=zh-CN\nai_api_key=secret\n";
    writeBytes(ini, original);

    {
        SharedLock lock(ini, 0);
        CHECK(lock.valid());
        {
            Config c(dir);
            const Config::LoadRecovery recovery = c.takeLoadRecovery();
            CHECK(recovery.failed);
            CHECK(!recovery.backupCreated);
            CHECK(c.writeBlocked());
            c.setTabWidth(8);
            CHECK_EQ(c.getTabWidth(), 8);
            c.saveAll();
        }
    }
    CHECK(readBytes(ini) == original);
}

// P2#7: short-lived read-only dialogs (FontDialog/ParamDialog/ShortcutCore)
// construct Config just to read one value. A transient lock on settings.ini
// must NOT make them back up / rename the real file or write defaults.
// P2#6: a UTF-8 BOM settings.ini is a normal hand-edited file; its keys must
// load, not be silently overwritten with defaults. A UTF-16 (BOM) file is
// genuinely unreadable and must take the backup-and-recover path promised in
// HISTORY ("内容损坏也会先备份").
static void test_bom_settings_ini_is_handled() {
    // UTF-8 BOM + a real key.
    {
        const fs::path dir = g_scratch / "bom-utf8";
        fs::create_directories(dir);
        const fs::path ini = dir / "settings.ini";
        const std::string bytes =
            "\xEF\xBB\xBF[Settings]\nlang=zh-CN\ntab_width=7\n";
        writeBytes(ini, bytes);
        Config c(dir);
        CHECK_EQ(c.getTabWidth(), 7);
        char buf[FL_PATH_MAX];
        c.getLang(buf, sizeof(buf), "");
        CHECK(strcmp(buf, "zh-CN") == 0);
    }
    // UTF-16 LE BOM: cannot be parsed as INI -> recovery backup, no clobber.
    {
        const fs::path dir = g_scratch / "bom-utf16";
        fs::create_directories(dir);
        const fs::path ini = dir / "settings.ini";
        const std::string bytes = "\xFF\xFE[\x00S\x00e\x00t\x00t\x00i\x00n\x00g\x00s\x00]\x00";
        writeBytes(ini, bytes);
        Config::LoadRecovery recovery;
        {
            Config c(dir);
            recovery = c.takeLoadRecovery();
        }
        CHECK(recovery.failed);
        CHECK(recovery.backupCreated);
        CHECK(fs::exists(recovery.backupPath));
        CHECK(readBytes(recovery.backupPath) == bytes);
    }
}

static void test_readonly_probe_never_repairs() {
    const fs::path dir = g_scratch / "readonly-probe";
    fs::create_directories(dir);
    const fs::path ini = dir / "settings.ini";
    const std::string original = "[Settings]\nlang=zh-CN\ntab_width=6\n";
    writeBytes(ini, original);

    Config::setDefaultDirForTests(dir);
    {
        SharedLock lock(ini, FILE_SHARE_DELETE);
        CHECK(lock.valid());
        Config probe(Config::ReadOnlyProbe{});
        const Config::LoadRecovery recovery = probe.takeLoadRecovery();
        // A probe reports no recovery and never blocks on the lock.
        CHECK(!recovery.failed);
        CHECK(!recovery.backupCreated);
        CHECK_EQ(probe.getTabWidth(), 4);   // default in memory (real value unreadable)
        probe.setTabWidth(9);
        probe.saveAll();
    }
    Config::setDefaultDirForTests({});

    // The real file is untouched: same bytes, no .failed.* backup created.
    CHECK(readBytes(ini) == original);
    for (const auto &entry : fs::directory_iterator(dir)) {
        CHECK(entry.path().filename().string().find(".failed.") == std::string::npos);
    }
}

static void test_read_failure_recovers_without_clobbering_disk() {
    const fs::path dir = g_scratch / "recover-after-unlock";
    fs::create_directories(dir);
    const fs::path ini = dir / "settings.ini";
    const std::string original =
        "[Settings]\nlang=zh-CN\nai_api_key=secret\ntab_width=4\n";
    writeBytes(ini, original);

    std::unique_ptr<Config> config;
    {
        SharedLock lock(ini, 0);
        CHECK(lock.valid());
        config.reset(new Config(dir));
        CHECK(config->writeBlocked());
        config->setTabWidth(8);
    }
    CHECK(readBytes(ini) == original);

    config->reloadFromDisk();
    CHECK(!config->writeBlocked());
    char lang[FL_PATH_MAX];
    char key[FL_PATH_MAX];
    config->getLang(lang, sizeof(lang), "");
    config->getAiKey(key, sizeof(key), "");
    CHECK(strcmp(lang, "zh-CN") == 0);
    CHECK(strcmp(key, "secret") == 0);
    CHECK_EQ(config->getTabWidth(), 8);

    config->setUiFontSize(20);
    config->saveAll();
    Config fresh(dir);
    CHECK_EQ(fresh.getTabWidth(), 8);
    CHECK_EQ(fresh.getUiFontSize(), 20);
    fresh.getLang(lang, sizeof(lang), "");
    fresh.getAiKey(key, sizeof(key), "");
    CHECK(strcmp(lang, "zh-CN") == 0);
    CHECK(strcmp(key, "secret") == 0);
}

static void test_save_refuses_unreadable_disk_merge() {
    const fs::path dir = g_scratch / "merge-locked";
    fs::create_directories(dir);
    const fs::path ini = dir / "settings.ini";
    Config c(dir);
    const std::string before = readBytes(ini);
    {
        SharedLock lock(ini, FILE_SHARE_WRITE | FILE_SHARE_DELETE);
        CHECK(lock.valid());
        c.setTabWidth(8);
        c.saveAll();
        CHECK_EQ(c.getTabWidth(), 8);
    }
    CHECK(readBytes(ini) == before);
}

static void test_section_header_variants_preserve_settings() {
    const char *headers[] = {
        "[Settings] ",
        "\t[Settings]\t",
        "  [settings]   ",
        "[ Settings ]\r"
    };
    for (size_t i = 0; i < sizeof(headers) / sizeof(headers[0]); ++i) {
        const fs::path dir = g_scratch / ("section-" + std::to_string(i));
        fs::create_directories(dir);
        const fs::path ini = dir / "settings.ini";
        const std::string original = std::string(headers[i]) +
            "\nlang=zh-CN\nai_api_key=KEEP_ME\ncustom_unknown=42\n";
        writeBytes(ini, original);

        Config::LoadRecovery recovery;
        {
            Config c(dir);
            recovery = c.takeLoadRecovery();
            CHECK(!recovery.failed);
            CHECK(!recovery.backupCreated);
            char buf[FL_PATH_MAX];
            c.getLang(buf, sizeof(buf), "");
            CHECK(std::string(buf) == "zh-CN");
            c.getAiKey(buf, sizeof(buf), "");
            CHECK(std::string(buf) == "KEEP_ME");
            CHECK(c.hasKey("custom_unknown"));
            c.writeStr("probe_saved", "yes");
            CHECK(c.lastSaveError().empty());
        }
        const std::string saved = readBytes(ini);
        CHECK(saved.find("ai_api_key=KEEP_ME") != std::string::npos);
        CHECK(saved.find("custom_unknown=42") != std::string::npos);
        CHECK(saved.find("probe_saved=yes") != std::string::npos);
    }
}

static void test_wrong_section_and_nonempty_unknown_are_backed_up() {
    const std::string cases[] = {
        "[Setting]\nlang=zh-CN\nai_api_key=KEEP_ME\ncustom_unknown=42\n",
        "[Other]\ncustom_unknown=42\n",
        "this is not an INI key\nlang=zh-CN\n"
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const fs::path dir = g_scratch / ("bad-section-" + std::to_string(i));
        fs::create_directories(dir);
        const fs::path ini = dir / "settings.ini";
        writeBytes(ini, cases[i]);

        Config::LoadRecovery recovery;
        {
            Config c(dir);
            recovery = c.takeLoadRecovery();
            CHECK(recovery.failed);
            CHECK(recovery.backupCreated);
            CHECK(!c.hasKey("custom_unknown"));
        }
        CHECK(recovery.backupCreated);
        CHECK(readBytes(recovery.backupPath) == cases[i]);
        // Recovery initialized defaults in a new file; the original survives
        // byte-for-byte in the backup.
        CHECK(fs::exists(ini));
        CHECK(readBytes(ini) != cases[i]);
    }
}

static void test_unknown_content_beside_settings_is_ignored() {
    // A valid [Settings] section means the file belongs to Pecia. Extra
    // sections or one malformed line must not reset every setting.
    const std::string cases[] = {
        "[Settings]\nlang=zh-CN\nai_api_key=KEEP_ME\n[Other]\ncustom_unknown=42\n",
        "[Settings]\nnot-a-key-value\nai_api_key=KEEP_ME\n",
        "[Other]\nx=1\n[Settings]\nai_api_key=KEEP_ME\n"
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const fs::path dir = g_scratch / ("ignored-section-" + std::to_string(i));
        fs::create_directories(dir);
        const fs::path ini = dir / "settings.ini";
        writeBytes(ini, cases[i]);

        Config c(dir);
        const Config::LoadRecovery recovery = c.takeLoadRecovery();
        CHECK(!recovery.failed);
        CHECK(!recovery.backupCreated);
        char buf[FL_PATH_MAX];
        c.getAiKey(buf, sizeof(buf), "");
        CHECK(std::string(buf) == "KEEP_ME");
    }
}

static void test_empty_and_comment_only_ini_can_initialize() {
    const std::string cases[] = {
        "",
        "   \r\n\t\r\n",
        "# only a comment\n; another comment\n"
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const fs::path dir = g_scratch / ("empty-ini-" + std::to_string(i));
        fs::create_directories(dir);
        const fs::path ini = dir / "settings.ini";
        writeBytes(ini, cases[i]);
        Config c(dir);
        const Config::LoadRecovery recovery = c.takeLoadRecovery();
        CHECK(!recovery.failed);
        CHECK(!recovery.backupCreated);
        CHECK(fs::file_size(ini) > 0);
        CHECK(c.hasKey("ai_api_key"));
    }
}

static void test_readonly_probe_bad_section_never_changes_file() {
    const fs::path dir = g_scratch / "readonly-bad-section";
    fs::create_directories(dir);
    const fs::path ini = dir / "settings.ini";
    const std::string original = "[Wrong]\ncustom_unknown=keep\n";
    writeBytes(ini, original);

    Config::setDefaultDirForTests(dir);
    {
        Config probe(Config::ReadOnlyProbe{});
        probe.saveAll();   // may report write-blocked, but must not touch disk
    }
    Config::setDefaultDirForTests({});
    CHECK(readBytes(ini) == original);
}

static bool iniHasKey(const std::string &bytes, const std::string &key) {
    size_t pos = 0;
    while (pos <= bytes.size()) {
        const size_t end = bytes.find('\n', pos);
        const size_t lineEnd = end == std::string::npos ? bytes.size() : end;
        size_t begin = pos;
        while (begin < lineEnd && (bytes[begin] == ' ' || bytes[begin] == '\t'))
            ++begin;
        if (bytes.compare(begin, key.size(), key) == 0 &&
            begin + key.size() < lineEnd && bytes[begin + key.size()] == '=')
            return true;
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    return false;
}

static void test_deprecated_keys_are_really_removed() {
    const fs::path dir = g_scratch / "deprecated-keys";
    fs::create_directories(dir);
    const fs::path ini = dir / "settings.ini";
    writeBytes(ini,
        "[Settings]\n"
        "lang=zh-CN\n"
        "custom_unknown=keep\n"
        "font_id=4\n"
        "font_size=16\n"
        "ui_menu_indent_px=9\n"
        "lua_win_w=800\n"
        "lua_win_h=600\n"
        "aichat_win_w=400\n"
        "shortcut.win.button.help=F1\n");
    {
        Config c(dir);
        CHECK(!c.hasKey("font_id"));
        CHECK(!c.hasKey("lua_win_w"));
        CHECK(c.hasKey("custom_unknown"));
        c.setUiFontSize(18);
    }
    const std::string saved = readBytes(ini);
    CHECK(!iniHasKey(saved, "font_id"));
    CHECK(!iniHasKey(saved, "font_size"));
    CHECK(!iniHasKey(saved, "ui_menu_indent_px"));
    CHECK(!iniHasKey(saved, "lua_win_w"));
    CHECK(!iniHasKey(saved, "lua_win_h"));
    CHECK(!iniHasKey(saved, "aichat_win_w"));
    CHECK(!iniHasKey(saved, "shortcut.win.button.help"));
    CHECK(iniHasKey(saved, "custom_unknown"));
    Config c2(dir);
    CHECK(!c2.hasKey("font_id"));
    CHECK(!c2.hasKey("lua_win_h"));
}

static void test_tab_width_16_survives_restart() {
    const fs::path dir = g_scratch / "tab16";
    fs::create_directories(dir);
    {
        Config c(dir);
        c.setTabWidth(16);
        CHECK_EQ(c.getTabWidth(), 16);
    }
    Config c2(dir);
    CHECK_EQ(c2.getTabWidth(), 16);
    c2.setTabWidth(99);
    CHECK_EQ(c2.getTabWidth(), 16);
    c2.setTabWidth(-3);
    CHECK_EQ(c2.getTabWidth(), 1);

    writeBytes(dir / "settings.ini", "[Settings]\ntab_width=17\n");
    Config c3(dir);
    CHECK_EQ(c3.getTabWidth(), Config::kDefaultTabWidth);
}

static void test_save_does_not_resurrect_nondirty_removed_key() {
    const fs::path dir = g_scratch / "no-resurrect";
    fs::create_directories(dir);
    const fs::path ini = dir / "settings.ini";
    Config stale(dir);
    stale.writeStr("custom_removed", "old");
    stale.writeStr("custom_keep", "keep");

    // Simulate another process removing custom_removed while this instance
    // keeps its startup snapshot. Saving an unrelated dirty key must merge
    // from disk and must not reinsert the non-dirty stale value.
    std::string disk = readBytes(ini);
    std::string filtered;
    size_t pos = 0;
    while (pos <= disk.size()) {
        size_t end = disk.find('\n', pos);
        if (end == std::string::npos) end = disk.size();
        const std::string line = disk.substr(pos, end - pos);
        if (line.compare(0, std::strlen("custom_removed="),
                         "custom_removed=") != 0) {
            filtered += line;
            if (end < disk.size()) filtered += '\n';
        }
        if (end == disk.size()) break;
        pos = end + 1;
    }
    writeBytes(ini, filtered);
    stale.setUiFontSize(19);

    const std::string saved = readBytes(ini);
    CHECK(!iniHasKey(saved, "custom_removed"));
    CHECK(iniHasKey(saved, "custom_keep"));
    CHECK(iniHasKey(saved, "ui_font_size"));
}

static void test_failed_save_keeps_dirty_and_retries() {
    const fs::path dir = g_scratch / "failed-save-retry";
    fs::create_directories(dir);
    const fs::path ini = dir / "settings.ini";
    std::unique_ptr<Config> c;
    {
        Config seed(dir);
        seed.setTabWidth(4);
        c.reset(new Config(dir));
    }
    const std::string before = readBytes(ini);
    {
        // Without FILE_SHARE_DELETE, rename/replace fails. No truncate
        // fallback may damage the original or clear dirty keys.
        SharedLock lock(ini, FILE_SHARE_READ | FILE_SHARE_WRITE);
        CHECK(lock.valid());
        c->setTabWidth(9);
        CHECK(!c->lastSaveError().empty());
        c->saveAll();
        CHECK(!c->lastSaveError().empty());
    }
    CHECK(readBytes(ini) == before);
    c->saveAll();
    CHECK(c->lastSaveError().empty());
    Config fresh(dir);
    CHECK_EQ(fresh.getTabWidth(), 9);
}

static int run_settings_child(const char *indexText) {
    wchar_t dirBuf[32768];
    const DWORD n = GetEnvironmentVariableW(L"PECIA_CFG_TEST_DIR", dirBuf,
                                            sizeof(dirBuf) / sizeof(dirBuf[0]));
    if (n == 0 || n >= sizeof(dirBuf) / sizeof(dirBuf[0])) return 2;
    const fs::path dir(dirBuf);
    Config c(dir);
    const std::string key = std::string("probe_mp_") + indexText;
    const std::string value = std::string("value_") + indexText;
    c.writeStr(key.c_str(), value.c_str());
    if (!c.lastSaveError().empty()) {
        std::fprintf(stderr, "settings child %s: %s\n", indexText,
                     c.lastSaveError().c_str());
        return 3;
    }
    return 0;
}

static void test_settings_real_multiprocess_merge() {
    const fs::path dir = g_scratch / "real-multiprocess";
    fs::create_directories(dir);
    SetEnvironmentVariableW(L"PECIA_CFG_TEST_DIR", dir.wstring().c_str());

    wchar_t exePath[32768];
    const DWORD exeLen = GetModuleFileNameW(nullptr, exePath,
                                            sizeof(exePath) / sizeof(exePath[0]));
    CHECK(exeLen > 0 && exeLen < sizeof(exePath) / sizeof(exePath[0]));
    if (exeLen == 0 || exeLen >= sizeof(exePath) / sizeof(exePath[0])) {
        SetEnvironmentVariableW(L"PECIA_CFG_TEST_DIR", nullptr);
        return;
    }

    constexpr int kChildren = 6;
    PROCESS_INFORMATION processes[kChildren] = {};
    STARTUPINFOW startup[kChildren] = {};
    bool launched[kChildren] = {};
    for (int i = 0; i < kChildren; ++i) {
        startup[i].cb = sizeof(startup[i]);
        std::wstring command = L"\"" + std::wstring(exePath) +
                               L"\" --settings-child " + std::to_wstring(i);
        std::vector<wchar_t> mutableCommand(command.begin(), command.end());
        mutableCommand.push_back(L'\0');
        launched[i] = CreateProcessW(nullptr, mutableCommand.data(), nullptr,
                                      nullptr, FALSE, 0, nullptr, nullptr,
                                      &startup[i], &processes[i]) != 0;
        CHECK(launched[i]);
    }
    for (int i = 0; i < kChildren; ++i) {
        if (!launched[i]) continue;
        const DWORD wait = WaitForSingleObject(processes[i].hProcess, 20000);
        CHECK(wait == WAIT_OBJECT_0);
        if (wait != WAIT_OBJECT_0) TerminateProcess(processes[i].hProcess, 99);
        DWORD exitCode = 99;
        GetExitCodeProcess(processes[i].hProcess, &exitCode);
        CHECK_EQ(static_cast<int>(exitCode), 0);
        CloseHandle(processes[i].hThread);
        CloseHandle(processes[i].hProcess);
    }
    SetEnvironmentVariableW(L"PECIA_CFG_TEST_DIR", nullptr);

    const std::string finalIni = readBytes(dir / "settings.ini");
    Config checker(dir);
    for (int i = 0; i < kChildren; ++i) {
        const std::string key = "probe_mp_" + std::to_string(i);
        if (!checker.hasKey(key.c_str())) {
            std::fprintf(stderr, "missing %s\nFINAL INI:\n%s\n",
                         key.c_str(), finalIni.c_str());
        }
        CHECK(checker.hasKey(key.c_str()));
    }
}

static int run_oplog_child() {
    wchar_t dirBuf[32768];
    const DWORD n = GetEnvironmentVariableW(L"PECIA_OPLOG_TEST_DIR", dirBuf,
                                            sizeof(dirBuf) / sizeof(dirBuf[0]));
    if (n == 0 || n >= sizeof(dirBuf) / sizeof(dirBuf[0])) return 2;
    const std::wstring wide(dirBuf, n);
    const int len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(),
                                        static_cast<int>(wide.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (len <= 0) return 3;
    std::string root(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()),
                        &root[0], len, nullptr, nullptr);
    opLogSetRootForTests(root.c_str());
    opLog("oplog-child-pid=%lu", GetCurrentProcessId());

    // Report the exact path selected by this process. The parent can thus
    // prove PID-qualified naming even when the children start in different
    // seconds (where the old timestamp-only implementation also made 2 logs).
    wchar_t resultBuf[32768];
    const DWORD rn = GetEnvironmentVariableW(L"PECIA_OPLOG_RESULT", resultBuf,
                                              sizeof(resultBuf) / sizeof(resultBuf[0]));
    if (rn == 0 || rn >= sizeof(resultBuf) / sizeof(resultBuf[0])) return 4;
    const char *logPath = opLogPathForTests();
    if (!logPath || !*logPath) return 5;
    const std::wstring result(resultBuf, rn);
    FILE *out = nullptr;
    if (_wfopen_s(&out, result.c_str(), L"wb") != 0 || !out) return 6;
    const bool ok = fwrite(logPath, 1, strlen(logPath), out) == strlen(logPath);
    if (fclose(out) != 0) return 7;
    return ok ? 0 : 8;
}

static void test_oplog_process_identity_and_concurrency() {
    const fs::path dir = g_scratch / "oplog-multiprocess";
    fs::create_directories(dir);
    SetEnvironmentVariableW(L"PECIA_OPLOG_TEST_DIR", dir.wstring().c_str());

    wchar_t exePath[32768];
    const DWORD exeLen = GetModuleFileNameW(nullptr, exePath,
                                            sizeof(exePath) / sizeof(exePath[0]));
    CHECK(exeLen > 0 && exeLen < sizeof(exePath) / sizeof(exePath[0]));
    constexpr int kChildren = 2;
    DWORD childPids[kChildren] = {};
    if (exeLen > 0 && exeLen < sizeof(exePath) / sizeof(exePath[0])) {
        PROCESS_INFORMATION processes[kChildren] = {};
        STARTUPINFOW startup[kChildren] = {};
        for (int i = 0; i < kChildren; ++i) {
            startup[i].cb = sizeof(startup[i]);
            const fs::path resultPath = dir / ("path-" + std::to_string(i) + ".txt");
            SetEnvironmentVariableW(L"PECIA_OPLOG_RESULT",
                                    resultPath.wstring().c_str());
            std::wstring command = L"\"" + std::wstring(exePath) +
                                   L"\" --oplog-child";
            std::vector<wchar_t> mutableCommand(command.begin(), command.end());
            mutableCommand.push_back(L'\0');
            const BOOL launched = CreateProcessW(
                nullptr, mutableCommand.data(), nullptr, nullptr, FALSE, 0,
                nullptr, nullptr, &startup[i], &processes[i]);
            CHECK(launched != 0);
            if (!launched) continue;
            childPids[i] = processes[i].dwProcessId;
            const DWORD wait = WaitForSingleObject(processes[i].hProcess, 20000);
            CHECK(wait == WAIT_OBJECT_0);
            if (wait != WAIT_OBJECT_0) TerminateProcess(processes[i].hProcess, 99);
            DWORD exitCode = 99;
            GetExitCodeProcess(processes[i].hProcess, &exitCode);
            CHECK_EQ(static_cast<int>(exitCode), 0);
            CloseHandle(processes[i].hThread);
            CloseHandle(processes[i].hProcess);
        }
    }
    SetEnvironmentVariableW(L"PECIA_OPLOG_TEST_DIR", nullptr);
    SetEnvironmentVariableW(L"PECIA_OPLOG_RESULT", nullptr);

    for (int i = 0; i < kChildren; ++i) {
        if (!childPids[i]) { CHECK(false); continue; }
        const fs::path resultPath = dir / ("path-" + std::to_string(i) + ".txt");
        const std::string reported = readBytes(resultPath);
        const std::string suffix = "-" + std::to_string(childPids[i]) + ".log";
        CHECK(reported.size() > suffix.size());
        if (reported.size() > suffix.size()) {
            CHECK(reported.compare(reported.size() - suffix.size(),
                                   suffix.size(), suffix) == 0);
        }
        const fs::path logPath = pathutil::fromUtf8(reported);
        const std::string text = readBytes(logPath);
        CHECK(text.find("oplog-child-pid=" + std::to_string(childPids[i])) !=
              std::string::npos);
    }
}

static void test_default_dir_override() {
    const fs::path dir = g_scratch / "default-override";
    fs::create_directories(dir);
    writeBytes(dir / "settings.ini", "[Settings]\ntab_width=7\n");
    Config::setDefaultDirForTests(dir);
    {
        Config c;
        CHECK_EQ(c.getTabWidth(), 7);
        c.setTabWidth(9);
        c.recentAdd("C:\\work\\default-override.txt");
    }
    CHECK(fs::exists(dir / "settings.ini"));
    CHECK(fs::exists(dir / "recent file.ini"));
    Config reloaded(dir);
    CHECK_EQ(reloaded.getTabWidth(), 9);
    char buf[FL_PATH_MAX];
    reloaded.recentGet(0, buf, sizeof(buf));
    CHECK(std::string(buf) == "C:\\work\\default-override.txt");
    Config::setDefaultDirForTests({});
}

// ---------------------------------------------------------------------------
// V-28: atomic save must preserve the target's attributes and keep a symlink
// at settings.ini intact. Where the host denies symbolic-link creation, the
// attribute/ReplaceFileW part is still verified and the link case is skipped.
// ---------------------------------------------------------------------------

static void test_save_preserves_attributes_and_symlink_target() {
    const fs::path dir = g_scratch / "save-preserves-attrs";
    fs::create_directories(dir);
    const fs::path ini = dir / "settings.ini";
    const std::string initial = "[Settings]\nlang=zh-CN\ntab_width=5\n";
    writeBytes(ini, initial);
    const DWORD kPreserve = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
    CHECK(::SetFileAttributesW(ini.wstring().c_str(), kPreserve) != 0);

    {
        Config c(dir);
        c.setTabWidth(11);
        c.saveAll();
        CHECK(c.lastSaveError().empty());
    }
    CHECK(readBytes(ini).find("tab_width=11\n") != std::string::npos);
    const DWORD after = ::GetFileAttributesW(ini.wstring().c_str());
    CHECK(after != INVALID_FILE_ATTRIBUTES);
    CHECK((after & kPreserve) == kPreserve);
    for (const auto &entry : fs::directory_iterator(dir)) {
        CHECK(entry.path().filename().string().find(".tmp.") == std::string::npos);
    }

    const fs::path linkDir = g_scratch / "save-symlink-target";
    fs::create_directories(linkDir);
    const fs::path realIni = linkDir / "real.ini";
    const fs::path linkIni = linkDir / "settings.ini";
    writeBytes(realIni, initial);
    if (::CreateSymbolicLinkW(linkIni.wstring().c_str(),
                              realIni.wstring().c_str(), 0) != 0) {
        {
            Config c(linkDir);
            c.setTabWidth(12);
            c.saveAll();
            CHECK(c.lastSaveError().empty());
        }
        const DWORD linkAttrs = ::GetFileAttributesW(linkIni.wstring().c_str());
        CHECK(linkAttrs != INVALID_FILE_ATTRIBUTES);
        CHECK((linkAttrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
        CHECK(readBytes(realIni).find("tab_width=12\n") != std::string::npos);
        for (const auto &entry : fs::directory_iterator(linkDir)) {
            CHECK(entry.path().filename().string().find(".tmp.") == std::string::npos);
        }
    } else {
        const DWORD err = ::GetLastError();
        std::fprintf(stderr, "test_config: symlink creation unavailable (error %lu); "
                            "attribute preservation verified instead\n", err);
    }
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

static void run_all() {
    makeScratch();
    test_defaults();
    test_roundtrip();
    test_lang_persists_non_whitelisted_code();
    test_invalid_repair();
    test_recent_files();
    test_recent_files_multi_process();
    test_recent_files_tolerant_parse();
    test_recent_files_unicode_dir();
    test_recent_sync();
    test_value_trim();
    test_cr_only_settings_ini_loads();
    test_duplicate_keys_last_wins();
    test_key_value_escaping_roundtrip();
    test_ai_defaults_single_source();
    test_ai_context_turns_clamped();
    test_write_whitelist();
    test_merge_preserves_disk();
    test_read_failure_backs_up_and_uses_defaults();
    test_bom_settings_ini_is_handled();
    test_readonly_probe_never_repairs();
    test_read_failure_without_backup_blocks_writes();
    test_read_failure_recovers_without_clobbering_disk();
    test_save_refuses_unreadable_disk_merge();
    test_section_header_variants_preserve_settings();
    test_wrong_section_and_nonempty_unknown_are_backed_up();
    test_unknown_content_beside_settings_is_ignored();
    test_empty_and_comment_only_ini_can_initialize();
    test_readonly_probe_bad_section_never_changes_file();
    test_deprecated_keys_are_really_removed();
    test_tab_width_16_survives_restart();
    test_save_does_not_resurrect_nondirty_removed_key();
    test_failed_save_keeps_dirty_and_retries();
    test_settings_real_multiprocess_merge();
    test_oplog_process_identity_and_concurrency();
    test_default_dir_override();
    test_save_preserves_attributes_and_symlink_target();
    test_exe_dir_drive_root();
    test_oplog_long_root_override();
}

int main(int argc, char **argv) {
    if (argc == 3 && std::string(argv[1]) == "--settings-child")
        return run_settings_child(argv[2]);
    if (argc == 2 && std::string(argv[1]) == "--oplog-child")
        return run_oplog_child();
    run_all();
    std::error_code ec;
    fs::remove_all(g_scratch, ec);
    if (ec) std::fprintf(stderr, "test_config scratch cleanup failed: %s\n", ec.message().c_str());
    int fails = test::failCount();
    if (ec) ++fails;
    std::fprintf(stderr, "%d checks, %d failures\n",
                 test::checkCount(), fails);
    return fails ? 1 : 0;
}
