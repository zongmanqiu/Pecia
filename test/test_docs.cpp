// test_docs.cpp - document consistency checks.
// Verifies factual claims in the shipped docs against the actual tree:
//   * key files/directories exist (core/script/ui/plugin/doc, third-party)
//   * every test_*.cpp named in 目录结构说明.md exists
//   * every API documented in doc/lua_api.txt is registered in LuaEngine
//   * every shipped language has the same key set (16 files)
//   * every shipped theme carries its localized name for all 16 languages
//   * third-party libs named in README.md exist under .thirdparty/
//   * every file listed in doc/DOCS_MANIFEST.md exists
//   * the "main/" top-level tree in 目录结构说明.md and in all 16 READMEs
//     (root + 15 translations under docs/README/) matches main/'s real top level
// Runs from build/ (ctest), so main/ = exeDir/../main.
#include "test_assert.h"

#include "core/I18n.h"   // I18N_MAX_ENTRIES (lang table capacity gate)

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace fs = std::filesystem;

static std::wstring g_mainDirW;   // absolute path of main/ (wide)

static std::wstring exeDirW() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    size_t s = p.find_last_of(L'\\');
    if (s != std::wstring::npos) p.resize(s);
    return p;
}

static std::string readFile(const fs::path &p) {
    std::ifstream f(p, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static bool exists(const std::string &rel) {
    // fs::u8path interprets the string as UTF-8, so Chinese filenames
    // resolve correctly regardless of the active code page.
    return fs::exists(fs::path(g_mainDirW) / fs::u8path(rel));
}

// ---------------------------------------------------------------------------
// 1. Key files / directories exist
// ---------------------------------------------------------------------------
static void test_key_files_exist() {
    CHECK(exists("src/script/scripts/lua_api.txt"));
    CHECK(exists("docs/DOCS_MANIFEST.md"));
    CHECK(exists("src/core/CrashReport.h"));
    CHECK(exists("src/core/ShortcutCore.h"));
    CHECK(exists("src/core/Config.h"));
    CHECK(exists("src/script/ScriptManager.h"));
    CHECK(exists("src/script/LuaParamParser.h"));
    CHECK(exists("src/ui/ParamDialog.h"));
    CHECK(exists("src/ui/ShortcutDialog.h"));
    CHECK(exists("src/ui/MatchHighlight.h"));
    CHECK(exists("src/AIChat/AIChatPane.cpp"));
    CHECK(exists("src/script/scripts/01.No/folder.ini"));
    CHECK(exists("src/script/scripts/04.Row/01.Insert/01.prefix.lua"));
}

// ---------------------------------------------------------------------------
// 2. Every test_*.cpp mentioned in 目录结构说明.md exists in test/
// ---------------------------------------------------------------------------
static void test_doc_test_list_matches() {
    // Wide literal: the doc filename is Chinese; a narrow literal would
    // be UTF-8 bytes misread as the ACP by std::filesystem.
    std::string doc = readFile(fs::path(g_mainDirW) / L"docs/\u76ee\u5f55\u7ed3\u6784\u8bf4\u660e.md");
    CHECK(!doc.empty());
    size_t pos = 0, missing = 0, found = 0;
    while ((pos = doc.find("test_", pos)) != std::string::npos) {
        size_t end = pos;
        while (end < doc.size() && (isalnum((unsigned char)doc[end]) || doc[end] == '_' || doc[end] == '.'))
            ++end;
        std::string name = doc.substr(pos, end - pos);
        if (name.find(".cpp") == std::string::npos) { pos = end; continue; }
        if (exists("test/" + name)) ++found;
        else { ++missing; std::fprintf(stderr, "  doc mentions test/%s - MISSING\n", name.c_str()); }
        pos = end;
    }
    CHECK(found >= 7);      // the doc lists the older test set
    CHECK_EQ((int)missing, 0);

    // Reverse direction. Until 2026-10-23 this gate only asked "does every test
    // the doc names exist?", so a test file that was never documented stayed
    // invisible to every future reader - and two of them had been sitting there
    // (test_stubs.cpp, test_mainwindow_stubs.cpp). Check disk -> doc as well.
    int testFiles = 0, undocumented = 0;
    std::error_code dirEc;
    for (const auto &e : fs::directory_iterator(fs::path(g_mainDirW) / "test", dirEc)) {
        if (!e.is_regular_file()) continue;
        const std::string fn = e.path().filename().string();
        if (fn.rfind("test_", 0) != 0) continue;
        if (fn.size() < 4 || fn.substr(fn.size() - 4) != ".cpp") continue;
        ++testFiles;
        if (doc.find(fn) == std::string::npos) {
            ++undocumented;
            std::fprintf(stderr,
                         "  test/%s exists but is NOT listed in doc - add a row\n",
                         fn.c_str());
        }
    }
    CHECK(testFiles >= 20);
    CHECK_EQ(undocumented, 0);
}

// ---------------------------------------------------------------------------
// 3. APIs documented in script/scripts/lua_api.txt are registered in LuaEngine.cpp
// ---------------------------------------------------------------------------
static void test_documented_apis_registered() {
    std::string doc = readFile(fs::path(g_mainDirW) / "src/script/scripts/lua_api.txt");
    std::string eng = readFile(fs::path(g_mainDirW) / "src/script/LuaEngine.cpp");
    std::set<std::string> missing;
    const char *kPrefixes[] = { "editor:", "win:" };
    size_t pos = 0;
    while (pos < doc.size()) {
        size_t best = std::string::npos;
        size_t bestLen = 0;
        for (const char *pfx : kPrefixes) {
            size_t f = doc.find(pfx, pos);
            if (f != std::string::npos && (best == std::string::npos || f < best)) {
                best = f;
                bestLen = strlen(pfx);
            }
        }
        if (best == std::string::npos) break;
        size_t nameStart = best + bestLen;   // skip the whole prefix
        size_t end = nameStart;
        while (end < doc.size() && (isalnum((unsigned char)doc[end]) || doc[end] == '_'))
            ++end;
        std::string api = doc.substr(nameStart, end - nameStart);
        if (!api.empty() && eng.find("\"" + api + "\"") == std::string::npos)
            missing.insert(api);
        pos = end;
    }
    for (const auto &m : missing)
        std::fprintf(stderr, "  documented API missing in LuaEngine: %s\n", m.c_str());
    CHECK(missing.empty());
}

// ---------------------------------------------------------------------------
// 3b. HostOps registry projection gate (m020 single-source rule).
// Every op registered in ui/MainWindow_ops.cpp must appear in
// script/scripts/lua_api.txt under its underscore form (doc.get_text ->
// pecia.doc_get_text). A drift here means scripts/AI read a stale manual.
// ---------------------------------------------------------------------------
static void test_hostops_documented() {
    std::string doc = readFile(fs::path(g_mainDirW) / "src/script/scripts/lua_api.txt");
    std::string ops = readFile(fs::path(g_mainDirW) / "src/ui/MainWindow_ops.cpp");
    std::set<std::string> missing;
    const std::string pat = "reg.add({\"";
    size_t pos = 0;
    while ((pos = ops.find(pat, pos)) != std::string::npos) {
        size_t start = pos + pat.size();
        size_t end = ops.find('"', start);
        if (end == std::string::npos) break;
        std::string name = ops.substr(start, end - start);
        std::string fn;
        for (char c : name) fn.push_back(c == '.' ? '_' : c);
        if (doc.find("pecia." + fn) == std::string::npos) missing.insert(name);
        pos = end;
    }
    for (const auto &m : missing)
        std::fprintf(stderr, "  host op not documented in lua_api.txt: %s\n", m.c_str());
    CHECK(missing.empty());
    // the scan itself must not be blind: registry had at least one op
    CHECK(!ops.empty());
}

// ---------------------------------------------------------------------------
// 4. Every shipped UI language must carry the exact same key set.
// Previously only en/zh-CN were compared, so a key added for those two could
// silently be missing (raw key shown in the UI) in the other 14 languages.
// ---------------------------------------------------------------------------
static const char *kLangCodes[] = {
    "en", "zh-CN", "zh-TW", "ja", "ko", "de", "fr", "es",
    "pt-BR", "it", "ru", "tr", "vi", "id", "hi", "ar"
};

static std::set<std::string> langKeys(const std::string &rel) {
    std::set<std::string> keys;
    std::string txt = readFile(fs::path(g_mainDirW) / fs::path(rel));
    std::istringstream ss(txt);
    std::string line;
    while (std::getline(ss, line)) {
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        char c0 = line[0];
        if (c0 == '#' || c0 == '[') continue;
        keys.insert(line.substr(0, eq));
    }
    return keys;
}

// ---------------------------------------------------------------------------
// 4b. lang files must fit in the fixed I18n table (I18N_MAX_ENTRIES).
// I18n::load() silently drops every key past the cap, so an overflow shows up
// as missing UI strings rather than as an error. Fail the build instead.
// ---------------------------------------------------------------------------
static int langKeyCount(const std::string &rel) {
    std::string txt = readFile(fs::path(g_mainDirW) / fs::path(rel));
    std::istringstream ss(txt);
    std::string line;
    int n = 0;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string t = line;
        size_t b = t.find_first_not_of(" \t");
        if (b == std::string::npos) continue;
        if (t[b] == '#' || t[b] == '[') continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos) continue;
        std::string key = t.substr(0, eq);
        size_t e = key.find_last_not_of(" \t");
        if (e == std::string::npos) continue;
        key = key.substr(0, e + 1);
        if (key.empty()) continue;
        ++n;
    }
    return n;
}

