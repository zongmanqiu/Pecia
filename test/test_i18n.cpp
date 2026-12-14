// test_i18n.cpp - safe translation formatting and defensive INI loading.
// CMake registration is owned by the main integration agent.
#include "test_assert.h"
#include "core/I18n.h"
#include "core/PathUtils.h"

#include <windows.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static fs::path writeLanguage(const std::string &contents) {
    wchar_t buffer[MAX_PATH];
    const DWORD n = GetTempPathW(MAX_PATH, buffer);
    CHECK(n > 0 && n < MAX_PATH);
    const fs::path root = fs::path(buffer) /
        ("pecia_i18n_test_" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(root / "lang");

    // I18n::load first asks pathutil::exeDir(), which is the test binary's
    // directory, not this scratch root. The test therefore exercises the
    // CWD-relative fallback by making the scratch lang directory current.
    std::ofstream out(root / "lang" / "test.ini", std::ios::binary | std::ios::trunc);
    out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    out.close();
    return root;
}

void test_safe_format() {
    const std::string contents =
        "name = Test\n"
        "two = %s then %s\n"
        "number = done (%lld ms)\n"
        "real = %.2f GB\n"
        "percent = 100%% %s\n"
        "bad_write = before %n after\n"
        "bad_positional = %1$s\n"
        "bad_star = %*s\n";
    const fs::path root = writeLanguage(contents);

    std::error_code ec;
    const fs::path oldCwd = fs::current_path(ec);
    CHECK(!ec);
    fs::current_path(root, ec);
    CHECK(!ec);
    CHECK(I18n::load("test"));

    CHECK(I18n::format("two", "A", "B") == "A then B");
    CHECK(I18n::format("number", std::int64_t(42)) == "done (42 ms)");
    CHECK(I18n::format("real", 1.25) == "1.25 GB");
    CHECK(I18n::format("percent", "ok") == "100% ok");

    // Dangerous entries are rejected at load and fall back to their key;
    // they are never used as printf formats.
    CHECK(std::string(I18n::get("bad_write")) == "bad_write");
    CHECK(std::string(I18n::get("bad_positional")) == "bad_positional");
    CHECK(std::string(I18n::get("bad_star")) == "bad_star");

    // Missing arguments are preserved as ordinary text, not read from
    // nonexistent varargs and not interpreted as a conversion.
    const std::string missing = I18n::format("two", "only-one");
    CHECK(missing.find("only-one") != std::string::npos);
    CHECK(missing.find('%') != std::string::npos);

    fs::current_path(oldCwd, ec);
    fs::remove_all(root, ec);
    I18n::clear();
}

int main() {
    test_safe_format();
    const int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n",
                 test::checkCount(), fails);
    return fails ? 1 : 0;
}
