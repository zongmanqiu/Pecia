// test_ai_chat_log.cpp - AI 对话历史落盘格式（AIChat/AiChatLog.h）。
//
// 守的是"历史文件"的往返契约：serialize → parse 必须还原（多行内容、内部
// 空行、时间戳）；解析必须容错（BOM、手工编辑、半截写入、未知标记行）——
// 历史文件坏了不能毁掉整份记录，这是 recent file.ini 一脉的哲学。

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "AIChat/AiChatLog.h"
#include "test/test_assert.h"

namespace {

bool blankOf(const std::vector<ai_chat_log::Entry> &v) { return v.empty(); }

void test_roundtrip() {
    std::string file;
    file += ai_chat_log::serializeTurn("user", "2026-10-31 12:00:00", "你好");
    file += ai_chat_log::serializeTurn("assistant", "2026-10-31 12:00:05",
                                       "第一行\n第二行\n\n第三行");
    file += ai_chat_log::serializeTurn("user", "", "no timestamp");

    auto v = ai_chat_log::parseChatLog(file);
    CHECK_EQ(v.size(), 3);

    CHECK(v[0].role == "user");
    CHECK(v[0].time == "2026-10-31 12:00:00");
    CHECK(v[0].content == "你好");

    CHECK(v[1].role == "assistant");
    // 内部空行必须原样保留（用户消息里的空段落），仅块间分隔被剥掉
    CHECK(v[1].content == "第一行\n第二行\n\n第三行");

    CHECK(v[2].role == "user");
    CHECK(v[2].time.empty());
    CHECK(v[2].content == "no timestamp");
}

void test_exact_roundtrip() {
    const char *cases[] = {
        "hello", "hello\n", "hello\n\n", "hello\n\n\n", "\nhello",
        "hello\r\n\r\n", "", "\n", "first\n\nsecond",
        "[assistant 2026-01-02 03:04:05]\nbody\n"
    };
    for (const char *text : cases) {
        const std::string file = ai_chat_log::serializeTurn("user", "t", text);
        const auto v = ai_chat_log::parseChatLog(file);
        CHECK_EQ(v.size(), (size_t)1);
        if (v.size() == 1) {
            CHECK(v[0].role == "user");
            CHECK(v[0].time == "t");
            CHECK(v[0].content == text);
        }
    }
}

void test_truncated_tail_recovery() {
    std::string file;
    for (int i = 0; i < 4; ++i)
        file += ai_chat_log::serializeTurn("user", "", "payload" + std::to_string(i));
    file += ai_chat_log::serializeTurn("user", "", "half-written");
    file.resize(file.size() - 5);
    auto v = ai_chat_log::parseChatLog(file);
    CHECK_EQ(v.size(), (size_t)4);
    for (int i = 0; i < 4 && i < (int)v.size(); ++i)
        CHECK(v[i].content == "payload" + std::to_string(i));
}

void test_role_marker_lines_inside_content_roundtrip() {
    const std::string content =
        "before\n[assistant 2026-01-02 03:04:05]\n"
        "[user]\n\\[assistant]\nafter";
    const std::string file = ai_chat_log::serializeTurn("user", "t", content);
    auto v = ai_chat_log::parseChatLog(file);
    CHECK_EQ(v.size(), 1);
    if (v.size() == 1) {
        CHECK(v[0].role == "user");
        CHECK(v[0].time == "t");
        CHECK(v[0].content == content);
    }
}

void test_multiline_and_internal_blank_lines() {
    std::string file = ai_chat_log::serializeTurn(
        "user", "t", "段落一\n\n段落二\n\n\n段落三");
    auto v = ai_chat_log::parseChatLog(file);
    CHECK_EQ(v.size(), 1);
    CHECK(v[0].content == "段落一\n\n段落二\n\n\n段落三");
}

void test_bom_and_empty_file() {
    CHECK(blankOf(ai_chat_log::parseChatLog("")));
    CHECK(blankOf(ai_chat_log::parseChatLog("\xEF\xBB\xBF")));
    CHECK(blankOf(ai_chat_log::parseChatLog("\xEF\xBB\xBF[user]\n\n")));
    // BOM 后的正常内容照常解析
    std::string file = "\xEF\xBB\xBF" + ai_chat_log::serializeTurn("user", "", "hi");
    auto v = ai_chat_log::parseChatLog(file);
    CHECK_EQ(v.size(), 1);
    CHECK(v[0].content == "hi");
}

void test_tolerates_hand_edits() {
    // 半截写入（最后一块没有收尾空行）：能恢复出已写入的内容
    std::string file = ai_chat_log::serializeTurn("user", "", "完整的一条") +
                       "[assistant 2026-01-02 03:04:05]\n写了一半";
    auto v = ai_chat_log::parseChatLog(file);
    CHECK_EQ(v.size(), 2);
    CHECK(v[1].role == "assistant");
    CHECK(v[1].time == "2026-01-02 03:04:05");
    CHECK(v[1].content == "写了一半");

    // 未知标记行：按内容处理，不毁掉当前条目
    std::string file2 = ai_chat_log::serializeTurn("user", "", "正文\n[system]\n仍算正文");
    auto v2 = ai_chat_log::parseChatLog(file2);
    CHECK_EQ(v2.size(), 1);
    CHECK(v2[0].content == "正文\n[system]\n仍算正文");

    // 空条目（标记后没有内容）被跳过
    std::string file3 = "[user]\n\n[assistant]\nok\n";
    auto v3 = ai_chat_log::parseChatLog(file3);
    CHECK_EQ(v3.size(), 1);
    CHECK(v3[0].role == "assistant");
    CHECK(v3[0].content == "ok");
}

void test_timestamp_formats() {
    // 无时间戳的标记（旧格式/手写）照常解析
    auto v = ai_chat_log::parseChatLog("[user]\nabc\n");
    CHECK_EQ(v.size(), 1);
    CHECK(v[0].time.empty());
    CHECK(v[0].content == "abc");

    // 角色与时间戳之间以第一个空格分隔；时间戳本身含空格
    auto v2 = ai_chat_log::parseChatLog("[assistant 2026-01-02 03:04:05]\nX\n");
    CHECK_EQ(v2.size(), 1);
    CHECK(v2[0].role == "assistant");
    CHECK(v2[0].time == "2026-01-02 03:04:05");
}

// 旧名 ai_chat.log.txt → 新名 ai_chat.txt 的一次性迁移：历史必须原样搬过去，
// 新名已存在时绝不覆盖（两个进程同时启动时后到者不能把已有历史盖掉），
// 没有旧文件时不凭空造文件。
void test_history_truncation_notice() {
    CHECK_EQ(ai_chat_log::recentHistoryStart(0, 50), (size_t)0);
    CHECK_EQ(ai_chat_log::recentHistoryStart(50, 50), (size_t)0);
    CHECK_EQ(ai_chat_log::recentHistoryStart(51, 50), (size_t)1);
    CHECK_EQ(ai_chat_log::recentHistoryStart(101, 100), (size_t)1);
    // A 100-turn setting means 200 messages (turns*2). Both the request
    // builder and history replay use this same cap, so 200 entries are kept
    // in full - no "visible 100 / requested 200" split.
    CHECK_EQ(ai_chat_log::recentHistoryStart(200, 200), (size_t)0);
    CHECK_EQ(ai_chat_log::recentHistoryStart(201, 200), (size_t)1);

    const std::string base = "system prompt";
    CHECK(ai_chat_log::withHistoryTruncationNotice(base, 0) == base);
    const std::string marked = ai_chat_log::withHistoryTruncationNotice(base, 3);
    CHECK(marked.find("system prompt") == 0);
    CHECK(marked.find("3") != std::string::npos);
    CHECK(marked.find("更早") != std::string::npos);
    CHECK(marked.find("不可用") != std::string::npos);
}

void test_history_omission_accumulates() {
    std::vector<ai_chat_log::Entry> entries(101);
    const size_t loadSkip = ai_chat_log::recentHistoryStart(entries.size(), 100);
    const size_t requestSkip = ai_chat_log::recentHistoryStart(entries.size() - loadSkip, 4);
    CHECK_EQ(loadSkip, (size_t)1);
    CHECK_EQ(requestSkip, (size_t)96);
    CHECK_EQ(loadSkip + requestSkip, (size_t)97);
}

void test_legacy_name_migration() {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) /
        ("pecia_ai_chat_migrate_" + std::to_string(GetCurrentProcessId()) +
         "_" + std::to_string(GetTickCount64()));
    if (ec) { CHECK(false); return; }
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path legacy = dir / "ai_chat.log.txt";
    const fs::path renamed = dir / "ai_chat.txt";
    auto write = [](const fs::path &p, const char *text, bool append) {
        std::ofstream o(p, std::ios::binary | (append ? std::ios::app
                                                     : std::ios::trunc));
        o << text;
    };
    auto read = [](const fs::path &p) {
        std::ifstream i(p, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(i)),
                           std::istreambuf_iterator<char>());
    };

    // 1) 只有旧名 → 改名，内容一个字都不能丢
    write(legacy, "[user]\nhi\n", false);
    CHECK(ai_chat_log::migrateLegacyLogName(dir.wstring()));
    CHECK(fs::exists(renamed));
    CHECK(!fs::exists(legacy));
    CHECK(read(renamed) == "[user]\nhi\n");

    // 2) 两个都在 → 不覆盖新名，仍返回 true（新名优先，旧文件留给用户自己删）
    write(legacy, "[user]\nold\n", false);
    CHECK(ai_chat_log::migrateLegacyLogName(dir.wstring()));
    CHECK(read(renamed) == "[user]\nhi\n");
    CHECK(fs::exists(legacy));

    // 3) 谁都没有 → 返回 true 但不创建文件（首次运行的常态）
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    CHECK(ai_chat_log::migrateLegacyLogName(dir.wstring()));
    CHECK(!fs::exists(renamed));
    CHECK(!fs::exists(legacy));

    fs::remove_all(dir, ec);
}