static void test_lang_entry_capacity() {
    for (const char *code : kLangCodes) {
        std::string rel = std::string("assets/lang/") + code + ".ini";
        int n = langKeyCount(rel);
        if (n > I18N_MAX_ENTRIES)
            std::fprintf(stderr, "  %s: %d entries (cap %d) - the last %d key(s) would be SILENTLY dropped\n",
                         rel.c_str(), n, I18N_MAX_ENTRIES, n - I18N_MAX_ENTRIES);
        CHECK(n <= I18N_MAX_ENTRIES);
        // Warn (do not fail) when headroom gets low, so it is fixed early.
        if (n * 2 > I18N_MAX_ENTRIES)
            std::fprintf(stderr, "  note: %s is using >50%% of the lang table\n", rel.c_str());
    }
}

static void test_lang_key_parity() {
    std::set<std::string> en = langKeys("assets/lang/en.ini");
    CHECK(!en.empty());
    for (const char *code : kLangCodes) {
        std::string rel = std::string("assets/lang/") + code + ".ini";
        int raw = langKeyCount(rel);
        std::set<std::string> keys = langKeys(rel);
        if (raw != (int)keys.size()) {
            std::fprintf(stderr, "  %s: %d duplicate key(s)\n",
                         rel.c_str(), raw - (int)keys.size());
        }
        CHECK_EQ(raw, (int)keys.size());
        for (const auto &k : en)
            if (!keys.count(k)) std::fprintf(stderr, "  en key missing in %s: %s\n", code, k.c_str());
        for (const auto &k : keys)
            if (!en.count(k)) std::fprintf(stderr, "  %s key missing in en: %s\n", code, k.c_str());
        CHECK(en == keys);
    }
}

