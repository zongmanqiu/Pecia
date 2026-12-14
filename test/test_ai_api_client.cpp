// test_ai_api_client.cpp - endpoint parsing and JSON escaping contracts.
// No network request is made. CMake registration is owned by the main agent.
#include "test_assert.h"
#include "core/AiApiClient.h"

#include <string>

static void test_explicit_ports() {
    AiEndpointParts p = parseAiEndpoint("http://example.test:443/v1/chat");
    CHECK(p.valid);
    CHECK(!p.useTls);
    CHECK(p.explicitPort);
    CHECK_EQ(p.port, static_cast<unsigned short>(443));
    CHECK(p.host == "example.test");
    CHECK(p.path == "/v1/chat");

    p = parseAiEndpoint("https://example.test:80/v1");
    CHECK(p.valid);
    CHECK(p.useTls);
    CHECK(p.explicitPort);
    CHECK_EQ(p.port, static_cast<unsigned short>(80));

    p = parseAiEndpoint("http://example.test:8080");
    CHECK(p.valid);
    CHECK_EQ(p.port, static_cast<unsigned short>(8080));
    CHECK(p.path == "/");
}

static void test_default_ports_and_ipv6() {
    AiEndpointParts p = parseAiEndpoint("http://example.test/v1");
    CHECK(p.valid);
    CHECK(!p.explicitPort);
    CHECK_EQ(p.port, static_cast<unsigned short>(80));

    p = parseAiEndpoint("https://example.test/v1");
    CHECK(p.valid);
    CHECK(!p.explicitPort);
    CHECK_EQ(p.port, static_cast<unsigned short>(443));

    p = parseAiEndpoint("http://[2001:db8::1]:443/v1");
    CHECK(p.valid);
    CHECK(p.host == "2001:db8::1");
    CHECK_EQ(p.port, static_cast<unsigned short>(443));

    p = parseAiEndpoint("HTTPS://example.test?api=1/2#fragment");
    CHECK(p.valid);
    CHECK(p.useTls);
    CHECK(p.host == "example.test");
    CHECK(p.path == "/?api=1/2");
    p = parseAiEndpoint("HTTP://example.test#frag");
    CHECK(p.valid);
    CHECK(!p.useTls);
    CHECK(p.path == "/");
}

static void test_invalid_endpoints() {
    CHECK(!parseAiEndpoint("example.test/v1").valid);
    CHECK(!parseAiEndpoint("http:///v1").valid);
    CHECK(!parseAiEndpoint("http://example.test:0/v1").valid);
    CHECK(!parseAiEndpoint("http://example.test:65536/v1").valid);
    CHECK(!parseAiEndpoint("http://example.test:not-a-port/v1").valid);
}

static void test_json_escape() {
    CHECK(aiJsonEscape("a\"b\\c\nd") == "a\\\"b\\\\c\\nd");
    CHECK(aiJsonEscape(std::string("\x01", 1)) == "\\u0001");
}

static void test_message_content_extraction() {
    std::string out;
    const std::string ordinary =
        "\r\n\t {\"id\":\"x\",\"choices\":[{\"message\":{"
        "\"role\":\"assistant\",\"content\":\"hello } \\\"x\\\"\\n\""
        "}}]}";
    CHECK(aiExtractMessageContent(ordinary, out));
    CHECK(out == "hello } \"x\"\n");

    const std::string unicode =
        "{\"choices\":[{\"message\":{\"content\":\"\xE4\xB8\xAD "
        "\\u6587 \\uD83D\\uDE00\"}}]}";
    CHECK(aiExtractMessageContent(unicode, out));
    CHECK(out == "\xE4\xB8\xAD \xE6\x96\x87 \xF0\x9F\x98\x80");

    // A STRING value equal to "choices" is not a member name. The old scan
    // jumped to the next ':' after it (usage), returning that object as the
    // choices array and rejecting an otherwise successful response.
    const std::string impostor =
        "{\"model\":\"choices\",\"usage\":{\"prompt_tokens\":3},"
        "\"choices\":[{\"message\":{\"content\":\"REAL\"}}]}";
    CHECK(aiExtractMessageContent(impostor, out));
    CHECK(out == "REAL");

    // A same-named field inside tool_calls must not replace message.content.
    const std::string nested =
        "{\"choices\":[{\"message\":{\"content\":\"ANSWER\","
        "\"tool_calls\":[{\"function\":{\"arguments\":\"{"
        "\\\"content\\\":\\\"WRONG\\\"}\"}}]}}]}";
    CHECK(aiExtractMessageContent(nested, out));
    CHECK(out == "ANSWER");

    CHECK(!aiExtractMessageContent("{\"choices\":[]}", out));
    CHECK(!aiExtractMessageContent("{\"choices\":[{\"message\":{"
                                   "\"content\":\"\\uD800\"}}]}", out));
}

static void test_loopback_and_status_classification() {
    CHECK(aiIsLoopbackHost("localhost"));
    CHECK(aiIsLoopbackHost("127.0.0.1"));
    CHECK(aiIsLoopbackHost("127.0.0.42"));   // any 127.x.x.x
    CHECK(aiIsLoopbackHost("::1"));
    CHECK(aiIsLoopbackHost("[::1]"));
    // Full IPv6 loopback spelling - the old client accepted it while the
    // settings page did not; now one shared authority accepts both.
    CHECK(aiIsLoopbackHost("0:0:0:0:0:0:0:1"));
    CHECK(aiIsLoopbackHost("[0:0:0:0:0:0:0:1]"));
    // Hostnames are case-insensitive; the settings dialog and this client
    // now call the same function, so plain-HTTP warnings and empty-key
    // allowance can never disagree again.
    CHECK(aiIsLoopbackHost("LOCALHOST"));
    CHECK(aiIsLoopbackHost("LocalHost"));
    CHECK(aiIsLoopbackHost("LOCALHOST.LOCALDOMAIN"));
    CHECK(!aiIsLoopbackHost("example.test"));
    CHECK(!aiIsLoopbackHost("127.example.com"));  // not a dotted quad
    CHECK(!aiIsLoopbackHost("localhost.evil.test"));
    // Strict dotted quad: the old client's loose "127." prefix check
    // trusted out-of-range octets and abbreviated forms. Those are not
    // real loopback addresses and must not be granted an empty key.
    CHECK(!aiIsLoopbackHost("127.999.1.1"));   // octet > 255
    CHECK(!aiIsLoopbackHost("127.0.0.256"));   // last octet > 255
    CHECK(!aiIsLoopbackHost("127.1"));         // not four parts
    CHECK(!aiIsLoopbackHost("127.0.0.1.5"));   // five parts

    CHECK(std::string(aiClassifyHttpStatus(401)).find("authentication") != std::string::npos);
    CHECK(std::string(aiClassifyHttpStatus(429)).find("rate limited") != std::string::npos);
    CHECK(std::string(aiClassifyHttpStatus(404)).find("not found") != std::string::npos);
    CHECK(std::string(aiClassifyHttpStatus(503)).find("unavailable") != std::string::npos);
    CHECK(std::string(aiClassifyHttpStatus(200)).find("unexpected") != std::string::npos);
}

int main() {
    test_explicit_ports();
    test_default_ports_and_ipv6();
    test_invalid_endpoints();
    test_json_escape();
    test_message_content_extraction();
    test_loopback_and_status_classification();
    const int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n",
                 test::checkCount(), fails);
    return fails ? 1 : 0;
}
