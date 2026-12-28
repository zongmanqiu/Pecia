// I18n.cpp - simple key=value string table loader
#include "I18n.h"
#include "PathUtils.h"

#include <FL/filename.H>
#include <FL/fl_string_functions.h>
#include <FL/fl_utf8.h>      // fl_fopen

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <string>
#include <vector>
#include <cstdarg>
#include <cctype>
#include <errno.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

// Static storage
I18n::Entry I18n::s_entries[I18N_MAX_ENTRIES];
int        I18n::s_count = 0;
char       I18n::s_code[16] = "en";

// Trim leading/trailing whitespace. Returns a copy without the outer run.
static std::string trim(const std::string &s) {
    const size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::string();
    const size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

// Validate the small conversion subset used by language files. Positional
// arguments, '*' width/precision and %n are rejected because the safe
// formatter deliberately supports sequential, value-owned arguments only.
// Invalid entries are not loaded: a malformed translation then falls back
// to its key instead of becoming a format/attack surface.
static bool validTranslationFormats(const char *s) {
    for (const char *p = s; *p; ++p) {
        if (*p != '%') continue;
        if (p[1] == '%') { ++p; continue; }
        const char *q = p + 1;
        if (*q == '-' || *q == '+' || *q == ' ' || *q == '#' || *q == '0')
            ++q;
        unsigned width = 0;
        while (*q >= '0' && *q <= '9') {
            width = width * 10 + static_cast<unsigned>(*q - '0');
            if (width > 4096) return false;
            ++q;
        }
        if (*q == '.') {
            ++q;
            unsigned precision = 0;
            while (*q >= '0' && *q <= '9') {
                precision = precision * 10 + static_cast<unsigned>(*q - '0');
                if (precision > 4096) return false;
                ++q;
            }
        }
        if (q[0] == 'l' && q[1] == 'l') q += 2;
        else if (*q == 'l' || *q == 'h' || *q == 'j' || *q == 'z' ||
                 *q == 't' || *q == 'L')
            ++q;
        if (*q != 's' && *q != 'd' && *q != 'i' && *q != 'u' &&
            *q != 'f' && *q != 'F' && *q != 'e' && *q != 'E' &&
            *q != 'g' && *q != 'G' && *q != 'x' && *q != 'X' &&
            *q != 'o' && *q != 'c')
            return false;
        p = q;
    }
    return true;
}

namespace {

enum class FormatKind { String, Integer, Real };
struct FormatArg {
    FormatKind kind;
    const char *text = nullptr;
    std::int64_t integer = 0;
    double real = 0.0;
};

bool parseConversion(const char *p, const char *&q) {
    if (!p || *p != '%' || p[1] == '%') return false;
    q = p + 1;
    if (*q == '-' || *q == '+' || *q == ' ' || *q == '#' || *q == '0')
        ++q;
    unsigned width = 0;
    while (*q >= '0' && *q <= '9') {
        width = width * 10 + static_cast<unsigned>(*q - '0');
        if (width > 4096) return false;
        ++q;
    }
    if (*q == '.') {
        ++q;
        unsigned precision = 0;
        while (*q >= '0' && *q <= '9') {
            precision = precision * 10 + static_cast<unsigned>(*q - '0');
            if (precision > 4096) return false;
            ++q;
        }
    }
    if (q[0] == 'l' && q[1] == 'l') q += 2;
    else if (*q == 'l' || *q == 'h' || *q == 'j' || *q == 'z' ||
             *q == 't' || *q == 'L')
        ++q;
    return *q == 's' || *q == 'd' || *q == 'i' || *q == 'u' ||
           *q == 'f' || *q == 'F' || *q == 'e' || *q == 'E' ||
           *q == 'g' || *q == 'G' || *q == 'x' || *q == 'X' ||
           *q == 'o' || *q == 'c';
}

std::string formatOne(const char *spec, const char *end, const FormatArg &arg) {
    if (!parseConversion(spec, end)) return {};
    const char type = *end;
    if (arg.kind == FormatKind::String && type != 's') return {};
    if (arg.kind == FormatKind::Integer &&
        !(type == 'd' || type == 'i' || type == 'u' || type == 'x' ||
          type == 'X' || type == 'o' || type == 'c'))
        return {};
    if (arg.kind == FormatKind::Real &&
        !(type == 'f' || type == 'F' || type == 'e' || type == 'E' ||
          type == 'g' || type == 'G'))
        return {};

    // Build a standalone conversion from validated flags/width/precision.
    // Integer conversions get an explicit ll modifier to match int64_t;
    // floating point always receives double. No other translation text can
    // become a printf format directive.
    std::string clean(spec, static_cast<size_t>(end - spec + 1));
    const size_t typePos = clean.size() - 1;
    for (size_t i = typePos; i > 0;) {
        --i;
        const char c = clean[i];
        if (c == 'l' || c == 'h' || c == 'j' || c == 'z' ||
            c == 't' || c == 'L')
            clean.erase(i, 1);
    }
    if (arg.kind == FormatKind::Integer && type != 'c' && type != 's')
        clean.insert(clean.size() - 1, "ll");

    int needed = 0;
    if (arg.kind == FormatKind::String) {
        needed = snprintf(nullptr, 0, clean.c_str(),
                          arg.text ? arg.text : "");
    } else if (arg.kind == FormatKind::Integer) {
        if (type == 'c') {
            needed = snprintf(nullptr, 0, clean.c_str(),
                              static_cast<int>(arg.integer));
        } else if (type == 'u' || type == 'x' || type == 'X' || type == 'o') {
            needed = snprintf(nullptr, 0, clean.c_str(),
                              static_cast<unsigned long long>(arg.integer));
        } else {
            needed = snprintf(nullptr, 0, clean.c_str(),
                              static_cast<long long>(arg.integer));
        }
    } else {
        needed = snprintf(nullptr, 0, clean.c_str(), arg.real);
    }
    if (needed <= 0) return {};
    std::vector<char> buf(static_cast<size_t>(needed) + 1);
    if (arg.kind == FormatKind::String) {
        snprintf(buf.data(), buf.size(), clean.c_str(),
                 arg.text ? arg.text : "");
    } else if (arg.kind == FormatKind::Integer) {
        if (type == 'c') {
            snprintf(buf.data(), buf.size(), clean.c_str(),
                     static_cast<int>(arg.integer));
        } else if (type == 'u' || type == 'x' || type == 'X' || type == 'o') {
            snprintf(buf.data(), buf.size(), clean.c_str(),
                     static_cast<unsigned long long>(arg.integer));
        } else {
            snprintf(buf.data(), buf.size(), clean.c_str(),
                     static_cast<long long>(arg.integer));
        }
    } else {
        snprintf(buf.data(), buf.size(), clean.c_str(), arg.real);
    }
    return std::string(buf.data(), static_cast<size_t>(needed));
}

std::string safeFormat(const char *translation,
                       const std::vector<FormatArg> &args) {
    std::string out;
    size_t argIndex = 0;
    for (const char *p = translation; *p;) {
        if (*p != '%' || p[1] == '\0') {
            out += *p++;
            continue;
        }
        if (p[1] == '%') {
            out += '%';
            p += 2;
            continue;
        }

        const char *q = nullptr;
        if (!parseConversion(p, q) || argIndex >= args.size()) {
            // Invalid or missing argument: preserve the percent as ordinary
            // text and continue scanning; never call printf on this span.
            out += *p++;
            continue;
        }

        const FormatArg &arg = args[argIndex++];
        out += formatOne(p, q, arg);
        p = q + 1;
    }
    return out;
}

} // namespace

bool I18n::load(const char *code) {
    if (!code || !code[0]) return false;

    // Try, in order:
    //   1. <exe dir>/lang/<code>.ini  - works regardless of CWD
    //   2. lang/<code>.ini            - relative to CWD (legacy fallback)
    // The exe-dir lookup mirrors Config::getExeDir() so lang files and
    // settings.ini always resolve to the same directory. Without it,
    // launching Pecia from anywhere other than build/ causes I18n::load
    // to fail and I18n::get() returns the raw keys ("menu.file", ...).
    char path[FL_PATH_MAX];
    FILE *fp = nullptr;

    std::string dir = pathutil::exeDir();
    if (!dir.empty()) {
        snprintf(path, sizeof(path), "%s/lang/%s.ini", dir.c_str(), code);
        fp = fl_fopen(path, "rb");
    }
    if (!fp) {
        snprintf(path, sizeof(path), "lang/%s.ini", code);
        fp = fl_fopen(path, "rb");
    }
    if (!fp) return false;

    clear();
    fl_strlcpy(s_code, code, sizeof(s_code));

    // V-33: read the whole file and parse whole lines / values as
    // std::string. The old fixed fgets() line buffer (320 bytes) split long
    // translations in two, and the fixed 256-byte value buffer silently cut
    // them at 255 bytes - even in the middle of a UTF-8 sequence (hi/ja/ru
    // "confirm.largefile.msg", "draft.recover.msg", ...).
    std::string text;
    {
        char chunk[4096];
        size_t got = 0;
        while ((got = fread(chunk, 1, sizeof(chunk), fp)) > 0)
            text.append(chunk, got);
    }
    fclose(fp);

    // Strip a UTF-8 BOM if present (some editors add one; the BOM bytes
    // would otherwise corrupt the first key's lookup).
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }

    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        std::string line = (nl == std::string::npos)
                               ? text.substr(pos)
                               : text.substr(pos, nl - pos);
        if (nl == std::string::npos) pos = text.size() + 1;
        else pos = nl + 1;

        // Skip comments and section markers
        const std::string p = trim(line);
        if (p.empty() || p[0] == '#' || p[0] == '[') continue;

        // Split at first '='
        const size_t eq = p.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = trim(p.substr(0, eq));
        const std::string valRaw = trim(p.substr(eq + 1));

        // Unescape the literal 2-char sequence \n into a real newline so
        // multi-line dialog messages can be stored in one key=value line.
        // No other escape sequences are interpreted.
        std::string val;
        val.reserve(valRaw.size());
        for (size_t i = 0; i < valRaw.size(); ++i) {
            if (valRaw[i] == '\\' && i + 1 < valRaw.size() && valRaw[i + 1] == 'n') {
                val += '\n';
                ++i;
            } else {
                val += valRaw[i];
            }
        }

        if (key.size() >= I18N_MAX_LEN || val.size() >= I18N_MAX_LEN) {
            // Fail visible rather than cutting a translation in half (and
            // possibly mid UTF-8). test_docs rejects shipped packs that hit
            // this branch.
            fprintf(stderr, "I18n::load: skipping oversized entry '%s' in %s.ini\n",
                    key.c_str(), code);
            continue;
        }

        if (!validTranslationFormats(val.c_str())) continue;
        if (s_count >= I18N_MAX_ENTRIES) break;
        s_entries[s_count].key = key;
        s_entries[s_count].value = val;
        ++s_count;
    }
    return true;
}

