#pragma once

#include "core/EncodingCore.h"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace pecia {

struct DraftRecord {
    std::string id;
    std::string text;
    Encoding encoding = Encoding::UTF8;
    EOL eol = EOL::CRLF;
    std::uint64_t ownerPid = 0;
    std::uint64_t ownerCreatedTime = 0;
};

class DraftStore {
public:
    explicit DraftStore(std::filesystem::path root);
    static std::filesystem::path systemRoot();
    const std::filesystem::path &root() const;
    static std::string newId();
    static std::uint64_t currentProcessCreationTime();
    bool save(const DraftRecord &record);
    bool load(const std::filesystem::path &file, DraftRecord &out);
    bool remove(const std::string &id);
    std::vector<std::filesystem::path> scan() const;
    // Delete interrupted staging files whose owning process is gone. Finished
    // .draft files are intentionally left for owner-aware recovery.
    bool cleanupTemporaryArtifacts();
    bool ownerAlive(std::uint64_t pid, std::uint64_t createdTime) const;

private:
    std::filesystem::path m_root;
};

}  // namespace pecia
