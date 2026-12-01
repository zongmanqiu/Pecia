#include "test_assert.h"
#include "core/DraftStore.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace fs = std::filesystem;

static std::string readAll(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in),
                       std::istreambuf_iterator<char>());
}

static void writeAll(const fs::path &path, const std::string &bytes)
{
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

static void putByte(const fs::path &path, size_t offset, unsigned char value)
{
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    file.seekp(static_cast<std::streamoff>(offset));
    char byte = static_cast<char>(value);
    file.write(&byte, 1);
}

static std::uint64_t fileTimeValue(const FILETIME &time)
{
    return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) |
           static_cast<std::uint64_t>(time.dwLowDateTime);
}

int main()
{
    const fs::path scratch = fs::temp_directory_path() /
        ("pecia_draft_store_test-" + std::to_string(::GetCurrentProcessId()) +
         "-" + std::to_string(::GetTickCount64()));
    std::error_code ec;
    fs::remove_all(scratch, ec);
    pecia::DraftStore store(scratch);

    const std::uint64_t created = pecia::DraftStore::currentProcessCreationTime();
    CHECK(created != 0);
    const pecia::DraftRecord original{
        "test-id", u8"第一行\nsecond line\n", Encoding::UTF8_BOM, EOL::LF,
        static_cast<std::uint64_t>(::GetCurrentProcessId()), created};
    CHECK(store.save(original));
    CHECK(fs::exists(scratch / "test-id.draft"));

    pecia::DraftRecord restored;
    CHECK(store.load(scratch / "test-id.draft", restored));
    CHECK(restored.id == original.id);
    CHECK(restored.text == original.text);
    CHECK(restored.encoding == original.encoding);
    CHECK(restored.eol == original.eol);
    CHECK(restored.ownerPid == original.ownerPid);
    CHECK(restored.ownerCreatedTime == original.ownerCreatedTime);
    CHECK(store.ownerAlive(original.ownerPid, original.ownerCreatedTime));
    CHECK(!store.ownerAlive(0xFFFFFFFFu, 0));
    CHECK(store.ownerAlive(original.ownerPid, 0));

    wchar_t command[MAX_PATH] = L"cmd.exe";
    GetEnvironmentVariableW(L"COMSPEC", command, MAX_PATH);
    std::wstring commandLine = L"\"" + std::wstring(command) + L"\" /c exit 0";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION child{};
    CHECK(CreateProcessW(command, commandLine.data(), nullptr, nullptr, FALSE, 0,
                         nullptr, nullptr, &startup, &child) != 0);
    if (child.hProcess) {
        CHECK(WaitForSingleObject(child.hProcess, INFINITE) == WAIT_OBJECT_0);
        FILETIME childCreated{}, childExited{}, kernel{}, user{};
        CHECK(GetProcessTimes(child.hProcess, &childCreated, &childExited,
                              &kernel, &user) != 0);
        CHECK(fileTimeValue(childExited) != 0);
        CHECK(!store.ownerAlive(child.dwProcessId, fileTimeValue(childCreated)));
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
    }

    CHECK(!store.save(pecia::DraftRecord{"../escape", "bad"}));
    CHECK(!store.save(pecia::DraftRecord{"", "bad"}));
    CHECK(!store.save(pecia::DraftRecord{"a/b", "bad"}));
    CHECK(!store.save(pecia::DraftRecord{"a.b", "bad"}));
    CHECK(!store.remove("../escape"));
    CHECK(!store.remove(""));

    const std::string id = pecia::DraftStore::newId();
    CHECK(id.size() == 16);
    for (char c : id)
        CHECK((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));

    const fs::path valid = scratch / "test-id.draft";
    const std::string validBytes = readAll(valid);
    writeAll(scratch / "broken.draft", "not a draft");
    pecia::DraftRecord ignored;
    CHECK(!store.load(scratch / "broken.draft", ignored));
    CHECK(fs::exists(scratch / "broken.draft"));

    writeAll(scratch / "short.draft", validBytes.substr(0, validBytes.size() - 1));
    CHECK(!store.load(scratch / "short.draft", ignored));
    writeAll(scratch / "long.draft", validBytes + "x");
    CHECK(!store.load(scratch / "long.draft", ignored));

    writeAll(scratch / "bad-header.draft", validBytes);
    putByte(scratch / "bad-header.draft", 8, 47);
    CHECK(!store.load(scratch / "bad-header.draft", ignored));
    writeAll(scratch / "bad-encoding.draft", validBytes);
    putByte(scratch / "bad-encoding.draft", 10, 0xFF);
    CHECK(!store.load(scratch / "bad-encoding.draft", ignored));
    writeAll(scratch / "bad-eol.draft", validBytes);
    putByte(scratch / "bad-eol.draft", 11, 0xFF);
    CHECK(!store.load(scratch / "bad-eol.draft", ignored));
    writeAll(scratch / "bad-utf8.draft", validBytes);
    putByte(scratch / "bad-utf8.draft", 48, 0xFF);
    CHECK(!store.load(scratch / "bad-utf8.draft", ignored));

    writeAll(scratch / "b.draft", validBytes);
    writeAll(scratch / "a.draft", validBytes);
    writeAll(scratch / "ignored.tmp", validBytes);
    const std::vector<fs::path> scanned = store.scan();
    CHECK(scanned.size() == 10);
    if (scanned.size() == 10) {
        CHECK(scanned.front().filename() == "a.draft");
        CHECK(scanned.back().filename() == "test-id.draft");
    }

    const std::string beforeReadonly = readAll(valid);
    SetFileAttributesW(valid.wstring().c_str(), FILE_ATTRIBUTE_READONLY);
    CHECK(!store.save(pecia::DraftRecord{"test-id", "replacement"}));
    CHECK(readAll(valid) == beforeReadonly);
    SetFileAttributesW(valid.wstring().c_str(), FILE_ATTRIBUTE_NORMAL);

    HANDLE locked = CreateFileW(valid.wstring().c_str(), GENERIC_READ,
                                FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(locked != INVALID_HANDLE_VALUE);
    if (locked != INVALID_HANDLE_VALUE) {
        CHECK(!store.save(pecia::DraftRecord{"test-id", "locked replacement"}));
        CHECK(readAll(valid) == beforeReadonly);
        CloseHandle(locked);
    }
    bool stagingLeft = false;
    if (fs::exists(scratch)) {
        for (const auto &entry : fs::directory_iterator(scratch)) {
            if (entry.path().filename().string().find(".tmp.") != std::string::npos)
                stagingLeft = true;
        }
    }
    CHECK(!stagingLeft);

    const fs::path deadStaging =
        scratch / "x.draft.tmp.999999999.1";
    const fs::path liveStaging = scratch /
        ("y.draft.tmp." + std::to_string(::GetCurrentProcessId()) + ".1");
    writeAll(deadStaging, "dead staging");
    writeAll(liveStaging, "live staging");
    CHECK(store.cleanupTemporaryArtifacts());
    CHECK(!fs::exists(deadStaging));
    CHECK(fs::exists(liveStaging));
    DeleteFileW(liveStaging.wstring().c_str());

    CHECK(store.remove(original.id));
    CHECK(!fs::exists(valid));
    CHECK(store.remove(original.id));
    fs::remove_all(scratch, ec);
    const int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n", test::checkCount(), fails);
    return fails ? 1 : 0;
}