const char *I18n::get(const char *key) {
    if (!key) return "";
    for (int i = 0; i < s_count; ++i) {
        if (s_entries[i].key == key)
            return s_entries[i].value.c_str();
    }
    // Return the key itself as a fallback so missing strings are obvious
    return key;
}

std::string I18n::format(const char *key, const char *a0) {
    return safeFormat(get(key), {{FormatKind::String, a0, 0, 0.0}});
}

std::string I18n::format(const char *key, const char *a0, const char *a1) {
    return safeFormat(get(key), {
        {FormatKind::String, a0, 0, 0.0},
        {FormatKind::String, a1, 0, 0.0}
    });
}

std::string I18n::format(const char *key, const std::string &a0) {
    return format(key, a0.c_str());
}

std::string I18n::format(const char *key, int a0) {
    return format(key, static_cast<std::int64_t>(a0));
}

std::string I18n::format(const char *key, unsigned a0) {
    return format(key, static_cast<std::int64_t>(a0));
}

std::string I18n::format(const char *key, std::int64_t a0) {
    return safeFormat(get(key), {{FormatKind::Integer, nullptr, a0, 0.0}});
}

std::string I18n::format(const char *key, double a0) {
    return safeFormat(get(key), {{FormatKind::Real, nullptr, 0, a0}});
}