// ---------------------------------------------------------------------------
// 4b-2. Every shipped language value must fit inside the I18n loader's
// internal cap (I18N_MAX_LEN). I18n::load() reads whole lines dynamically and
// REJECTS an entry at/over the cap instead of truncating it (V-33 used to cut
// hi/ja/ru translations at 255 bytes, sometimes mid-UTF-8). A rejected entry
// would silently show its raw key, so fail the build here first.
// ---------------------------------------------------------------------------
static void test_lang_value_length() {
    for (const char *code : kLangCodes) {
        std::string rel = std::string("assets/lang/") + code + ".ini";
        std::string txt = readFile(fs::path(g_mainDirW) / fs::path(rel));
        CHECK(!txt.empty());
        if (txt.size() >= 3 && (unsigned char)txt[0] == 0xEF &&
            (unsigned char)txt[1] == 0xBB && (unsigned char)txt[2] == 0xBF)
            txt.erase(0, 3);
        std::istringstream ss(txt);
        std::string line;
        int bad = 0;
        while (std::getline(ss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::string t = line;
            size_t b = t.find_first_not_of(" \t");
            if (b == std::string::npos) continue;
            if (t[b] == '#' || t[b] == '[') continue;
            size_t eq = t.find('=');
            if (eq == std::string::npos) continue;
            std::string key = t.substr(0, eq);
            std::string val = t.substr(eq + 1);
            auto trimStr = [](std::string &s) {
                size_t sb = s.find_first_not_of(" \t\r\n");
                size_t se = s.find_last_not_of(" \t\r\n");
                s = (sb == std::string::npos) ? std::string()
                                              : s.substr(sb, se - sb + 1);
            };
            trimStr(key);
            trimStr(val);
            // Unescape the literal "\n" exactly as I18n::load() does.
            std::string unescaped;
            unescaped.reserve(val.size());
            for (size_t i = 0; i < val.size(); ++i) {
                if (val[i] == '\\' && i + 1 < val.size() && val[i + 1] == 'n') {
                    unescaped += '\n';
                    ++i;
                } else {
                    unescaped += val[i];
                }
            }
            if (unescaped.size() >= I18N_MAX_LEN) {
                std::fprintf(stderr,
                             "  %s: value for %s is %d bytes (cap %d) - I18n::load would reject it\n",
                             rel.c_str(), key.c_str(),
                             (int)unescaped.size(), I18N_MAX_LEN);
                ++bad;
            }
            if (key.size() >= I18N_MAX_LEN) {
                std::fprintf(stderr, "  %s: key is %d bytes (cap %d)\n",
                             rel.c_str(), (int)key.size(), I18N_MAX_LEN);
                ++bad;
            }
        }
        CHECK_EQ(bad, 0);
    }
}

// ---------------------------------------------------------------------------
// 4c. Shipped theme files must name themselves in every UI language.
// Theme names live in theme/<stem>.ini as `name.<lang>`, so a user-supplied
// theme is translatable without touching the program's language packs.
// ---------------------------------------------------------------------------
static void test_theme_name_translations() {
    static const char *themes[] = { "light", "dark", "cream", "ice", "mint" };
    for (const char *stem : themes) {
        fs::path p = fs::path(g_mainDirW) / "assets" / "theme" / (std::string(stem) + ".ini");
        std::string txt = readFile(p);
        CHECK(!txt.empty());
        std::map<std::string, std::string> kv;
        std::istringstream ss(txt);
        std::string line;
        while (std::getline(ss, line)) {
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq);
            std::string v = line.substr(eq + 1);
            auto trim = [](std::string &s) {
                size_t b = s.find_first_not_of(" \t\r\n");
                size_t e = s.find_last_not_of(" \t\r\n");
                s = (b == std::string::npos) ? std::string() : s.substr(b, e - b + 1);
            };
            trim(k);
            trim(v);
            if (!k.empty()) kv[k] = v;
        }
        if (kv["name"].empty())
            std::fprintf(stderr, "  theme/%s.ini: missing English `name`\n", stem);
        CHECK(!kv["name"].empty());
        for (const char *code : kLangCodes) {
            const std::string key = std::string("name.") + code;
            auto it = kv.find(key);
            if (it == kv.end() || it->second.empty())
                std::fprintf(stderr, "  theme/%s.ini: missing %s\n", stem, key.c_str());
            CHECK(it != kv.end() && !it->second.empty());
        }
    }
}

