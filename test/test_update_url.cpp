#include "test/test_assert.h"
#include "core/UpdateUrl.h"

#include <cstdio>
#include <string>

int main()
{
    using pecia_update::resolveRedirect;
    const std::string base =
        "https://update.example.test:8443/dir/manifest.json?old=1";

    CHECK(resolveRedirect(base, "release/package.zip") ==
          "https://update.example.test:8443/dir/release/package.zip");
    CHECK(resolveRedirect(base, "/packages/a.zip") ==
          "https://update.example.test:8443/packages/a.zip");
    CHECK(resolveRedirect(base, "../a.zip") ==
          "https://update.example.test:8443/a.zip");
    CHECK(resolveRedirect(base, "/a/../b.zip") ==
          "https://update.example.test:8443/b.zip");
    CHECK(resolveRedirect(base, "//cdn.example.test/x.zip") ==
          "https://cdn.example.test/x.zip");
    CHECK(resolveRedirect(base, "http://other.test/x.zip") ==
          "http://other.test/x.zip");
    CHECK(resolveRedirect("http://update.test/dir/m.json", "rel.zip?x=1#frag") ==
          "http://update.test/dir/rel.zip?x=1#frag");
    CHECK(resolveRedirect(base, "?download=1") ==
          "https://update.example.test:8443/dir/manifest.json?download=1");
    CHECK(resolveRedirect("https://update.test", "?download=1") ==
          "https://update.test/?download=1");
    CHECK(resolveRedirect(base, "HTTPS://cdn.example.test/x.zip") ==
          "HTTPS://cdn.example.test/x.zip");

    std::string host, path;
    bool tls = false;
    int port = 80;
    CHECK(pecia_update::splitHttpUrl("https://update.test/dir/m.json",
                                      host, path, tls, port));
    CHECK(tls);
    CHECK(port == 443);
    CHECK(host == "update.test");
    CHECK(path == "/dir/m.json");
    port = 8443;
    CHECK(pecia_update::splitHttpUrl("http://cdn.test/x.zip",
                                      host, path, tls, port));
    CHECK(!tls);
    CHECK(port == 80);  // must not inherit the previous HTTPS hop's port
    port = 443;
    CHECK(pecia_update::splitHttpUrl("http://cdn.test:443/x.zip",
                                      host, path, tls, port));
    CHECK(port == 443);  // an explicitly typed non-default port survives
    port = 80;
    CHECK(pecia_update::splitHttpUrl("https://cdn.test:8443/x.zip",
                                      host, path, tls, port));
    CHECK(tls);
    CHECK(port == 8443);
    CHECK(pecia_update::splitHttpUrl("HTTPS://cdn.test/x.zip?next=/a/b",
                                      host, path, tls, port));
    CHECK(tls);
    CHECK(port == 443);
    CHECK(host == "cdn.test");
    CHECK(path == "/x.zip?next=/a/b");
    CHECK(pecia_update::splitHttpUrl("https://cdn.test?x=1", host, path, tls, port));
    CHECK(path == "/?x=1");
    CHECK(!pecia_update::splitHttpUrl("https:///x.zip", host, path, tls, port));
    // V-43: strict scheme/authority/port validation.
    CHECK(!pecia_update::splitHttpUrl("ftp://cdn.test/x.zip", host, path, tls, port));
    CHECK(!pecia_update::splitHttpUrl("cdn.test/x.zip", host, path, tls, port));
    CHECK(!pecia_update::splitHttpUrl("https://cdn.test:99999/x.zip", host, path, tls, port));
    CHECK(!pecia_update::splitHttpUrl("https://cdn.test:abc/x.zip", host, path, tls, port));
    CHECK(!pecia_update::splitHttpUrl("https://cdn.test:/x.zip", host, path, tls, port));
    CHECK(!pecia_update::splitHttpUrl("https://::1/x.zip", host, path, tls, port));
    CHECK(pecia_update::splitHttpUrl("https://[::1]:8443/x.zip", host, path, tls, port));
    CHECK(tls);
    CHECK(port == 8443);
    CHECK(host == "::1");
    CHECK(path == "/x.zip");
    CHECK(pecia_update::splitHttpUrl("https://[::1]/x.zip", host, path, tls, port));
    CHECK(host == "::1");
    CHECK(port == 443);
    CHECK(path == "/x.zip");

    // Version parsing must clamp instead of overflowing a signed int. A long
    // digit run is attacker-controlled via the update manifest.
    int maj = 0, min = 0, pat = 0;
    pecia_update::parseVersionSafe("1.2.3", maj, min, pat);
    CHECK(maj == 1 && min == 2 && pat == 3);
    pecia_update::parseVersionSafe("v2.10", maj, min, pat);
    CHECK(maj == 2 && min == 10 && pat == 0);
    pecia_update::parseVersionSafe("1", maj, min, pat);
    CHECK(maj == 1 && min == 0 && pat == 0);
    // 30 digits would wrap int many times; clamp to INT32_MAX, no UB.
    pecia_update::parseVersionSafe(
        "999999999999999999999999999999.1.2", maj, min, pat);
    CHECK(maj == 0x7fffffff && min == 1 && pat == 2);
    // Overflow in a later component is clamped independently.
    pecia_update::parseVersionSafe(
        "1.999999999999999999999999999999.3", maj, min, pat);
    CHECK(maj == 1 && min == 0x7fffffff && pat == 3);
    // Non-numeric input stays zero (historical behaviour preserved).
    pecia_update::parseVersionSafe("abc.x.y", maj, min, pat);
    CHECK(maj == 0 && min == 0 && pat == 0);

    const int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n", test::checkCount(), fails);
    return fails ? 1 : 0;
}
