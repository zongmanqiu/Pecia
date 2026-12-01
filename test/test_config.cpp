// test_config.cpp - lock-in tests for Config: defaults, round-trip
// persistence, invalid-value repair, and recent-file list. Tests run in a
// scratch directory (Config::Config(path) test hook) so the real
// settings.ini next to Pecia.exe is never touched.
#include "test_assert.h"
#include "core/Config.h"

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
    {
        // Write a value with leading/trailing spaces directly to the INI
        // (simulates a hand-edited file: "key= value " style).
        Config c(g_scratch);
        c.setAiKey("  abc123  ");   // setter stores verbatim
        c.saveAll();
    }
    // loadAll must trim the value on read.
    Config c2(g_scratch);
    char buf[FL_PATH_MAX];
    c2.getAiKey(buf, sizeof(buf), "");
    CHECK(strcmp(buf, "abc123") == 0);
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
    test_default_dir_override();
}

int main() {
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