// ---------------------------------------------------------------------------
// 5. Third-party libs named in README.md exist under .thirdparty/
// ---------------------------------------------------------------------------
static void test_readme_thirdparty_dirs() {
    std::string readme = readFile(fs::path(g_mainDirW) / "README.md");
    auto thirdparty = [](const std::string &prefix) {
        fs::path tp = fs::path(g_mainDirW).parent_path() / ".thirdparty";
        if (!fs::exists(tp)) return false;
        for (const auto &e : fs::directory_iterator(tp))
            if (e.is_directory() &&
                e.path().filename().string().find(prefix) == 0)
                return true;
        return false;
    };
    CHECK(thirdparty("fltk-"));
    CHECK(thirdparty("lua-"));
    if (readme.find("PCRE2") != std::string::npos)
        CHECK(thirdparty("pcre2-"));
}

// ---------------------------------------------------------------------------
// 6. Every file listed in DOCS_MANIFEST.md exists
// ---------------------------------------------------------------------------
static void test_manifest_files_exist() {
    std::string manifest = readFile(fs::path(g_mainDirW) / "docs/DOCS_MANIFEST.md");
    CHECK(!manifest.empty());
    std::istringstream ss(manifest);
    std::string line;
    int missing = 0, checked = 0;
    while (std::getline(ss, line)) {
        size_t bt = line.find('`');
        if (bt == std::string::npos) continue;
        size_t be = line.find('`', bt + 1);
        if (be == std::string::npos) continue;
        std::string path = line.substr(bt + 1, be - bt - 1);
        if (path.find('.') == std::string::npos) continue;
        // All manifest entries (incl. AGENTS.md) are resolved relative to
        // main/ — AGENTS.md was moved into main/ so it is version-controlled.
        std::string rel = path;
        if (exists(rel)) ++checked;
        else {
            ++missing;
            std::fprintf(stderr, "  manifest lists %s - MISSING\n", path.c_str());
        }
    }
    CHECK(checked >= 6);
    CHECK_EQ((int)missing, 0);
}

