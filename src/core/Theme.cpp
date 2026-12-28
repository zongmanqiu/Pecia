// Theme.cpp - Theme implementation.
//
// Colors come from per-theme files under exeDir/theme/<name>.ini (mirroring
// exeDir/lang/<code>.ini). settings.ini only stores theme.name (the chosen
// theme); the actual palette is read from the theme file at load time. The
// light defaults below are a fallback only, so a missing/corrupt theme file
// never leaves the app invisible.
#include "Theme.h"
#include "Config.h"
#include "PathUtils.h"
#include <FL/filename.H>   // FL_PATH_MAX
#include <FL/fl_utf8.h>    // fl_fopen (UTF-8 safe)
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#endif


static bool hexNibble(char c, unsigned &v) {
    if (c >= '0' && c <= '9') { v = (unsigned)(c - '0'); return true; }
    if (c >= 'a' && c <= 'f') { v = (unsigned)(c - 'a' + 10); return true; }
    if (c >= 'A' && c <= 'F') { v = (unsigned)(c - 'A' + 10); return true; }
    return false;
}

// Parse a color value: "#RRGGBB" / "#RGB" or "R,G,B" (strict: 0..255 only).
static bool parseColor(const char *str, Fl_Color &out) {
    if (!str || !*str) return false;
    if (str[0] == '#') {
        const char *hex = str + 1;
        const size_t len = strlen(hex);
        if (len != 3 && len != 6) return false;
        unsigned vals[6];
        for (size_t i = 0; i < len; ++i) {
            if (!hexNibble(hex[i], vals[i])) return false;
        }
        if (len == 3) {
            const unsigned r = vals[0] * 16 + vals[0];
            const unsigned g = vals[1] * 16 + vals[1];
            const unsigned b = vals[2] * 16 + vals[2];
            out = fl_rgb_color((uchar)r, (uchar)g, (uchar)b);
            return true;
        }
        const unsigned r = vals[0] * 16 + vals[1];
        const unsigned g = vals[2] * 16 + vals[3];
        const unsigned b = vals[4] * 16 + vals[5];
        out = fl_rgb_color((uchar)r, (uchar)g, (uchar)b);
        return true;
    }
    const char *p = str;
    auto skipSpace = [&]() {
        while (*p == ' ' || *p == '\t') ++p;
    };
    auto parseComp = [&](int &v) -> bool {
        skipSpace();
        if (*p < '0' || *p > '9') return false;
        int val = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10 + (*p - '0');
            if (val > 255) return false;
            ++p;
        }
        v = val;
        return true;
    };
    int r = 0, g = 0, b = 0;
    if (!parseComp(r)) return false;
    skipSpace(); if (*p != ',') return false; ++p;
    if (!parseComp(g)) return false;
    skipSpace(); if (*p != ',') return false; ++p;
    if (!parseComp(b)) return false;
    skipSpace();
    if (*p != '\0') return false;
    out = fl_rgb_color((uchar)r, (uchar)g, (uchar)b);
    return true;
}

// Built-in light defaults: used as the initial object and as the fallback
// when a theme file is missing or corrupt. NOT the source of truth — the
// palette normally comes from exeDir/theme/<name>.ini.
static ThemeColors lightDefaults() {
    // ThemeColors has in-class light defaults; nothing extra to set here.
    return ThemeColors();
}

// Apply one color key to the matching field. Returns true if the key was
// recognised and the value parsed; an unrecognised key or a bad value is
// ignored (so a partial/corrupt key never wipes a colour).
static bool applyKey(ThemeColors &tc, const char *key, const char *val) {
    Fl_Color c;
    if (parseColor(val, c)) {
        if      (strcmp(key, "text1")       == 0) { tc.text1       = c; return true; }
        else if (strcmp(key, "text2")       == 0) { tc.text2       = c; return true; }
        else if (strcmp(key, "background1") == 0) { tc.background1 = c; return true; }
        else if (strcmp(key, "background2") == 0) { tc.background2 = c; return true; }
        else if (strcmp(key, "background3") == 0) { tc.background3 = c; return true; }
        else if (strcmp(key, "highlight1")  == 0) { tc.highlight1  = c; return true; }
        else if (strcmp(key, "highlight2")  == 0) { tc.highlight2  = c; return true; }
        else if (strcmp(key, "highlight3")  == 0) { tc.highlight3  = c; return true; }
    }
    // Non-color keys: display name translations.
    if (strcmp(key, "name") == 0) {
        tc.displayName = val;
        return true;
    }
    // name.zh-CN, name.ja, name.ko, name.pt-BR, ... - one entry per language.
    // Stored generically so a user-added theme works in every UI language
    // without any code change.
    if (strncmp(key, "name.", 5) == 0) {
        const char *lang = key + 5;
        if (*lang) {
            for (auto &kv : tc.nameTranslations) {
                if (kv.first == lang) {
                    kv.second = val;
                    return true;
                }
            }
            tc.nameTranslations.emplace_back(lang, val);
            return true;
        }
    }
    return false;
}

int ThemeColors::loadFromFile(const char *path) {
    FILE *fp = path ? fl_fopen(path, "rb") : nullptr;
    if (!fp) return -1;
    int applied = 0;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        // Skip comments and blank lines.
        char *p = line;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
        if (*p == 0 || *p == '#') continue;
        // Split key = value at the first '='.
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *key = p;
        char *val = eq + 1;
        // Trim key trailing spaces.
        char *e = key + strlen(key);
        while (e > key && (e[-1] == ' ' || e[-1] == '\t')) *--e = 0;
        // Trim val leading spaces.
        while (*val == ' ' || *val == '\t') ++val;
        // Trim val trailing spaces/\r/\n.
        char *ve = val + strlen(val);
        while (ve > val && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\r' || ve[-1] == '\n')) *--ve = 0;
        if (applyKey(*this, key, val)) ++applied;
    }
    fclose(fp);
    return applied;
}