const char *I18n::currentCode() {
    return s_code;
}

// Detect the OS user's UI language (Windows): map the LANGID to one of
// our language files, then verify the file actually exists by loading
// it - if the mapped candidate has no file, fall back to English.
const char *I18n::detectSystemLang() {
#if defined(_WIN32)
    // Use the full locale name so every shipped language is considered, not
    // only the old hard-coded English/Chinese cases. Match language and,
    // when available, region (pt-BR); then fall back to the language prefix.
    wchar_t localeName[LOCALE_NAME_MAX_LENGTH] = {};
    if (GetUserDefaultLocaleName(localeName, LOCALE_NAME_MAX_LENGTH) > 0) {
        std::string locale;
        const int n = WideCharToMultiByte(CP_UTF8, 0, localeName, -1,
                                          nullptr, 0, nullptr, nullptr);
        if (n > 0) {
            locale.assign(static_cast<size_t>(n - 1), '\0');
            for (char &c : locale) c = static_cast<char>(tolower((unsigned char)c));
        }
        const std::vector<LangInfo> languages = scanLanguages();
        std::string prefix;
        const size_t dash = locale.find('-');
        if (dash != std::string::npos) prefix = locale.substr(0, dash);

        std::string exact;
        for (const LangInfo &info : languages) {
            std::string code = info.code;
            for (char &c : code) c = static_cast<char>(tolower((unsigned char)c));
            if (code == locale) { exact = info.code; break; }
            if (!prefix.empty() && code == prefix) exact = info.code;
        }
        // Chinese region semantics matter: TW/HK/MO use the traditional
        // catalog, while SG and other regions use simplified.
        if (exact.empty() && prefix == "zh") {
            exact = (locale.find("tw") != std::string::npos ||
                     locale.find("hk") != std::string::npos ||
                     locale.find("mo") != std::string::npos) ? "zh-TW" : "zh-CN";
        }
        // For other languages prefer a regional match (pt-BR) over a prefix
        // match if both exist.
        if (exact.empty() && dash != std::string::npos) {
            for (const LangInfo &info : languages) {
                std::string code = info.code;
                for (char &c : code) c = static_cast<char>(tolower((unsigned char)c));
                if (code.rfind(prefix + "-", 0) == 0) { exact = info.code; break; }
            }
        }
        if (!exact.empty() && load(exact.c_str())) return currentCode();
    }

    // Legacy LANGID fallback for systems without the locale-name API.
    const LANGID id = GetUserDefaultUILanguage();
    const char *candidate = ((id & 0xFF) == LANG_CHINESE)
        ? ((id == 0x0404 || id == 0x0C04 || id == 0x1404) ? "zh-TW" : "zh-CN")
        : "en";
    if (load(candidate)) return candidate;
#endif
    load("en");
    return "en";
}