// ---------------------------------------------------------------------------
// 7. The "main/ top-level tree" in every shipped README (root README.md +
//    docs/README/README.<lang>.md x15) and in 目录结构说明.md == main/'s real top level.
// The rule is "list every top-level entry (.git excepted)": that is the only
// standard that can be checked mechanically. A file/dir added on disk but
// never registered in a tree (or an entry left behind after a rename) is
// exactly the drift humans keep missing, so the build fails instead of
// silently shipping a stale document.
// ---------------------------------------------------------------------------
// Extract the tree from the first fenced block whose first non-empty line is
// "main/". Anchoring on that text (not on a heading) keeps this working for
// the localized READMEs, whose section heading is translated.
static bool treeEntries(const std::string &doc, std::set<fs::path> &out) {
    // Top-level entries sit at column 0 behind a tree glyph ("|-- " / "`-- ",
    // as UTF-8 bytes); deeper nesting is indented and ignored by construction.
    const std::string kMid = "\xe2\x94\x9c\xe2\x94\x80\xe2\x94\x80 ";
    const std::string kEnd = "\xe2\x94\x94\xe2\x94\x80\xe2\x94\x80 ";
    size_t pos = 0;
    while ((pos = doc.find("```", pos)) != std::string::npos) {
        size_t open = pos + 3;
        size_t close = doc.find("```", open);
        if (close == std::string::npos) return false;
        std::istringstream ss(doc.substr(open, close - open));
        std::set<fs::path> tmp;
        std::string line;
        bool seenRoot = false, isTree = true;
        while (std::getline(ss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!seenRoot) {
                if (line.empty()) continue;          // skip leading blank lines
                if (line != "main/") { isTree = false; break; }
                seenRoot = true;
                continue;
            }
            if (line.compare(0, kMid.size(), kMid) != 0 &&
                line.compare(0, kEnd.size(), kEnd) != 0)
                continue;
            size_t s = kMid.size();
            size_t t = line.find_first_of(" \t", s);
            if (t == std::string::npos) t = line.size();
            std::string name = line.substr(s, t - s);
            while (!name.empty() && (name.back() == '/' || name.back() == '\\')) name.pop_back();
            if (!name.empty()) tmp.insert(fs::u8path(name));
        }
        if (isTree && seenRoot) { out = tmp; return true; }
        pos = close + 3;
    }
    return false;
}

// Returns the number of mismatches for one document (0 = in sync).
// `label` is kept ASCII: it is printed to the console on failure.
static int checkTreeAgainstDisk(const std::string &label, const fs::path &docPath,
                                const std::set<fs::path> &onDisk) {
    std::string doc = readFile(docPath);
    std::set<fs::path> inDoc;
    if (doc.empty() || !treeEntries(doc, inDoc)) {
        std::fprintf(stderr, "  %s: no \"main/\" directory tree block found\n", label.c_str());
        return 1;
    }
    if (inDoc.size() < 10) {   // guards against a gutted / stub tree
        std::fprintf(stderr, "  %s: tree lists only %d entries - looks like a stub\n",
                     label.c_str(), (int)inDoc.size());
        return 1;
    }
    int bad = 0;
    for (const auto &p : onDisk)
        if (!inDoc.count(p)) {
            ++bad;
            std::fprintf(stderr, "  %s: main/%s exists but is NOT registered in the tree\n",
                         label.c_str(), p.u8string().c_str());
        }
    for (const auto &p : inDoc)
        if (!onDisk.count(p)) {
            ++bad;
            std::fprintf(stderr, "  %s: tree lists %s - but it is NOT on disk\n",
                         label.c_str(), p.u8string().c_str());
        }
    return bad;
}

