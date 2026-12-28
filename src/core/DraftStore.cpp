#include "core/DraftStore.h"

#include "core/PathUtils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <system_error>
#include <utility>

#ifndef NOMINMAX
#define NOMINMAX
#endif

namespace pecia {
namespace {

constexpr std::size_t kHeaderSize = 48;
constexpr unsigned char kMagic[8] = {'P', 'E', 'C', 'I', 'A', 'D', '0', '1'};

std::atomic<unsigned long long> g_saveSeq{0};

bool validId(const std::string &id)
{
    if (id.empty()) return false;
    for (unsigned char c : id) {
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    return true;
}

bool validEncoding(Encoding encoding)
{
    switch (encoding) {
    case Encoding::UTF8:
    case Encoding::UTF8_BOM:
    case Encoding::UTF16_LE:
    case Encoding::UTF16_BE:
    case Encoding::ANSI:
    case Encoding::GB18030:
        return true;
    }
    return false;
}

bool validEol(EOL eol)
{
    switch (eol) {
    case EOL::CRLF:
    case EOL::LF:
    case EOL::CR:
        return true;
    }
    return false;
}

bool validUtf8(const std::string &text)
{
    if (text.empty()) return true;
    const int size = static_cast<int>(text.size());
    if (static_cast<std::size_t>(size) != text.size()) return false;
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size,
                               nullptr, 0) > 0;
}

void put16(std::array<unsigned char, kHeaderSize> &header, std::size_t offset,
           std::uint16_t value)
{
    header[offset] = static_cast<unsigned char>(value & 0xFFu);
    header[offset + 1] = static_cast<unsigned char>((value >> 8) & 0xFFu);
}

void put64(std::array<unsigned char, kHeaderSize> &header, std::size_t offset,
           std::uint64_t value)
{
    for (int i = 0; i < 8; ++i)
        header[offset + i] = static_cast<unsigned char>((value >> (i * 8)) & 0xFFu);
}

std::uint16_t get16(const std::array<unsigned char, kHeaderSize> &header,
                    std::size_t offset)
{
    return static_cast<std::uint16_t>(header[offset]) |
           (static_cast<std::uint16_t>(header[offset + 1]) << 8);
}

std::uint64_t get64(const std::array<unsigned char, kHeaderSize> &header,
                    std::size_t offset)
{
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
        value |= static_cast<std::uint64_t>(header[offset + i]) << (i * 8);
    return value;
}

std::uint64_t fileTimeValue(const FILETIME &time)
{
    return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) |
           static_cast<std::uint64_t>(time.dwLowDateTime);
}

bool writeBytes(HANDLE file, const char *data, std::size_t size)
{
    std::size_t offset = 0;
    while (offset < size) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<std::size_t>(size - offset, 1u << 20));
        DWORD written = 0;
        if (!WriteFile(file, data + offset, chunk, &written, nullptr) ||
            written != chunk)
            return false;
        offset += written;
    }
    return true;
}

bool readBytes(HANDLE file, char *data, std::size_t size)
{
    std::size_t offset = 0;
    while (offset < size) {
        const DWORD chunk = static_cast<DWORD>(
            std::min<std::size_t>(size - offset, 1u << 20));
        DWORD read = 0;
        if (!ReadFile(file, data + offset, chunk, &read, nullptr) || read != chunk)
            return false;
        offset += read;
    }
    return true;
}

}  // namespace

DraftStore::DraftStore(std::filesystem::path root) : m_root(std::move(root)) {}

std::filesystem::path DraftStore::systemRoot()
{
    return pathutil::exeDirPath() / "temp" / "pecia-drafts";
}

const std::filesystem::path &DraftStore::root() const { return m_root; }

std::string DraftStore::newId()
{
    std::random_device random;
    const std::uint64_t value =
        (static_cast<std::uint64_t>(random()) << 32) ^
        static_cast<std::uint64_t>(random());
    char buffer[17];
    std::snprintf(buffer, sizeof(buffer), "%016llx",
                  static_cast<unsigned long long>(value));
    return buffer;
}

bool DraftStore::cleanupTemporaryArtifacts()
{
    bool ok = true;
    std::error_code error;
    std::filesystem::directory_iterator it(m_root, error), end;
    if (error) return false;
    for (; it != end; it.increment(error)) {
        if (error) { ok = false; break; }
        std::error_code typeError;
        if (!it->is_regular_file(typeError)) continue;
        const std::filesystem::path file = it->path();
        const std::string name = file.filename().string();
        const size_t marker = name.find(".draft.tmp.");
        if (marker == std::string::npos) continue;
        const size_t pidStart = name.find_last_of('.');
        if (pidStart <= marker + 11 || pidStart >= name.size()) continue;
        const std::string pidText = name.substr(marker + 11, pidStart - (marker + 11));
        if (pidText.empty() || pidText.size() > 10 ||
            pidText.find_first_not_of("0123456789") != std::string::npos) continue;
        const std::uint64_t pid = std::stoull(pidText);
        if (ownerAlive(pid, 0)) continue;
        std::error_code removeError;
        std::filesystem::remove(file, removeError);
        if (removeError) ok = false;
    }
    return ok;
}

std::uint64_t DraftStore::currentProcessCreationTime()
{
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                 GetCurrentProcessId());
    if (!process) return 0;
    FILETIME created{}, exited{}, kernel{}, user{};
    const BOOL ok = GetProcessTimes(process, &created, &exited, &kernel, &user);
    CloseHandle(process);
    return ok ? fileTimeValue(created) : 0;
}

