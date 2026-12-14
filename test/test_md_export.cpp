// test_md_export.cpp - "Open in browser" export must be self-contained.
//
// The preview panel caches remote images as <exe>/temp/ricia_img_%08x.img
// (FNV-1a of the URL, see mdview/container.cpp). localize_remote_images()
// copies those bytes into the preview dir and rewrites <img src> to a local
// relative file, so index.html renders with no network round-trip at all:
// gitee's raw endpoint answers with a 302 to a ~13-minute signed URL on
// raw.giteeusercontent.com, and any network that cannot follow that hop
// shows a broken image even though the in-app preview displays it fine.
//
// Covered: cache hit -> rewrite + copy with the correct extension, cache miss
// -> remote URL kept verbatim, HTML-escaped "&" resolving to the same cache
// file, unknown extension -> kept remote, repeated use of one picture, and the
// extension whitelist that guards "double-click an image -> open with the
// system default program" (is_openable_image_name).
#include "test_assert.h"
#include "mdview/image_export.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace fs = std::filesystem;

static fs::path g_build;
static int g_fetchCount = 0;
static std::atomic<int> g_asyncFetchCount{0};
static std::atomic<bool> g_asyncFetchEntered{false};

// 不再模拟"temp\*.img 缓存"—— 那套缓存已经不存在了：远程图现在直接落在
// 产物目录里、用 URL 原始文件名（见 remote_image_file_name）。测试要做的
// 是在 g_build 里预置一个该名字的文件，模拟"渲染时已下载好"，然后断言
// localize_remote_images 复用它、不触网、也不改名。
static std::shared_ptr<RemoteImageNameAllocator> owned_url_allocator(
    const std::string& url)
{
    auto allocator = std::make_shared<RemoteImageNameAllocator>();
    allocator->assign(url);
    return allocator;
}

static std::string dest_path(const std::string& url)
{
    const std::string name = remote_image_file_name(url);
    return name.empty() ? std::string()
                        : (g_build / name).string();
}

// 不再复刻被测代码的命名算法 —— 那等于把实现抄一遍，改了实现测试就跟着
// 一起错，守不住任何东西。改为按契约断言：输出目录里恰好多出一个指定扩展名
// 的文件，且 HTML 里引用的就是那个文件名。
//
// 命名契约本身（沿用 URL 原名，不用哈希）由 test_export_e2e 断言。
static std::string only_ext_in(const fs::path& dir, const char* ext)
{
    std::string found;
    int n = 0;
    const size_t eLen = std::strlen(ext);
    for (const auto& e : fs::directory_iterator(dir)) {
        const std::string fn = e.path().filename().string();
        if (fn.size() > eLen &&
            fn.compare(fn.size() - eLen, eLen, ext) == 0) {
            found = fn;
            ++n;
        }
    }
    return n == 1 ? found : std::string();
}

static std::string only_png_in(const fs::path& dir)
{
    return only_ext_in(dir, ".png");
}

// 在产物目录里预置一张"渲染时已下载好"的图。必须在 make_build_dir()【之后】
// 调用 —— 后者会 remove_all 整个 g_build，顺序反了预置的文件会被自己删掉。
static void write_cache(const std::string& url, const std::string& bytes)
{
    const std::string p = dest_path(url);
    if (p.empty()) return;
    std::ofstream f(fs::path(p), std::ios::binary);
    f << bytes;
}