static void test_dir_tree_matches() {
    std::set<fs::path> onDisk;
    for (const auto &ent : fs::directory_iterator(g_mainDirW)) {
        fs::path name = ent.path().filename();
        if (name == ".git") continue;   // VCS metadata, not a source entry
        onDisk.insert(name);
    }
    CHECK(onDisk.size() >= 10);

    int bad = 0;
    // Wide literal: the doc filename is Chinese, and a narrow literal would be
    // UTF-8 bytes misread as the ACP by std::filesystem (see test 2).
    bad += checkTreeAgainstDisk("dir-tree doc",
                                fs::path(g_mainDirW) / L"docs/\u76ee\u5f55\u7ed3\u6784\u8bf4\u660e.md", onDisk);
    bad += checkTreeAgainstDisk("README.md", fs::path(g_mainDirW) / "README.md", onDisk);

    int localized = 0;
    // 语言 README 位于 docs/README/ 子目录（与界面截图同目录，图片走相对路径）。
    for (const auto &ent : fs::directory_iterator(fs::path(g_mainDirW) / "docs" / "README")) {
        std::string fn = ent.path().filename().string();
        if (fn.find("README.") != 0 || fn.compare(fn.size() - 3, 3, ".md") != 0)
            continue;
        ++localized;
        bad += checkTreeAgainstDisk(fn, ent.path(), onDisk);
    }
    CHECK_EQ(localized, 15);   // 15 translated READMEs, no more no less
    CHECK_EQ(bad, 0);
}

// ---------------------------------------------------------------------------
// 10. Source hygiene lints (m026)
//
// Both rules came out of the second-round audit. They are cheap to state in a
// comment and cheap to break silently, so they are checked against the text
// instead: comment lines are skipped, so explaining the rule is not a
// violation - calling it is.
// ---------------------------------------------------------------------------
static bool lineContainsCall(const std::string &src, const char *needle)
{
    std::istringstream in(src);
    std::string line;
    while (std::getline(in, line)) {
        size_t b = line.find_first_not_of(" \t\r");
        if (b == std::string::npos) continue;
        if (line.compare(b, 2, "//") == 0) continue;      // explanation, not a call
        if (line.compare(b, 2, "/*") == 0) continue;
        if (line.find(needle, b) != std::string::npos) return true;
    }
    return false;
}

static void test_source_hygiene()
{
    static const char *const dirs[] = { "src/core", "src/editor", "src/ui", "src/script",
                                        "src/mdview", "src/agent", "src/AIChat", "LuaTool" };
    int ansiBoxes = 0, foreignRegistrants = 0, nativeBoxes = 0;
    int stderrOffenders = 0;
    std::string lastOffender;
    std::string lastStderrOffender;
    for (const char *d : dirs) {
        std::error_code ec;
        for (const auto &ent : fs::recursive_directory_iterator(
                 fs::path(g_mainDirW) / fs::u8path(d), ec)) {
            if (ec) break;
            if (!ent.is_regular_file()) continue;
            const fs::path p = ent.path();
            if (p.extension() != L".cpp") continue;
            const std::string src = readFile(p);
            // Script text is UTF-8: MessageBoxA shows Chinese as mojibake on
            // every code page that is not GBK. Native boxes are MessageBoxW.
            if (lineContainsCall(src, "MessageBoxA(")) {
                ++ansiBoxes;
                lastOffender = p.filename().string();
            }
            // 统一弹窗口径：能给用户看的文本信息必须走应用主题化对话框
            //（UiBridge -> ConfirmDialog）。原生 MessageBoxW 只允许留在崩溃
            // 处理器里，那时主题与窗口都可能已经不可用。
            if (lineContainsCall(src, "MessageBoxW(") &&
                p.filename() != L"CrashReport.cpp") {
                ++nativeBoxes;
                lastOffender = p.filename().string();
            }
            // V-54: stderr is reserved for the documented whitelist (the
            // --mcp-selftest output, the env-gated image-policy diagnostic,
            // and I18n's fail-visible oversized-entry loader warning).
            // Everything else must go through OpLog instead of polluting a
            // host application's stderr log stream.
            if (src.find("fprintf(stderr") != std::string::npos) {
                const std::string fn = p.filename().string();
                if (fn != "McpServer.cpp" && fn != "preprocess.cpp" &&
                    fn != "I18n.cpp") {
                    ++stderrOffenders;
                    lastStderrOffender = fn;
                }
            }
            // WidgetRegistry can only filter NULL entries; liveness depends on
            // the registrant removing itself, which only DialogBase does.
            if (lineContainsCall(src, "WidgetRegistry::instance().add(") &&
                p.filename() != L"DialogBase.cpp") {
                ++foreignRegistrants;
                lastOffender = p.filename().string();
            }
        }
    }
    if (ansiBoxes) std::fprintf(stderr, "  MessageBoxA call in %s\n", lastOffender.c_str());
    if (nativeBoxes) std::fprintf(stderr, "  native MessageBoxW outside CrashReport in %s\n", lastOffender.c_str());
    if (foreignRegistrants) std::fprintf(stderr, "  foreign registry add in %s\n", lastOffender.c_str());
    if (stderrOffenders) std::fprintf(stderr, "  non-whitelisted fprintf(stderr) in %s\n",
                                      lastStderrOffender.c_str());
    CHECK_EQ(ansiBoxes, 0);
    CHECK_EQ(nativeBoxes, 0);
    CHECK_EQ(foreignRegistrants, 0);
    CHECK_EQ(stderrOffenders, 0);
}