void test_user_turn_identity() {
    using ai_chat_log::sameUserTurnIdentity;
    CHECK(sameUserTurnIdentity(12, "abc", 12, "abc"));
    CHECK(!sameUserTurnIdentity(12, "abc", 13, "abc")); // later identical question
    CHECK(!sameUserTurnIdentity(12, "abc", 12, "abd")); // edited/reused offset
    CHECK(!sameUserTurnIdentity(-1, "", 0, ""));        // never requested
    CHECK(!sameUserTurnIdentity(12, "abc", 12, "abcd"));
}

void test_reply_after() {
    // A log with two Q&A pairs; fileOffset is the marker byte position from
    // the real parser, so this test exercises the exact offsets ai.get uses.
    const std::string log =
        "[user 2026-01-01 00:00:00]\nfirst question\n\n"
        "[assistant]\nold reply\n\n"
        "[user 2026-01-01 00:00:01]\nsecond question\n\n"
        "[assistant]\nnew reply\n\n";
    const auto entries = ai_chat_log::parseChatLog(log);
    CHECK(entries.size() == 4);

    // Legacy: no `after` -> last assistant reply.
    CHECK(ai_chat_log::replyAfter(entries, -1) == "new reply");

    const long long firstUserOffset = (long long)entries[0].fileOffset;
    const long long secondUserOffset = (long long)entries[2].fileOffset;

    // after the first question -> first reply (NOT the stale latest one).
    CHECK(ai_chat_log::replyAfter(entries, firstUserOffset) == "old reply");
    // after the second question -> second reply.
    CHECK(ai_chat_log::replyAfter(entries, secondUserOffset) == "new reply");
    // after a user turn with no reply yet -> empty (client keeps polling).
    const std::string pending = log +
        "[user 2026-01-01 00:00:02]\nthird question\n\n";
    const auto pendingEntries = ai_chat_log::parseChatLog(pending);
    CHECK(pendingEntries.size() == 5);
    const long long thirdUserOffset = (long long)pendingEntries[4].fileOffset;
    CHECK(ai_chat_log::replyAfter(pendingEntries, thirdUserOffset).empty());
}

} // namespace

int main() {
    test_roundtrip();
    test_exact_roundtrip();
    test_truncated_tail_recovery();
    test_role_marker_lines_inside_content_roundtrip();
    test_multiline_and_internal_blank_lines();
    test_bom_and_empty_file();
    test_tolerates_hand_edits();
    test_timestamp_formats();
    test_history_truncation_notice();
    test_history_omission_accumulates();
    test_legacy_name_migration();
    test_user_turn_identity();
    test_reply_after();

    const int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n", test::checkCount(), fails);
    return fails ? 1 : 0;
}