static std::string read_all(const fs::path& p)
{
    std::ifstream f(p, std::ios::binary);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static void make_build_dir()
{
    g_fetchCount = 0;
    g_build = fs::temp_directory_path() /
        ("pecia_md_export_test-" + std::to_string(GetCurrentProcessId()));
    fs::remove_all(g_build);
    fs::create_directories(g_build);
    remote_image_cache_setRootForTests((g_build / "remote-cache").string());
}

static std::string page(const std::string& body)
{
    return "<!DOCTYPE html><html><body>" + body + "</body></html>\n";
}

static void test_cache_hit_is_localized()
{
    const std::string url = "https://md-export-test.invalid/pic.png";
    const std::string payload = "FAKE-PNG-BYTES";
    // 先建目录再预置文件：make_build_dir() 会 remove_all，顺序反了缓存会被
    // 自己删掉，测试就成了"缓存未命中"（曾经真的踩过）。
    make_build_dir();
    write_cache(url, payload);

    std::string html = page("<img src=\"" + url + "\" alt=\"p\">");
    localize_remote_images(html, g_build.string(), nullptr, false, nullptr,
                           owned_url_allocator(url));

    std::string local = only_png_in(g_build);
    CHECK(!local.empty());
    CHECK(html.find(local) != std::string::npos);
    CHECK(html.find(url) == std::string::npos);
    CHECK(fs::exists(g_build / local));
    CHECK(read_all(g_build / local) == payload);

    fs::remove_all(g_build);
}

// A cache miss must NOT reach the network on the render path (fetch omitted),
// otherwise every keystroke-triggered re-render would download images.
static void test_cache_miss_keeps_url()
{
    const std::string url = "https://md-export-test.invalid/missing.png";
    make_build_dir();

    std::string html = page("<img src=\"" + url + "\">");
    localize_remote_images(html, g_build.string());

    CHECK(html.find(url) != std::string::npos);
    CHECK(fs::directory_iterator(g_build) == fs::directory_iterator());

    fs::remove_all(g_build);
}

// "Open in browser" path: the snapshot on disk was written while the images
// were still downloading, so a missing cache is fetched on the spot and the
// src is localized after all.
static bool fake_fetch(const std::string& url, const std::string& dest)
{
    ++g_fetchCount;
    if (_strnicmp(url.c_str(), "https://ok.invalid/", 19) != 0) return false;
    std::ofstream f(dest, std::ios::binary);
    f << "FETCHED";
    return true;
}

static void test_fetch_fills_missing_cache()
{
    const std::string url = "https://ok.invalid/late.png";
    make_build_dir();

    std::string html = page("<img src=\"" + url + "\">");
    localize_remote_images(html, g_build.string(), &fake_fetch);

    std::string local = only_png_in(g_build);
    CHECK(!local.empty());
    CHECK(html.find(local) != std::string::npos);
    CHECK(fs::exists(g_build / local));
    CHECK(read_all(g_build / local) == std::string("FETCHED"));

    fs::remove_all(g_build);
}

// alt="src=e.png" 这类值内文本不是属性：真实 src 必须仍被本地化，
// 不能被值里的伪 "src=" 骗到提前返回。
static void test_src_inside_attribute_value_is_not_an_attribute()
{
    const std::string url = "https://ok.invalid/real.png";
    make_build_dir();

    std::string html = page("<img alt=\"src=fake.png\" src=\"" + url + "\">");
    localize_remote_images(html, g_build.string(), &fake_fetch);

    CHECK(g_fetchCount == 1);
    CHECK(html.find(url) == std::string::npos);
    CHECK(html.find("alt=\"src=fake.png\"") != std::string::npos);
    CHECK(count_remote_image_srcs(html) == 0);

    fs::remove_all(g_build);
}

// A fetch that fails (offline, 404, blocked host) keeps the remote URL rather
// than writing a broken local file.
static void test_force_refresh_replaces_stale_remote_image()
{
    const std::string url = "https://ok.invalid/fresh.png";
    make_build_dir();
    write_cache(url, "STALE");

    std::string html = page("<img src=\"" + url + "\"><img src=\"" + url + "\">");
    localize_remote_images(html, g_build.string(), &fake_fetch, true, nullptr,
                           owned_url_allocator(url));

    CHECK(g_fetchCount == 1);
    CHECK(read_all(dest_path(url)) == "FETCHED");
    CHECK(html.find(url) == std::string::npos);
    CHECK(count_remote_image_srcs(html) == 0);

    fs::remove_all(g_build);
}

static void test_force_refresh_failure_does_not_reuse_stale_image()
{
    const std::string url = "https://blocked.invalid/stale.png";
    make_build_dir();
    write_cache(url, "STALE");

    std::string html = page("<img src=\"" + url + "\">");
    localize_remote_images(html, g_build.string(), &fake_fetch, true);

    CHECK(g_fetchCount == 1);
    CHECK(html.find(url) != std::string::npos);
    CHECK(count_remote_image_srcs(html) == 1);
    CHECK(read_all(dest_path(url)) == "STALE");

    fs::remove_all(g_build);
}

static void test_failed_fetch_keeps_url()
{
    const std::string url = "https://blocked.invalid/x.png";
    make_build_dir();

    std::string html = page("<img src=\"" + url + "\">");
    localize_remote_images(html, g_build.string(), &fake_fetch);

    CHECK(html.find(url) != std::string::npos);
    CHECK(!fs::exists(dest_path(url)));
    CHECK(fs::directory_iterator(g_build) == fs::directory_iterator());

    fs::remove_all(g_build);
}

// "&" in the URL reaches the attribute HTML-escaped as "&amp;"; the cache
// name must be derived from the decoded URL. Also covers extension recovery
// for SVG, which browsers refuse to decode from an extension-less file.
static void test_escaped_url_and_svg_extension()
{
    const std::string url = "https://md-export-test.invalid/b.svg?x=1&y=2";
    make_build_dir();
    write_cache(url, "<svg/>");

    std::string html = page("<img src=\"https://md-export-test.invalid/b.svg?x=1&amp;y=2\">");
    localize_remote_images(html, g_build.string(), nullptr, false, nullptr,
                           owned_url_allocator(url));

    std::string local = only_ext_in(g_build, ".svg");
    CHECK(!local.empty());
    CHECK(html.find(local) != std::string::npos);
    CHECK(html.find("&amp;y=2") == std::string::npos);
    CHECK(fs::exists(g_build / local));

    fs::remove_all(g_build);
}

// A cached hit whose URL carries no usable extension keeps the remote URL:
// guessing a suffix would hand the browser bytes under the wrong decoder.
static void test_unknown_extension_keeps_url()
{
    const std::string url = "https://md-export-test.invalid/image";
    make_build_dir();
    write_cache(url, "WHATEVER");

    std::string html = page("<img src=\"" + url + "\">");
    localize_remote_images(html, g_build.string());

    CHECK(html.find(url) != std::string::npos);

    fs::remove_all(g_build);
}

// The same picture used twice must be rewritten at every occurrence.
static void test_repeated_image_rewritten()
{
    const std::string url = "https://md-export-test.invalid/twice.png";
    make_build_dir();
    write_cache(url, "PNG2");

    std::string html = page("<img src=\"" + url + "\"><p>x</p><img src=\"" + url + "\">");
    localize_remote_images(html, g_build.string(), nullptr, false, nullptr,
                           owned_url_allocator(url));

    std::string local = only_png_in(g_build);
    CHECK(!local.empty());
    size_t first = html.find(local);
    CHECK(first != std::string::npos);
    CHECK(html.find(local, first + 1) != std::string::npos);
    CHECK(html.find(url) == std::string::npos);

    fs::remove_all(g_build);
}

// Local paths, data: URIs and formula PNGs (absolute Windows paths) must be
// left alone - they are handled by the local-copy pass in preprocess.cpp.
static void test_non_remote_sources_untouched()
{
    make_build_dir();
    std::string html = page(
        "<img src=\"local.png\">"
        "<img src=\"data:image/png;base64,iVBORw0KGgo=\">"
        "<img src=\"C:\\\\tmp\\\\formula.png\">");
    localize_remote_images(html, g_build.string());

    CHECK(html.find("\"local.png\"") != std::string::npos);
    CHECK(html.find("data:image/png;base64") != std::string::npos);
    CHECK(html.find("formula.png") != std::string::npos);

    fs::remove_all(g_build);
}

// Persistent preview fetch cache: a completed download is published into
// <exe>/temp/remote-cache and materialized into the asset dir under the normal
// readable name. A fresh entry can be reused without another download; an
// expired entry must not be served.
static void test_remote_byte_cache()
{
    const std::string url = "https://md-export-test.invalid/byte-cache.png";
    make_build_dir();

    const fs::path src = g_build / "download.tmp";
    { std::ofstream f(src, std::ios::binary); f << "CACHE-BYTES"; }

    const fs::path cache = fs::path(remote_image_cache_file(url));
    const fs::path dest = g_build / remote_image_file_name(url);
    std::error_code ec;
    fs::remove(cache, ec);
    fs::remove(dest, ec);

    CHECK(!cache.empty());
    CHECK(commit_remote_image_cache(url, src.string(), dest.string()));
    CHECK(fs::exists(dest));
    CHECK(fs::file_size(dest) == 11);
    CHECK(!fs::exists(src));       // commit consumes the downloaded file
    CHECK(fs::exists(cache));

    const fs::path dest2 = g_build / "byte-cache-second.png";
    fs::remove(dest2, ec);
    CHECK(copy_remote_image_from_cache(url, dest2.string(),
                                       kRemoteImageCacheTtlSeconds));
    CHECK(fs::exists(dest2));
    CHECK(fs::file_size(dest2) == 11);

    // Two hours old with a 60 s TTL: must be treated as absent.
    fs::last_write_time(cache, fs::file_time_type::clock::now() - std::chrono::hours(2), ec);
    const fs::path dest3 = g_build / "byte-cache-expired.png";
    fs::remove(dest3, ec);
    CHECK(!copy_remote_image_from_cache(url, dest3.string(), 60));
    CHECK(!fs::exists(dest3));

    fs::remove(dest, ec);
    fs::remove(dest2, ec);
    fs::remove(dest3, ec);
    fs::remove(cache, ec);
    fs::remove_all(g_build);
}

// The export dialog reports how many remote src survived localization, so the
// user learns about missing pictures instead of opening a page with holes.
// Counter semantics must match what localize_remote_images actually left
// behind: distinct URLs, de-duplicated, local/data: sources never counted.
static void test_count_remote_image_srcs()
{
    CHECK(count_remote_image_srcs("") == 0);
    CHECK(count_remote_image_srcs(page("<p>no images at all</p>")) == 0);
    CHECK(count_remote_image_srcs(page("<img src=\"a.png\"><img src=\"b.jpg\">")) == 0);

    const std::string a = "https://md-export-test.invalid/a.png";
    const std::string b = "http://md-export-test.invalid/b.svg";
    // a appears twice -> one distinct source, not two.
    std::string html = page("<img src=\"" + a + "\"><img src=\"" + b +
                            "\"><img src=\"" + a + "\">");
    CHECK(count_remote_image_srcs(html) == 2);

    // And it must agree with the post-localization state of the document.
    make_build_dir();
    write_cache(a, "AAA");
    localize_remote_images(html, g_build.string(), nullptr, false, nullptr,
                           owned_url_allocator(a));
    CHECK(count_remote_image_srcs(html) == 1);   // only b (no cache) remains

    fs::remove_all(g_build);
}

// 双击预览图片 → 系统默认程序之前必须过白名单：只认预览能解码的扩展名，
// 并且忽略 URL 的 ?query / #fragment。否则文档里一句 ![](x.exe) 就能把任意
// 本地文件交给 ShellExecute（见 image_export.h 的说明）。
static void test_openable_image_name()
{
    CHECK(is_openable_image_name("https://x.test/a.PNG"));
    CHECK(is_openable_image_name("https://x.test/a.png?w=100&h=80"));
    CHECK(is_openable_image_name("https://x.test/a.svg#view"));
    CHECK(is_openable_image_name("C:\\docs\\img\\p1.jpeg"));
    CHECK(is_openable_image_name("img/sub/pic.webp"));

    CHECK(!is_openable_image_name(""));
    CHECK(!is_openable_image_name("https://x.test/a.exe"));
    CHECK(!is_openable_image_name("C:\\docs\\setup.exe"));
    CHECK(!is_openable_image_name("https://x.test/run.png.exe"));
    CHECK(!is_openable_image_name("https://x.test/dir.png/"));   // 目录名不是文件
    CHECK(!is_openable_image_name("noextension"));

    // Embedded preview may render SVG, but double-click must not hand an
    // active SVG document to the system browser/script host.
    CHECK(!is_external_openable_image_name("https://x.test/a.svg"));
    CHECK(!is_external_openable_image_name("C:\\docs\\img\\a.svg#x"));
    CHECK(is_external_openable_image_name("https://x.test/a.png"));
}

static void test_remote_img_quoting_case_and_shared_allocator()
{
    make_build_dir();
    const std::string a = "https://ok.invalid/a/logo.png";
    const std::string b = "https://ok.invalid/b/logo.png";
    const std::string c = "https://ok.invalid/c/logo.png";
    const std::string d = "https://ok.invalid/d.png";
    auto names = std::make_shared<RemoteImageNameAllocator>();
    CHECK(names->assign(b) == "logo.png");

    std::string html = page(
        "<img src=\"" + c + "\">"
        "<img src='" + b + "'>"
        "<IMG SRC=\"" + a + "\">"
        "<img src=" + d + ">");
    CHECK(count_remote_image_srcs(html) == 4);
    localize_remote_images(html, g_build.string(), &fake_fetch, true,
                           nullptr, names);

    CHECK(count_remote_image_srcs(html) == 0);
    CHECK(html.find("src=\"logo_2.png\"") != std::string::npos);
    CHECK(html.find("src='logo.png'") != std::string::npos);
    CHECK(html.find("SRC=\"logo_3.png\"") != std::string::npos);
    CHECK(html.find("src=d.png") != std::string::npos);
    fs::remove_all(g_build);
}

static void test_remote_name_allocator_snapshot_isolates_export()
{
    make_build_dir();
    const std::string a = "https://ok.invalid/a/logo.png";
    const std::string b = "https://ok.invalid/b/logo.png";
    RemoteImageNameAllocator live;
    CHECK(live.assign(b) == "logo.png");
    auto snapshot = live.fork();
    live.clear();

    std::string html = page("<img src=\"" + a + "\"><img src=\"" + b + "\">");
    localize_remote_images(html, g_build.string(), &fake_fetch, true,
                           nullptr, snapshot);
    CHECK(html.find("src=\"logo_2.png\"") != std::string::npos);
    CHECK(html.find("src=\"logo.png\"") != std::string::npos);
    fs::remove_all(g_build);
}

static void test_local_logo_wins_before_and_after_remote()
{
    for (int order = 0; order < 2; ++order) {
        make_build_dir();
        write_cache("https://ok.invalid/remote/logo.png", "REMOTE-STALE");
        const std::string remote = "https://ok.invalid/remote/logo.png";
        const std::string local = "logo.png";
        const std::string body = order == 0
            ? "<img src=\"" + local + "\"><img src=\"" + remote + "\">"
            : "<img src=\"" + remote + "\"><img src=\"" + local + "\">";
        std::string html = page(body);
        localize_remote_images(html, g_build.string(), &fake_fetch, true);
        CHECK(html.find("src=\"logo.png\"") != std::string::npos);
        CHECK(html.find("logo_2.png") != std::string::npos);
        // The pre-existing logo.png stands in for the document's local image
        // copied into the output directory. The remote refresh must not
        // overwrite it, and instead writes logo_2.png.
        CHECK(read_all(g_build / "logo_2.png") == "FETCHED");
        fs::remove_all(g_build);
    }
}

static void test_pre_mapped_remote_logo_yields_to_local()
{
    for (int order = 0; order < 2; ++order) {
        make_build_dir();
        const std::string remote = "https://ok.invalid/remote/logo.png";
        const std::string local = "logo.png";
        auto names = std::make_shared<RemoteImageNameAllocator>();
        // Simulate a preview that assigned the remote basename before export.
        CHECK(names->assign(remote) == "logo.png");
        auto exportNames = names->fork();
        {
            std::ofstream f(g_build / "logo.png", std::ios::binary);
            f << "LOCAL-LOGO";
        }
        const std::string body = order == 0
            ? "<img src=\"" + local + "\"><img src=\"" + remote + "\">"
            : "<img src=\"" + remote + "\"><img src=\"" + local + "\">";
        std::string html = page(body);
        localize_remote_images(html, g_build.string(), &fake_fetch, true,
                               nullptr, exportNames);

        const std::string localRef = "src=\"logo.png\"";
        const std::string remoteRef = "src=\"logo_2.png\"";
        CHECK(html.find(localRef) != std::string::npos);
        CHECK(html.find(remoteRef) != std::string::npos);
        CHECK(html.find(localRef) == html.rfind(localRef));
        CHECK(read_all(g_build / "logo.png") == "LOCAL-LOGO");
        CHECK(read_all(g_build / "logo_2.png") == "FETCHED");
        fs::remove_all(g_build);
    }
}

static void test_entity_encoded_remote_srcs()
{
    const std::string dec = "&#104;ttps://ok.invalid/entity-dec.png";
    const std::string hex = "&#x68;ttps://ok.invalid/entity-hex.png";
    // The digit run ends at ':' so HTML5's omitted-semicolon rule applies.
    const std::string noSemi = "https&#58//ok.invalid/entity-nosemi.png";
    const std::string upper = "HTTPS://ok.invalid/entity-upper.png";
    CHECK(count_remote_image_srcs("<img src=\"" + dec + "\">") == 1);
    CHECK(count_remote_image_srcs("<img src='" + hex + "'>") == 1);
    CHECK(count_remote_image_srcs("<img src=\"" + noSemi + "\">") == 1);
    CHECK(count_remote_image_srcs("<img src=\"" + upper + "\">") == 1);

    make_build_dir();
    std::string html = page("<img src=\"" + dec + "\"><img src=\"" + dec +
                            "\"><img src=\"" + hex + "\"><img src=\"" + noSemi +
                            "\"><img src=\"" + upper + "\">");
    localize_remote_images(html, g_build.string(), &fake_fetch, true);
    CHECK(count_remote_image_srcs(html) == 0);
    CHECK(html.find("entity-dec.png") != std::string::npos);
    CHECK(html.find("entity-hex.png") != std::string::npos);
    CHECK(html.find("entity-nosemi.png") != std::string::npos);
    CHECK(html.find("entity-upper.png") != std::string::npos);
    fs::remove_all(g_build);
}

static void test_percent_encoded_image_names()
{
    CHECK(remote_image_file_name("https://ok.invalid/a/%6Cogo.png") == "logo.png");
    CHECK(remote_image_file_name("https://ok.invalid/a/logo%2Epng") == "logo.png");
    const std::string encodedSlash =
        remote_image_file_name("https://ok.invalid/a%2Fb%2Fc.png");
    CHECK(!encodedSlash.empty());
    CHECK(encodedSlash.find('/') == std::string::npos);
    CHECK(encodedSlash.find('\\') == std::string::npos);
    CHECK(encodedSlash.find(':') == std::string::npos);

    make_build_dir();
    const std::string url = "https://ok.invalid/a/%6Cogo%2Epng";
    std::string html = page("<img src=\"" + url + "\">");
    localize_remote_images(html, g_build.string(), &fake_fetch, true);
    CHECK(html.find("src=\"logo.png\"") != std::string::npos);
    CHECK(read_all(g_build / "logo.png") == "FETCHED");
    fs::remove_all(g_build);
}

static void test_remote_name_allocator()
{
    RemoteImageNameAllocator names;
    const std::string a = "https://remote-name-test.invalid/a/logo.png";
    const std::string b = "https://remote-name-test.invalid/b/logo.png";
    const std::string c = "https://remote-name-test.invalid/c/logo.png";
    CHECK(names.assign(a) == "logo.png");
    CHECK(names.assign(a) == "logo.png");
    CHECK(names.assign(b) == "logo_2.png");
    CHECK(names.assign(c) == "logo_3.png");
    CHECK(names.assign("https://remote-name-test.invalid/no-extension").empty());
    names.clear();
    CHECK(names.assign(b) == "logo.png");

    RemoteImageNameAllocator localFirst;
    localFirst.reserveLocalReference("logo.png");
    localFirst.allowUrlBase(a);
    CHECK(localFirst.assign(a) == "logo_2.png");

    // Nested assets keep their relative directory on export and do not occupy
    // the output root. Dot segments that normalize back to the root still do.
    RemoteImageNameAllocator nested;
    nested.reserveLocalReference("img/logo.png");
    nested.allowUrlBase(a);
    CHECK(nested.assign(a) == "logo.png");
    nested.reserveLocalReference("./logo.png");
    CHECK(nested.assign(a) == "logo_2.png");
    RemoteImageNameAllocator dotDot;
    dotDot.reserveLocalReference("img/../logo.png");
    CHECK(dotDot.assign(a) == "logo_2.png");

    // A real file found by the directory scan is not proof that the current
    // URL owns the name. allowUrlBase may release only that scan-only claim;
    // explicit reservations and URL mappings must remain protected.
    {
        const fs::path dir = g_build / "reserve-dir";
        fs::remove_all(dir);
        fs::create_directories(dir);
        std::ofstream(dir / "disk.png", std::ios::binary) << "x";
        RemoteImageNameAllocator scanned;
        scanned.reserveDirectory(dir.string());
        scanned.allowUrlBase("https://x.invalid/disk.png");
        CHECK(scanned.assign("https://x.invalid/disk.png") == "disk_2.png");

        CHECK(scanned.reserve("explicit.png"));
        scanned.allowUrlBase("https://x.invalid/explicit.png");
        CHECK(scanned.assign("https://x.invalid/explicit.png") == "explicit_2.png");

        CHECK(scanned.assign("https://x.invalid/mapped.png") == "mapped.png");
        scanned.allowUrlBase("https://other.invalid/mapped.png");
        CHECK(scanned.assign("https://other.invalid/mapped.png") == "mapped_2.png");
        fs::remove_all(dir);
    }

    RemoteImageNameAllocator unicodeCase;
    CHECK(unicodeCase.reserve("\xC3\x84.png"));   // Ä.png
    CHECK(!unicodeCase.reserve("\xC3\xA4.png"));  // ä.png: same Windows file
    CHECK(unicodeCase.isTaken("\xC3\xA4.png"));
}

static bool slow_async_fetch(const std::string&, const std::string& dest)
{
    g_asyncFetchCount.fetch_add(1);
    g_asyncFetchEntered.store(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    std::ofstream f(dest, std::ios::binary);
    f << "ASYNC";
    return static_cast<bool>(f);
}

static void test_async_localization_returns_before_fetch_and_cancels()
{
    make_build_dir();
    g_asyncFetchCount.store(0);
    g_asyncFetchEntered.store(false);
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    std::promise<std::pair<std::string, bool>> promise;
    auto future = promise.get_future();
    std::string html = page(
        "<img src=\"https://async.invalid/a.png\">"
        "<img src=\"https://async.invalid/b.png\">");

    const auto begin = std::chrono::steady_clock::now();
    localize_remote_images_async(html, g_build.string(), slow_async_fetch,
                                 cancel, [&](std::string result, bool cancelled) {
        promise.set_value({std::move(result), cancelled});
    });
    const double elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - begin).count();
    CHECK(elapsed < 400.0);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!g_asyncFetchEntered.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(g_asyncFetchEntered.load());
    cancel->store(true);
    const bool completed = future.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    CHECK(completed);
    future.wait();
    const auto result = future.get();
    CHECK(result.second);
    CHECK(g_asyncFetchCount.load() == 1);
    fs::remove_all(g_build);
}

static void test_async_localization_completes_successfully()
{
    make_build_dir();
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    std::promise<std::pair<std::string, bool>> promise;
    auto future = promise.get_future();
    std::string html = page("<img src=\"https://ok.invalid/async.png\">");
    localize_remote_images_async(html, g_build.string(), fake_fetch,
                                 cancel, [&](std::string result, bool cancelled) {
        promise.set_value({std::move(result), cancelled});
    });
    const bool completed = future.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    CHECK(completed);
    future.wait();
    const auto result = future.get();
    CHECK(!result.second);
    CHECK(count_remote_image_srcs(result.first) == 0);
    CHECK(result.first.find("async.png") != std::string::npos);
    fs::remove_all(g_build);
}

static bool throwing_async_fetch(const std::string&, const std::string&)
{
    throw std::runtime_error("injected fetch failure");
}

static void test_async_localization_contains_fetch_exception()
{
    make_build_dir();
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    std::promise<std::pair<std::string, bool>> promise;
    auto future = promise.get_future();
    const std::string html = page("<img src=\"https://throw.invalid/a.png\">");
    localize_remote_images_async(html, g_build.string(), throwing_async_fetch,
                                 cancel, [&](std::string result, bool cancelled) {
        promise.set_value({std::move(result), cancelled});
    });
    const bool completed = future.wait_for(std::chrono::seconds(3)) == std::future_status::ready;
    CHECK(completed);
    future.wait();
    const auto result = future.get();
    CHECK(!result.second);
    CHECK(result.first == html);
    fs::remove_all(g_build);
}

int main()
{
    std::fflush(stderr);
    test_cache_hit_is_localized();
    test_cache_miss_keeps_url();
    test_fetch_fills_missing_cache();
    test_src_inside_attribute_value_is_not_an_attribute();
    test_force_refresh_replaces_stale_remote_image();
    test_force_refresh_failure_does_not_reuse_stale_image();
    test_failed_fetch_keeps_url();
    test_escaped_url_and_svg_extension();
    test_unknown_extension_keeps_url();
    test_repeated_image_rewritten();
    test_non_remote_sources_untouched();
    test_remote_byte_cache();
    test_count_remote_image_srcs();
    test_openable_image_name();
    test_remote_img_quoting_case_and_shared_allocator();
    test_remote_name_allocator_snapshot_isolates_export();
    test_local_logo_wins_before_and_after_remote();
    test_pre_mapped_remote_logo_yields_to_local();
    test_entity_encoded_remote_srcs();
    test_percent_encoded_image_names();
    test_remote_name_allocator();
    test_async_localization_returns_before_fetch_and_cancels();
    test_async_localization_completes_successfully();
    test_async_localization_contains_fetch_exception();
    int fails = test::failCount();
    std::fprintf(stderr, "%d checks, %d failures\n", test::checkCount(), fails);
    return fails ? 1 : 0;
}