// ---------------------------------------------------------------------------
// 11. The shipped-docs copy rule (m021)
//
// 使用说明.zh-CN.html / 使用说明.en.html and MCP接入.md must be copied next to the executable by
// CMake (build/docs/), or the 帮助 > 使用说明 menu opens nothing. This rule
// was silently lost in the m025 CMakeLists rebuild while every gate stayed
// green, so its existence is now checked here. CMake comment lines (# ...)
// do not count: naming a file in a comment is not shipping it.
// ---------------------------------------------------------------------------
static bool cmakeNonCommentHas(const std::string &src, const char *needle)
{
    std::istringstream in(src);
    std::string line;
    while (std::getline(in, line)) {
        size_t b = line.find_first_not_of(" \t\r");
        if (b == std::string::npos) continue;
        if (line.compare(b, 1, "#") == 0) continue;   // explanation, not a rule
        if (line.find(needle, b) != std::string::npos) return true;
    }
    return false;
}

static void test_shipped_docs_copy_rule()
{
    const std::string cm = readFile(fs::path(g_mainDirW) / "CMakeLists.txt");
    // Narrow literals are UTF-8 bytes under /utf-8, matching the file bytes.
    // The manual ships per language (r042 item 5): both editions must be in
    // the copy rule or 帮助 > 使用说明 opens nothing for someone.
    CHECK(cmakeNonCommentHas(cm, "使用说明.zh-CN.html"));
    CHECK(cmakeNonCommentHas(cm, "使用说明.en.html"));
    CHECK(cmakeNonCommentHas(cm, "MCP接入.md"));
    CHECK(cmakeNonCommentHas(cm, "copy_if_different"));
    CHECK(cmakeNonCommentHas(cm, "/docs"));
    // both editions must exist on disk next to CMakeLists' docs/ folder
    CHECK(exists("docs/使用说明.zh-CN.html"));
    CHECK(exists("docs/使用说明.en.html"));
    // the old single-file handbook must be gone (its name lives on only in
    // the two new editions)
    CHECK(!exists("docs/使用说明.html"));
}