const char *I18n::getOr(const char *key, const char *fallback) {
    if (!key) return fallback ? fallback : "";
    for (int i = 0; i < s_count; ++i) {
        if (s_entries[i].key == key)
            return s_entries[i].value.c_str();
    }
    return fallback ? fallback : "";
}

void I18n::clear() {
    for (int i = 0; i < s_count; ++i) {
        s_entries[i].key.clear();
        s_entries[i].value.clear();
    }
    s_count = 0;
    s_code[0] = 0;
}

const char *I18n::strerrorLocalized(int errn) {
    char key[32];
    snprintf(key, sizeof(key), "errno.%d", errn);
    const char *v = get(key);
    // Only accept a real localized value (not the key echoed back for a
    // missing key), otherwise fall back to the OS text.
    if (v != key && v && *v) return v;
    // Fallback: strerror() returns text in the local ANSI codepage, but
    // every dialog string in Pecia is UTF-8 - feeding the ANSI bytes in
    // directly shows mojibake on a Chinese Windows. Convert first.
    static std::string s_utf8;
    const char *raw = strerror(errn);
    s_utf8.clear();
#if defined(_WIN32)
    wchar_t wbuf[512];
    const int wn = MultiByteToWideChar(CP_ACP, 0, raw, -1, wbuf, 512);
    if (wn > 0) {
        const int need = WideCharToMultiByte(CP_UTF8, 0, wbuf, wn,
                                             nullptr, 0, nullptr, nullptr);
        if (need > 0) {
            s_utf8.resize((size_t)need);
            WideCharToMultiByte(CP_UTF8, 0, wbuf, wn, &s_utf8[0], need,
                                nullptr, nullptr);
        }
    } else {
        s_utf8 = raw;
    }
#else
    s_utf8 = raw;
#endif
    return s_utf8.c_str();
}