bool DraftStore::save(const DraftRecord &record)
{
    if (!validId(record.id) || !validEncoding(record.encoding) ||
        !validEol(record.eol) ||
        record.text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        !validUtf8(record.text))
        return false;

    std::error_code error;
    std::filesystem::create_directories(m_root, error);
    if (error) return false;

    std::array<unsigned char, kHeaderSize> header{};
    std::memcpy(header.data(), kMagic, sizeof(kMagic));
    put16(header, 8, static_cast<std::uint16_t>(kHeaderSize));
    header[10] = static_cast<unsigned char>(record.encoding);
    header[11] = static_cast<unsigned char>(record.eol);
    put64(header, 16, static_cast<std::uint64_t>(record.text.size()));
    put64(header, 24, record.ownerPid);
    put64(header, 32, record.ownerCreatedTime);

    const std::filesystem::path target = m_root / (record.id + ".draft");
    const std::filesystem::path staging = m_root /
        (record.id + ".draft.tmp." + std::to_string(GetCurrentProcessId()) + "." +
         std::to_string(g_saveSeq.fetch_add(1)));
    HANDLE file = CreateFileW(staging.wstring().c_str(), GENERIC_WRITE, 0, nullptr,
                              CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;

    bool ok = writeBytes(file, reinterpret_cast<const char *>(header.data()),
                         header.size()) &&
              writeBytes(file, record.text.data(), record.text.size()) &&
              FlushFileBuffers(file);
    if (!CloseHandle(file)) ok = false;
    if (ok && !MoveFileExW(staging.wstring().c_str(), target.wstring().c_str(),
                           MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        ok = false;
    if (!ok) DeleteFileW(staging.wstring().c_str());
    return ok;
}

bool DraftStore::load(const std::filesystem::path &file, DraftRecord &out)
{
    out = DraftRecord{};
    HANDLE handle = CreateFileW(file.wstring().c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(handle, &fileSize) || fileSize.QuadPart <
        static_cast<LONGLONG>(kHeaderSize)) {
        CloseHandle(handle);
        return false;
    }

    std::array<unsigned char, kHeaderSize> header{};
    bool ok = readBytes(handle, reinterpret_cast<char *>(header.data()), header.size());
    if (!ok || std::memcmp(header.data(), kMagic, sizeof(kMagic)) != 0 ||
        get16(header, 8) != kHeaderSize || !validEncoding(
            static_cast<Encoding>(header[10])) || !validEol(
            static_cast<EOL>(header[11]))) {
        CloseHandle(handle);
        return false;
    }

    const std::uint64_t textLength = get64(header, 16);
    const std::uint64_t available = static_cast<std::uint64_t>(
        fileSize.QuadPart - static_cast<LONGLONG>(kHeaderSize));
    if (textLength > static_cast<std::uint64_t>(
                        std::numeric_limits<std::size_t>::max()) ||
        textLength != available ||
        textLength > static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
        CloseHandle(handle);
        return false;
    }

    std::string text(static_cast<std::size_t>(textLength), '\0');
    ok = readBytes(handle, text.data(), text.size()) && validUtf8(text);
    CloseHandle(handle);
    if (!ok) return false;

    const std::string id = file.stem().string();
    if (!validId(id)) return false;
    out.id = id;
    out.text = std::move(text);
    out.encoding = static_cast<Encoding>(header[10]);
    out.eol = static_cast<EOL>(header[11]);
    out.ownerPid = get64(header, 24);
    out.ownerCreatedTime = get64(header, 32);
    return true;
}

bool DraftStore::remove(const std::string &id)
{
    if (!validId(id)) return false;
    const std::filesystem::path target = m_root / (id + ".draft");
    if (DeleteFileW(target.wstring().c_str())) return true;
    const DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

std::vector<std::filesystem::path> DraftStore::scan() const
{
    std::vector<std::filesystem::path> files;
    std::error_code error;
    std::filesystem::directory_iterator it(m_root, error), end;
    if (error) return files;
    for (; it != end; it.increment(error)) {
        if (error) break;
        std::error_code typeError;
        if (it->is_regular_file(typeError) && it->path().extension() == ".draft")
            files.push_back(it->path());
    }
    std::sort(files.begin(), files.end(), [](const auto &left, const auto &right) {
        return left.filename().string() < right.filename().string();
    });
    return files;
}

bool DraftStore::ownerAlive(std::uint64_t pid, std::uint64_t createdTime) const
{
    if (pid == 0 || pid > std::numeric_limits<DWORD>::max()) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                 static_cast<DWORD>(pid));
    if (!process) return GetLastError() == ERROR_ACCESS_DENIED;
    if (createdTime == 0) {
        // V-34: GetProcessTimes failed when the draft was written (or the
        // header has no creation time). Still check whether the process has
        // exited instead of treating any openable handle as alive.
        FILETIME created{}, exited{}, kernel{}, user{};
        const BOOL gotTimes = GetProcessTimes(process, &created, &exited, &kernel, &user);
        DWORD exitCode = STILL_ACTIVE;
        const BOOL gotExit = GetExitCodeProcess(process, &exitCode);
        CloseHandle(process);
        if (gotTimes && (exited.dwLowDateTime || exited.dwHighDateTime)) return false;
        if (gotExit && exitCode != STILL_ACTIVE) return false;
        return true;
    }
    FILETIME created{}, exited{}, kernel{}, user{};
    const BOOL ok = GetProcessTimes(process, &created, &exited, &kernel, &user);
    CloseHandle(process);
    if (!ok) return true;
    if (exited.dwLowDateTime || exited.dwHighDateTime) return false;
    return fileTimeValue(created) == createdTime;
}

}  // namespace pecia