static void test_gui_test_labels() {
    const std::string cm = readFile(fs::path(g_mainDirW) / "CMakeLists.txt");
    CHECK(cmakeNonCommentHas(cm,
        "set_tests_properties(mcp_stdio PROPERTIES LABELS \"gui\")"));
    CHECK(cmakeNonCommentHas(cm,
        "set_tests_properties(mcp_stdio PROPERTIES SKIP_REGULAR_EXPRESSION \"PECIA-GATE-SKIP\")"));
    // 跳过标记必须是专用词：泛词（如单独的 SKIP）会把带该词的失败输出
    // 也判成 Skipped，真失败被吞。
    CHECK(!cmakeNonCommentHas(cm, "SKIP_REGULAR_EXPRESSION \"SKIP\""));
    CHECK(cmakeNonCommentHas(cm,
        "set_tests_properties(vscroll_reach PROPERTIES LABELS \"gui\")"));
    CHECK(cmakeNonCommentHas(cm,
        "set_tests_properties(ui_smoke PROPERTIES LABELS \"gui\")"));
    CHECK(cmakeNonCommentHas(cm,
        "set_tests_properties(mainwindow_smoke PROPERTIES LABELS \"gui\")"));
    int guiLabels = 0;
    size_t labelPos = 0;
    const std::string marker = "PROPERTIES LABELS \"gui\"";
    while ((labelPos = cm.find(marker, labelPos)) != std::string::npos) {
        ++guiLabels;
        labelPos += marker.size();
    }
    CHECK_EQ(guiLabels, 4);
}

static void test_mcp_dispatcher_initialization_order() {
    const std::string src = readFile(fs::path(g_mainDirW) / "src/agent/McpServer.cpp");
    const size_t cls = src.find("class StdioDispatcher");
    CHECK(cls != std::string::npos);
    if (cls == std::string::npos) return;
    const size_t sink = src.find("Sink sink_;", cls);
    const size_t worker = src.find("std::thread worker_;", cls);
    const size_t mutex = src.find("std::mutex mutex_;", cls);
    const size_t cv = src.find("std::condition_variable cv_;", cls);
    const size_t idle = src.find("std::condition_variable idleCv_;", cls);
    const size_t sinkMutex = src.find("std::mutex sinkMutex_;", cls);
    const size_t jobs = src.find("std::deque<Job> jobs_;", cls);
    const size_t busy = src.find("bool busy_ = false;", cls);
    const size_t stop = src.find("bool stop_ = false;", cls);
    CHECK(sink != std::string::npos && sink < worker);
    CHECK(mutex != std::string::npos && mutex < worker);
    CHECK(cv != std::string::npos && cv < worker);
    CHECK(idle != std::string::npos && idle < worker);
    CHECK(sinkMutex != std::string::npos && sinkMutex < worker);
    CHECK(jobs != std::string::npos && jobs < worker);
    CHECK(busy != std::string::npos && busy < worker);
    CHECK(stop != std::string::npos && stop < worker);
}

static void test_build_gate_commands() {
    const std::string build = readFile(fs::path(g_mainDirW) / "tools/build/5_build_pecia.bat");
    const std::string full = readFile(fs::path(g_mainDirW) / "tools/build/full.bat");
    CHECK(build.find("if \"%PECIA_GUI_TESTS%\"==\"1\"") != std::string::npos);
    CHECK(build.find("set \"PECIA_MCP_GATE=1\"") != std::string::npos);
    CHECK(build.find("ctest -LE gui --output-on-failure") != std::string::npos);
    CHECK(build.find("ctest --output-on-failure") != std::string::npos);
    CHECK(full.find("set \"PECIA_GUI_TESTS=1\"") != std::string::npos);
    CHECK(full.find("set \"PECIA_MCP_GATE=1\"") != std::string::npos);
    CHECK(full.find("setlocal enabledelayedexpansion") <
          full.find("set \"PECIA_GUI_TESTS=1\""));
    CHECK(full.find("setlocal enabledelayedexpansion") <
          full.find("set \"PECIA_MCP_GATE=1\""));
}

int main() {
    g_mainDirW = (fs::path(exeDirW()) / L".." / L"main").lexically_normal();
    test_key_files_exist();
    test_doc_test_list_matches();
    test_documented_apis_registered();
    test_hostops_documented();
    test_lang_entry_capacity();
    test_lang_key_parity();
    test_lang_value_length();
    test_theme_name_translations();
    test_readme_thirdparty_dirs();
    test_manifest_files_exist();
    test_dir_tree_matches();
    test_source_hygiene();
    test_shipped_docs_copy_rule();
    test_gui_test_labels();
    test_mcp_dispatcher_initialization_order();
    test_build_gate_commands();
    int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n",
                 test::checkCount(), fails);
    return fails ? 1 : 0;
}