// Scan lang/ directory and return all language codes and display names.
std::vector<I18n::LangInfo> I18n::scanLanguages() {
    std::vector<LangInfo> languages;
    std::string dir = pathutil::exeDir();
    if (dir.empty()) return languages;

    char pattern[FL_PATH_MAX];
    snprintf(pattern, sizeof(pattern), "%s/lang/*.ini", dir.c_str());

    wchar_t wPattern[FL_PATH_MAX];
    int len = MultiByteToWideChar(CP_UTF8, 0, pattern, -1, wPattern, FL_PATH_MAX);
    if (len <= 0) return languages;

    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(wPattern, &fd);
    if (hFind == INVALID_HANDLE_VALUE) return languages;

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;

        // Never use an uninitialized fixed-size buffer: query the exact
        // UTF-8 length and skip a filename that cannot be represented.
        const int nameLen = WideCharToMultiByte(
            CP_UTF8, 0, fd.cFileName, -1, nullptr, 0, nullptr, nullptr);
        if (nameLen <= 1) continue;
        std::string fileName(static_cast<size_t>(nameLen - 1), '\0');
        const int written = WideCharToMultiByte(
            CP_UTF8, 0, fd.cFileName, -1, fileName.data(), nameLen,
            nullptr, nullptr);
        if (written != nameLen || fileName.empty()) continue;

        // Extract stem (remove .ini extension)
        const size_t dotPos = fileName.find_last_of('.');
        if (dotPos != std::string::npos) fileName.resize(dotPos);
        if (fileName.empty()) continue;

        // Read the display name from the file (name = line)
        const std::string filePath = dir + "/lang/" + fileName + ".ini";
        FILE *fp = fl_fopen(filePath.c_str(), "r");
        char displayName[256] = "";
        if (fp) {
            char line[512];
            while (fgets(line, sizeof(line), fp)) {
                if (strncmp(line, "name =", 6) == 0) {
                    char *val = line + 6;
                    while (*val == ' ' || *val == '\t') ++val;
                    // Trim newline
                    char *nl = strchr(val, '\n');
                    if (nl) *nl = '\0';
                    fl_strlcpy(displayName, val, sizeof(displayName));
                    break;
                }
            }
            fclose(fp);
        }

        // If no name found, use the code itself
        if (!displayName[0]) {
            fl_strlcpy(displayName, fileName.c_str(), sizeof(displayName));
        }

        languages.push_back({fileName, displayName});
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
    return languages;
}