// ---------------------------------------------------------------------------
// Themed FL_BORDER_BOX replacement
// ---------------------------------------------------------------------------

// Global border colour — initialised to the light-theme borderLine()
// default so the app looks right even before the first theme load.
Fl_Color g_borderColour = fl_color_average(fl_rgb_color(0, 0, 0),
                                           fl_rgb_color(255, 255, 255), 0.55f);
Fl_Color g_popupCheckColor = 0;  // set before popup() to theme highlight2

// Custom draw function for FL_BORDER_BOX that uses g_borderColour
// instead of FLTK's hardcoded FL_BLACK.
static void themed_border_box(int x, int y, int w, int h, Fl_Color bgcolor) {
    Fl::set_box_color(bgcolor);
    fl_rectf(x, y, w, h);
    Fl::set_box_color(g_borderColour);
    fl_rect(x, y, w, h);
}

// Custom draw function for FL_BORDER_FRAME that uses g_borderColour
// instead of FLTK's hardcoded FL_BLACK.
static void themed_border_frame(int x, int y, int w, int h, Fl_Color /*c*/) {
    Fl::set_box_color(g_borderColour);
    fl_rect(x, y, w, h);
}

void theme_registerBorderBox() {
    // Replace FLTK's built-in FL_BORDER_BOX draw function + insets
    // (1,1,2,2 = 1px border on all sides, matching the stock definition).
    Fl::set_boxtype(FL_BORDER_BOX, themed_border_box, 1, 1, 2, 2);
    
    // Replace FLTK's built-in FL_BORDER_FRAME draw function + insets
    // (1,1,2,2 = 1px border on all sides, matching the stock definition).
    Fl::set_boxtype(FL_BORDER_FRAME, themed_border_frame, 1, 1, 2, 2);
}

// ---------------------------------------------------------------------------

Theme::Theme() {
    m_colors = lightDefaults();
    m_preset = THEME_PRESET_LIGHT;
}

std::string Theme::displayName(const char *lang) const {
    std::string name = m_colors.localizedName(lang);
    if (!name.empty()) return name;
    // Last resort: return the preset key itself.
    return m_preset;
}

void Theme::load(const Config &cfg) {
    // V-34: match the filename length allowed by scanExtraThemes/settings
    // (a 16-byte buffer truncated any custom theme stem to 15 chars and
    // silently fell back to light).
    char name[128];
    cfg.readStr("theme.name", name, sizeof(name), THEME_PRESET_LIGHT);
    // Accept any theme name; if no matching theme file exists, light.ini is
    // the fallback (via lightDefaults or by re-resolving below).
    m_preset = name ? name : THEME_PRESET_LIGHT;

    // Resolve exeDir/theme/<name>.ini; start from the light fallback, then
    // overlay the theme file. If the file is missing we keep light.
    std::string dir = pathutil::exeDir();
    m_colors = lightDefaults();
    if (!dir.empty() && !m_preset.empty()) {
        char path[FL_PATH_MAX];
        snprintf(path, sizeof(path), "%s/theme/%s.ini", dir.c_str(), m_preset.c_str());
        if (m_colors.loadFromFile(path) < 0) {
            // Missing/corrupt file -> light fallback and remember it.
            m_preset = THEME_PRESET_LIGHT;
            m_colors = lightDefaults();
        }
    }
}

void Theme::save(Config &cfg) {
    // settings.ini only records which theme is selected. The color values
    // live in the theme file, so nothing else is persisted here.
    cfg.writeStr("theme.name", m_preset.c_str());
}

void Theme::setPreset(const char *name, Config &cfg) {
    if (!name || !*name) return;
    m_preset = name;
    cfg.writeStr("theme.name", m_preset.c_str());
}

// Scan theme/ directory and return all .ini file stems. Only the built-in
// `light` is excluded; `dark.ini` is shipped as a regular extra theme and
// must stay in the menu (see theme/README.txt).
std::vector<std::string> Theme::scanExtraThemes() {
    std::vector<std::string> themes;
    std::string dir = pathutil::exeDir();
    if (dir.empty()) return themes;

    char pattern[FL_PATH_MAX];
    snprintf(pattern, sizeof(pattern), "%s/theme/*.ini", dir.c_str());

    // Convert to wide string for Windows API
    wchar_t wPattern[FL_PATH_MAX];
    int len = MultiByteToWideChar(CP_UTF8, 0, pattern, -1, wPattern, FL_PATH_MAX);
    if (len <= 0) return themes;

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(wPattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return themes;

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;

        // Convert wide filename to a dynamically sized UTF-8 string and
        // skip names that cannot be represented instead of consuming an
        // uninitialized fixed stack buffer.
        const int needed = WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1,
                                               nullptr, 0, nullptr, nullptr);
        if (needed <= 0) continue;
        std::string fileName(static_cast<size_t>(needed), '\0');
        const int converted = WideCharToMultiByte(
            CP_UTF8, 0, fd.cFileName, -1, &fileName[0], needed, nullptr, nullptr);
        if (converted <= 0) continue;
        fileName.resize(static_cast<size_t>(converted - 1));

        // Extract stem (remove .ini extension)
        const size_t dot = fileName.find_last_of('.');
        if (dot != std::string::npos) fileName.resize(dot);

        // Skip the only built-in theme (light); dark is a shipped extra.
        if (fileName == "light") continue;

        themes.push_back(fileName);
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
    return themes;
}
