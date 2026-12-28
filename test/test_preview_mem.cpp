// test_preview_mem.cpp - gate on the markdown preview's memory amplification.
//
// The 4 MB preview limit was removed on 2026-10-05 (#8): a file you can open
// is a file you should be able to preview. That decision exposed the real
// question, which this file answers by measuring rather than guessing.
//
// Measured on this machine (raw runs: main/test/md_mem_probe.cpp):
//
//   input    html out        DOM nodes   workingset   time
//   7 KB     16 KB  (2.2x)     1,987      12 MB      <1 s
//   300 KB   529 KB  (1.7x)   104,316     234 MB     10 s
//   800 KB   1.34 MB (1.7x)   278,105     593 MB     3m48s
//   3.1 MB  ~5.4 MB  (1.7x)  ~1.1 M      ~2.4 GB    >15 min, unfinished
//
// Three facts fall out of that table, and they are what this gate protects:
//
//   A. md_to_html() is NOT the amplifier — the HTML is only ~1.7x the
//      markdown. Work in preprocess.cpp cannot move this number.
//   B. litehtml IS the amplifier, structurally: ~347 DOM nodes per KB of
//      markdown, each node carrying a css_properties **by value** (992 bytes
//      inside a 1120-byte element) plus a per-node used_selector vector.
//      ~740x from markdown to resident memory.
//   C. The cost is super-linear in time, so 3 MB does not merely get slow.
//
// So this gate runs the REAL chain (md_to_html -> createFromString -> render)
// on generated documents and asserts the *relationships* that must hold:
//
//   1. HTML stays a small multiple of the markdown (guards A — catches a
//      future "optimization" that accidentally re-inflates the HTML, and
//      catches the opposite regression too).
//   2. Resident memory tracks node count at the measured per-node cost,
//      within a wide band (guards B — a leak, or a per-node cost that quietly
//      doubles, shows up as memory far above what the node count explains).
//   3. Node count per KB stays in a ratcheted band. This is a property of
//      litehtml's parser that we do not control, so it is a regression
//      detector, not a quality bar; a litehtml upgrade that moves it is
//      exactly when this number should be re-measured and updated.
//   4. The per-node constants used in the docs are still true
//      (css_properties really is stored inline). If litehtml switched to
//      shared storage, per-node cost would drop ~90% and this fails — which
//      is the point: it tells you the documented numbers went stale instead
//      of leaving them quietly wrong.
//
// What it deliberately does NOT assert: that a 3 MB document fits in RAM. It
// cannot — that is the memory we stopped hiding from the user. This gate
// makes the number known, so if a future change makes it worse we learn it
// from a test rather than from a bug report.

#include "test_assert.h"
#include "mdview/preprocess.h"

#include <litehtml/css_properties.h>
#include <litehtml/element.h>
#include <litehtml/el_text.h>
#include <litehtml/document.h>
#include <litehtml/document_container.h>

#include <windows.h>
#include <psapi.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <stb_image_write.h>

// The image-budget gates below must exercise production MyContainer, not a
// reimplementation of its budget. This test target's source list is fixed in
// CMakeLists.txt, so the production TUs are included directly here; they are
// compiled with the same /W4 /WX flags as the product.
#include "core/OpLog.cpp"
#include "editor/FontUtils.cpp"
#include "mdview/block_layout.cpp"
#include "core/SearchCore.cpp"
#include "mdview/selection.cpp"
#include "mdview/container.cpp"
#include <FL/Fl_Image_Surface.H>

// Theme.cpp's global and the remote-image layer's symbols; the image gates
// never fetch over the network, so only their minimal definitions are needed.
Fl_Color g_borderColour = FL_BLACK;
Fl_Color g_popupCheckColor = FL_BLACK;
const char* I18n::get(const char*) { return ""; }
bool is_preview_image_name(const std::string&) { return false; }
bool is_external_openable_image_name(const std::string& url) {
    const size_t q = url.find_first_of("?#");
    const std::string s = url.substr(0, q == std::string::npos ? url.size() : q);
    const size_t dot = s.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = s.substr(dot + 1);
    for (char& c : ext) c = (char)std::tolower((unsigned char)c);
    return ext == "png" || ext == "jpg" || ext == "jpeg" || ext == "gif" ||
           ext == "webp" || ext == "bmp" || ext == "ico" || ext == "avif";
}
RemoteFetchFn default_remote_fetch() { return nullptr; }
std::string remote_image_cache_file(const std::string&) { return {}; }
void ensure_remote_image_cache_dir() {}
bool copy_remote_image_from_cache(const std::string&, const std::string&, int) { return false; }
bool commit_remote_image_cache(const std::string&, const std::string&, const std::string&) { return false; }
std::string RemoteImageNameAllocator::assign(const std::string&) { return {}; }
bool RemoteImageNameAllocator::reserve(const std::string&) { return false; }
void RemoteImageNameAllocator::reserveDirectory(const std::string&) {}
void RemoteImageNameAllocator::allowUrlBase(const std::string&) {}
void RemoteImageNameAllocator::reserveLocalReference(const std::string&) {}
bool RemoteImageNameAllocator::isTaken(const std::string&) const { return false; }
void RemoteImageNameAllocator::clear() {}
std::shared_ptr<RemoteImageNameAllocator> RemoteImageNameAllocator::fork() const { return {}; }

#pragma comment(lib, "psapi.lib")

using namespace litehtml;

static size_t memKb() {
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return pmc.WorkingSetSize / 1024;
    return 0;
}

// Minimal container: no image cache, no remote fetch, no font cache. Pulling
// in Pecia's MyContainer would drag those into the measurement and the numbers
// would no longer be about the DOM.
//
// NOTE: create_element() must return null. document::create_element() calls
// m_container->create_element() and falls back to its own tag->class mapping
// on a null result; delegating back to doc->create_element() is infinite
// recursion and crashes instantly (exit 127).
class ProbeContainer : public document_container {
public:
    uint_ptr create_font(const font_description&, const document*, font_metrics*) override { return 1; }
    void delete_font(uint_ptr) override {}
    pixel_t text_width(const char* t, uint_ptr) override { return (pixel_t)(strlen(t) * 8); }
    void draw_text(uint_ptr, const char*, uint_ptr, web_color, const position&) override {}
    pixel_t pt_to_px(float pt) const override { return (pixel_t)pt; }
    pixel_t get_default_font_size() const override { return 16; }
    const char* get_default_font_name() const override { return "Segoe UI"; }
    void draw_list_marker(uintptr_t, const list_marker&) override {}
    void load_image(const char*, const char*, bool) override {}
    void get_image_size(const char*, const char*, size& sz) override { sz.width = 1; sz.height = 1; }
    void draw_image(uintptr_t, const background_layer&, const std::string&, const std::string&) override {}
    void draw_solid_fill(uintptr_t, const background_layer&, const web_color&) override {}
    void draw_linear_gradient(uintptr_t, const background_layer&, const background_layer::linear_gradient&) override {}
    void draw_radial_gradient(uintptr_t, const background_layer&, const background_layer::radial_gradient&) override {}
    void draw_conic_gradient(uintptr_t, const background_layer&, const background_layer::conic_gradient&) override {}
    void draw_borders(uintptr_t, const litehtml::borders&, const litehtml::position&, bool) override {}
    void set_caption(const char*) override {}
    void set_base_url(const char*) override {}
    void link(const document::ptr&, const element::ptr&) override {}
    void on_anchor_click(const char*, const element::ptr&) override {}
    void on_mouse_event(const element::ptr&, litehtml::mouse_event) override {}
    void set_cursor(const char*) override {}
    void transform_text(string&, text_transform) override {}
    void import_css(string&, const string&, string&) override {}
    void set_clip(const position&, const border_radiuses&) override {}
    void del_clip() override {}
    void get_viewport(position& vp) const override { vp.x = 0; vp.y = 0; vp.width = 800; vp.height = 600; }
    element::ptr create_element(const char*, const string_map&, const document::ptr&) override {
        return element::ptr();   // must be null: see note above
    }
    void get_media_features(media_features&) const override {}
    void get_language(string&, string&) const override {}
};

static long g_nodes = 0;
static void walk(const element::ptr &e) {
    if (!e) return;
    ++g_nodes;
    elements_list kids = e->children();
    for (auto &k : kids) walk(k);
}

struct Measured {
    size_t mdBytes = 0;
    size_t htmlBytes = 0;
    long   nodes = 0;
    long   domKb = 0;
};

// Run one document through the production chain. `budgetKb` caps how much
// memory we are willing to let the DOM take, so a regression fails the test
// instead of eating the machine (which is exactly what the 3 MB case did).
static Measured measure(const std::string &md, long budgetKb) {
    Measured m;
    m.mdBytes = md.size();
    std::fprintf(stderr, "\n--- input %zu bytes (%.2f MB) ---\n",
                 m.mdBytes, m.mdBytes / 1048576.0);

    std::vector<PreviewHeading> headings;
    std::string html = md_to_html(md, "", "", &headings, "");
    m.htmlBytes = html.size();
    std::fprintf(stderr, "  html      : %zu bytes (x%.2f of md), %zu headings\n",
                 html.size(), (double)html.size() / (double)(m.mdBytes ? m.mdBytes : 1),
                 headings.size());

    // A: the converter is not the amplifier. Measured 1.7x; allow generous
    // headroom but fail if it ever approaches the ~740x the DOM stage costs,
    // because that would mean the amplification simply moved upstream.
    const double htmlRatio = (double)html.size() / (double)(m.mdBytes ? m.mdBytes : 1);
    std::fprintf(stderr, "  html/md   : x%.2f\n", htmlRatio);
    CHECK(htmlRatio > 1.0);
    CHECK(htmlRatio < 8.0);
    CHECK(html.size() > 0);

    // ★ The budget guard has to fire HERE, before createFromString.
    //
    // First version of this test checked `domKb <= budgetKb` after the DOM was
    // built. That is a guard that arrives after the thing it guards: DOM build
    // time is super-linear (measured: 2.7x input -> 23x time), so when a
    // regression does blow it up, the process is already 20 minutes into an
    // allocation storm and never reaches the assertion. Injecting a converter
    // bug (HTML x64) made this test hang for 20+ min instead of failing in
    // under a second -- i.e. the gate could not report the regression it
    // existed to report.
    //
    // So: predict the DOM cost from the HTML size (the relationship is stable
    // and measured), and bail out before doing the work if the prediction is
    // already over budget. Cheap to compute, and it turns a hang into a
    // failure.
    const double kMeasuredBytesPerNode = 2200.0;    // measured, see header
    const double kMeasuredNodesPerKb = 347.0;       // measured, see header
    const double predictedNodes = (double)html.size() / 1024.0 * kMeasuredNodesPerKb;
    const double predictedKb = predictedNodes * kMeasuredBytesPerNode / 1024.0;
    std::fprintf(stderr, "  predicted : %.0f nodes, %.0f KB (budget %ld KB)\n",
                 predictedNodes, predictedKb, budgetKb);
    if (predictedKb > (double)budgetKb) {
        CHECK(predictedKb <= (double)budgetKb);   // fails, with numbers
        std::fprintf(stderr, "  SKIPPING createFromString: predicted over budget.\n"
                             "  (the guard above fired first -- that is the fix)\n");
        return m;
    }

    ProbeContainer mc;
    long before = (long)memKb();
    auto doc = document::createFromString(html.c_str(), &mc);
    CHECK(doc != nullptr);
    if (!doc) return m;

    walk(doc->root());
    m.nodes = g_nodes;
    m.domKb = (long)memKb() - before;
    std::fprintf(stderr, "  DOM nodes : %ld  (%.1f per KB of md)\n",
                 m.nodes, (double)m.nodes / (m.mdBytes / 1024.0));
    std::fprintf(stderr, "  DOM mem   : %ld KB  (%.0f bytes/node)\n",
                 m.domKb, m.nodes ? (double)m.domKb * 1024.0 / (double)m.nodes : 0.0);
    std::fprintf(stderr, "  amplif.   : %.0fx md -> resident\n",
                 m.mdBytes ? (double)m.domKb * 1024.0 / (double)m.mdBytes : 0.0);

    // B: nodes per KB, ratcheted. See header: this is litehtml's shape, and a
    // jump means the parser changed and the documented numbers need updating.
    volatile double nodesPerKb = (double)m.nodes / (m.mdBytes / 1024.0);
    CHECK(nodesPerKb > 100.0);
    CHECK(nodesPerKb < 600.0);

    // B: memory must be explained by the node count. Measured ~2200 B/node;
    // the band is wide (600..6000) because working-set accounting is noisy,
    // but a leak or a per-node cost doubling lands outside it.
    volatile double bytesPerNode = (double)m.domKb * 1024.0 / (double)(m.nodes ? m.nodes : 1);
    CHECK(bytesPerNode > 400.0);    // below sizeof(element) is impossible
    CHECK(bytesPerNode < 6000.0);

    // C: stay inside the budget so this test cannot itself become the 2.4 GB
    // incident. The predicted-size guard above already bailed out before
    // reaching here; this is the belt to that suspenders, and it is checked
    // only when we actually built the DOM.
    CHECK(m.domKb <= budgetKb);

    doc->render(800);
    return m;
}

// The pattern a real large document looks like: repeated headed sections with
// inline formatting and a list. This is the shape that maximizes node count
// (a wall of plain paragraphs is much cheaper), which is why the measurement
// is a worst case rather than a typical case.
static std::string makeDoc(size_t targetBytes) {
    static const char *kChunk =
        "## Section\n\nSome **bold** text and a [link](https://example.com) plus `code`.\n\n"
        "- item one\n- item two\n\n";
    std::string s;
    s.reserve(targetBytes + 512);
    while (s.size() < targetBytes) s += kChunk;
    return s;
}

// ---------- image-budget gates (production MyContainer) ----------

static std::string g_assetDir;

static const std::string& imageScratchDir()
{
    if (g_assetDir.empty()) {
        namespace fs = std::filesystem;
        const fs::path dir = fs::temp_directory_path() /
            ("pecia_preview_mem_" + std::to_string(GetCurrentProcessId()));
        std::error_code ec;
        fs::remove_all(dir, ec);
        fs::create_directories(dir, ec);
        g_assetDir = dir.u8string() + "\\";
    }
    return g_assetDir;
}

static void writeBytes(const std::string& path, const unsigned char* data, size_t n)
{
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(data), (std::streamsize)n);
}

static uint32_t pngCrc(const unsigned char* data, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= data[i];
        for (int k = 0; k < 8; ++k)
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return c ^ 0xFFFFFFFFu;
}

static void appendU32be(std::vector<unsigned char>& v, uint32_t x)
{
    v.push_back((unsigned char)(x >> 24));
    v.push_back((unsigned char)(x >> 16));
    v.push_back((unsigned char)(x >> 8));
    v.push_back((unsigned char)x);
}

static void appendPngChunk(std::vector<unsigned char>& png, const char type[4],
                           const unsigned char* data, size_t n)
{
    appendU32be(png, (uint32_t)n);
    std::vector<unsigned char> body(type, type + 4);
    if (n) body.insert(body.end(), data, data + n);
    png.insert(png.end(), body.begin(), body.end());
    appendU32be(png, pngCrc(body.data(), body.size()));
}

extern "C" unsigned char* stbi_zlib_compress(unsigned char* data, int data_len,
                                             int* out_len, int quality);

// 8192x4096 grayscale PNG (33.5 Mpx > kMaxBitmapDecodePixels), compressed to
// a few KB with stb's own zlib compressor. Without the header pre-check the
// decoder would allocate ~134 MB for its RGBA buffer.
static void writeLargePng(const std::string& path, int w, int h)
{
    std::vector<unsigned char> raw((size_t)w * (size_t)h, 0);
    int zlen = 0;
    unsigned char* z = stbi_zlib_compress(raw.data(), (int)raw.size(), &zlen, 0);
    CHECK(z != nullptr);
    if (!z) return;
    std::vector<unsigned char> png = {
        137, 80, 78, 71, 13, 10, 26, 10
    };
    unsigned char ihdr[13] = {
        (unsigned char)(w >> 24), (unsigned char)(w >> 16),
        (unsigned char)(w >> 8), (unsigned char)w,
        (unsigned char)(h >> 24), (unsigned char)(h >> 16),
        (unsigned char)(h >> 8), (unsigned char)h,
        8, 0, 0, 0, 0
    };
    appendPngChunk(png, "IHDR", ihdr, sizeof(ihdr));
    appendPngChunk(png, "IDAT", z, (size_t)zlen);
    appendPngChunk(png, "IEND", nullptr, 0);
    free(z);
    writeBytes(path, png.data(), png.size());
}

// Minimal solid-colour GIF LZW stream (min code size 2, clear every 500
// literals so 3-bit codes never overflow).
static std::vector<unsigned char> gifLzwSolid(int pixels)
{
    std::vector<unsigned char> bits;
    auto emit = [&](int code) {
        for (int i = 0; i < 3; ++i)
            bits.push_back((unsigned char)((code >> i) & 1));
    };
    emit(4);
    int remaining = pixels;
    while (remaining > 0) {
        const int n = std::min(remaining, 500);
        for (int i = 0; i < n; ++i) emit(0);
        remaining -= n;
        if (remaining > 0) emit(4);
    }
    emit(5);
    std::vector<unsigned char> out;
    for (size_t i = 0; i < bits.size(); i += 8) {
        unsigned v = 0;
        for (size_t j = 0; j < 8 && i + j < bits.size(); ++j)
            v |= (unsigned)bits[i + j] << j;
        out.push_back((unsigned char)v);
    }
    std::vector<unsigned char> res{2};
    for (size_t i = 0; i < out.size(); i += 255) {
        const size_t n = std::min<size_t>(255, out.size() - i);
        res.push_back((unsigned char)n);
        res.insert(res.end(), out.begin() + (ptrdiff_t)i,
                   out.begin() + (ptrdiff_t)(i + n));
    }
    res.push_back(0);
    return res;
}

static void writeGif(const std::string& path, int w, int h, int frames, int delayCs)
{
    const std::vector<unsigned char> lzw = gifLzwSolid(w * h);
    std::vector<unsigned char> g = {
        'G', 'I', 'F', '8', '9', 'a',
        (unsigned char)w, (unsigned char)(w >> 8),
        (unsigned char)h, (unsigned char)(h >> 8),
        0x80, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0xFF
    };
    for (int i = 0; i < frames; ++i) {
        g.insert(g.end(), {
            0x21, 0xF9, 0x04, 0x00,
            (unsigned char)delayCs, (unsigned char)(delayCs >> 8),
            0x00, 0x00,
            0x2C, 0, 0, 0, 0,
            (unsigned char)w, (unsigned char)(w >> 8),
            (unsigned char)h, (unsigned char)(h >> 8),
            0x00
        });
        g.insert(g.end(), lzw.begin(), lzw.end());
    }
    g.push_back(0x3B);
    writeBytes(path, g.data(), g.size());
}

static size_t wsKb()
{
    PROCESS_MEMORY_COUNTERS pmc;
    return GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))
               ? pmc.WorkingSetSize / 1024 : 0;
}

static size_t peakKb()
{
    PROCESS_MEMORY_COUNTERS pmc;
    return GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))
               ? pmc.PeakWorkingSetSize / 1024 : 0;
}

static void drawBox(MyContainer& c, const std::string& name,
                    const std::string& dir, float w, float h)
{
    Fl_Image_Surface surf(32, 32);
    Fl_Surface_Device::push_current(&surf);
    litehtml::background_layer layer;
    layer.border_box = litehtml::position(0, 0, w, h);
    c.draw_image(0, layer, name, dir.c_str());
    Fl_Surface_Device::pop_current();
}

static void test_image_budgets()
{
    const std::string& dir = imageScratchDir();
    opLogSetRootForTests(dir.c_str());
    volatile uint64_t vMaxPx = MyContainer::kMaxImagePixels;
    volatile uint64_t vBmpPx = MyContainer::kMaxBitmapDecodePixels;
    volatile uint64_t vAggPx = MyContainer::kMaxAggregateImagePixels;
    volatile size_t vAggBytes = MyContainer::kMaxAggregateImageBytes;
    volatile int vMinDelay = MyContainer::kMinGifDelayMs;
    CHECK(vMaxPx >= vBmpPx);
    CHECK(vAggPx >= vMaxPx);
    CHECK(vAggBytes >= vMaxPx * 4);
    CHECK(vMinDelay >= 100);

    // 1) pre-decode bitmap budget: header pre-check rejects 8192x4096 before
    //    stbi allocates its RGBA decode buffer.
    writeLargePng(dir + "big.png", 8192, 4096);
    {
        auto c = std::make_shared<MyContainer>();
        c->set_base_url(dir.c_str());
        const size_t peakBefore = peakKb();
        c->load_image("big.png", dir.c_str(), false);
        litehtml::size sz{0, 0};
        c->get_image_size("big.png", dir.c_str(), sz);
        const size_t delta = peakKb() > peakBefore ? peakKb() - peakBefore : 0;
        std::fprintf(stderr, "  [bitmap-budget] peak_delta=%zuKB cache=%zu px=%llu\n",
                     delta, c->image_cache_count(),
                     (unsigned long long)c->image_cache_pixels());
        CHECK(delta < 64 * 1024);
        CHECK(c->image_cache_count() == 0);
        CHECK(c->image_cache_pixels() == 0);
        CHECK(sz.width == 40 && sz.height == 40);   // unsupported placeholder
        c->clear_images();
    }

    // 2) aggregate pixel/byte budget with LRU recency (each GIF is 48 Mpx:
    //    2 fit under the 96 Mpx aggregate cap, the 3rd must evict the LRU
    //    entry, not the one touched via get_image_size).
    for (int i = 1; i <= 3; ++i)
        writeGif(dir + "s" + std::to_string(i) + ".gif", 4096, 4096, 3, 10);
    {
        auto c = std::make_shared<MyContainer>();
        c->set_base_url(dir.c_str());
        const size_t wsBefore = wsKb();
        c->load_image("s1.gif", dir.c_str(), false);
        c->load_image("s2.gif", dir.c_str(), false);
        CHECK(c->image_cache_count() == 2);
        litehtml::size sz{0, 0};
        c->get_image_size("s1.gif", dir.c_str(), sz);  // s1 becomes MRU
        CHECK(sz.width == 4096);
        c->load_image("s3.gif", dir.c_str(), false);
        const std::string k1 = c->image_open_target("s1.gif");
        const std::string k2 = c->image_open_target("s2.gif");
        const std::string k3 = c->image_open_target("s3.gif");
        std::fprintf(stderr, "  [aggregate-budget] ws_delta=%zuKB count=%zu px=%llu\n",
                     wsKb() > wsBefore ? wsKb() - wsBefore : 0,
                     c->image_cache_count(),
                     (unsigned long long)c->image_cache_pixels());
        CHECK(c->image_cache_count() == 2);
        CHECK(c->image_cache_pixels() <= MyContainer::kMaxAggregateImagePixels);
        CHECK(c->image_cache_bytes() <= MyContainer::kMaxAggregateImageBytes);
        CHECK(c->has_image_in_cache(k1));
        CHECK(!c->has_image_in_cache(k2));
        CHECK(c->has_image_in_cache(k3));
        CHECK(wsKb() - wsBefore < 600 * 1024);
        c->clear_images();
    }

    // 3) scaled cache cap: one entry larger than 32 MiB must not be cached.
    {
        static const unsigned char kTinyPng[] = {
            137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82,
            0, 0, 0, 1, 0, 0, 0, 1, 8, 2, 0, 0, 0, 144, 119, 83, 222, 0, 0, 0,
            12, 73, 68, 65, 84, 120, 218, 99, 96, 96, 96, 0, 0, 0, 4, 0, 1,
            200, 234, 235, 249, 0, 0, 0, 0, 73, 69, 78, 68, 174, 66, 96, 130
        };
        writeBytes(dir + "tiny.png", kTinyPng, sizeof(kTinyPng));
        auto c = std::make_shared<MyContainer>();
        c->set_base_url(dir.c_str());
        c->load_image("tiny.png", dir.c_str(), false);
        drawBox(*c, "tiny.png", dir, 6000, 6000);
        std::fprintf(stderr, "  [scaled-cap] count=%zu bytes=%zu\n",
                     c->scaled_cache_count(), c->scaled_cache_bytes());
        CHECK(c->scaled_cache_count() == 0);
        CHECK(c->scaled_cache_bytes() == 0);
        CHECK(c->scaled_cache_bytes() <= 32u * 1024u * 1024u);
        CHECK(c->draw_image_calls() == 1);
        drawBox(*c, "tiny.png", dir, 100, 100);
        CHECK(c->scaled_cache_count() == 1);
        CHECK(c->scaled_cache_bytes() == 100u * 100u * 4u);
        c->clear_images();
    }

    // 4) GIF delay=0 must be clamped to >= 100 ms (no 72 repaints/s storm).
    writeGif(dir + "zero.gif", 16, 16, 3, 0);
    {
        auto c = std::make_shared<MyContainer>();
        c->set_base_url(dir.c_str());
        static int repaints = 0;
        repaints = 0;
        c->set_repaint_callback([]() { ++repaints; });
        c->load_image("zero.gif", dir.c_str(), false);
        drawBox(*c, "zero.gif", dir, 16, 16);
        const auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - t0).count() < 250.0)
            Fl::wait(0.005);
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr, "  [gif-delay] %.0f ms -> %d repaints\n", ms, repaints);
        CHECK(repaints <= 5);
        c->clear_images();
    }

    // 5) denial log stays bounded and clear_images() empties it.
    {
        auto c = std::make_shared<MyContainer>();
        c->set_base_url(dir.c_str());
        const size_t wsBefore = wsKb();
        for (int round = 0; round < 3; ++round) {
            for (int i = 0; i < 60; ++i) {
                const std::string u = "data:image/png;base64," +
                    std::string(1024 * 1024, 'A') + std::to_string(round * 1000 + i);
                c->load_image(u.c_str(), dir.c_str(), false);
            }
            CHECK(c->logged_image_denials() > 0);
            CHECK(c->logged_image_denials() <= MyContainer::kMaxLoggedImageDenials);
            CHECK(c->logged_image_denial_bytes() <= MyContainer::kMaxLoggedImageDenialBytes);
            c->clear_images();
            c->clear_text_width_cache();
            CHECK(c->logged_image_denials() == 0);
            CHECK(c->logged_image_denial_bytes() == 0);
            std::fprintf(stderr, "  [denial-log] round %d ws_delta=%zuKB\n",
                         round, wsKb() > wsBefore ? wsKb() - wsBefore : 0);
            CHECK(wsKb() - wsBefore < 64 * 1024);
        }
    }

    std::error_code ec;
    std::filesystem::remove_all(imageScratchDir(), ec);
    g_assetDir.clear();
}

int main() {
    std::fprintf(stderr, "sizeof(css_properties) = %zu\n", sizeof(css_properties));
    std::fprintf(stderr, "sizeof(element)        = %zu  (css is %.0f%% of a node)\n",
                 sizeof(element), 100.0 * (double)sizeof(css_properties) / (double)sizeof(element));

    // 4: the per-node constants quoted in the docs are still true.
    //
    // UPDATED 2026-10-20 (P0 css_properties sharing): m_css is no longer a value
    // member but a shared_ptr to an interned instance, so sizeof(element) DROPPED
    // by ~880 bytes and css_properties is no longer inside it. This check used to
    // assert v_el >= v_css ("css really is stored inline"); it is now inverted on
    // purpose, because shared storage is the new intended shape. If someone later
    // makes css_properties inline again, this turns red and the per-node numbers
    // in the header must be re-measured - exactly what the original guard wanted.
    //
    // sizeof() is a constant expression, so comparing it directly makes
    // MSVC warn C4127. The point of these three is the compile-time value,
    // so route it through a volatile read: same assertion, no warning, and
    // it documents that we mean the number, not a runtime property.
    volatile size_t v_css = sizeof(css_properties);
    volatile size_t v_el = sizeof(element);
    CHECK(v_css > 500);
    // A node now stores a pointer, not the whole style block.
    CHECK(v_el < v_css);
    // The element itself must stay in the "small object + pointer" shape: if it
    // grows back toward css_properties-sized (someone re-inlining m_css, or
    // stuffing a per-node style copy in for convenience), per-node cost and the
    // 740x amplification figure in the header are both wrong again.
    // Band, not an exact number: layout is ours to change, the *shape* is not.
    // Measured 160 bytes on MSVC x64 with css_properties shared (2026-10-23).
    //
    // This used to read `v_css * 100 / v_el >= 80`, which is a tautology the
    // moment v_el < v_css holds (620 >= 80 here): it could never fail, so it
    // was not a gate at all.
    CHECK(v_el >= 64);
    CHECK(v_el <= 512);

    g_nodes = 0;
    Measured m8 = measure(makeDoc(8 * 1024), 64 * 1024);
    g_nodes = 0;
    Measured m64 = measure(makeDoc(64 * 1024), 320 * 1024);

    // Scaling must stay linear in node count. Super-linear memory (a leak, or
    // a cache keyed by something that grows quadratically) breaks this; a
    // litehtml change that made memory sub-linear would too, and that would be
    // good news worth investigating rather than hiding.
    if (m8.nodes > 0 && m64.nodes > 0) {
        const double sizeRatio = (double)m64.mdBytes / (double)m8.mdBytes;
        const double nodeRatio = (double)m64.nodes / (double)m8.nodes;
        const double memRatio = (double)(m64.domKb ? m64.domKb : 1) / (double)(m8.domKb ? m8.domKb : 1);
        std::fprintf(stderr,
                     "\nscaling: md x%.1f, nodes x%.1f, dom-mem x%.1f\n",
                     sizeRatio, nodeRatio, memRatio);
        // Nodes must track input size closely.
        CHECK(nodeRatio > sizeRatio * 0.7);
        CHECK(nodeRatio < sizeRatio * 1.4);
        // Memory must track nodes (not blow past it).
        CHECK(memRatio < nodeRatio * 1.6);
    }

    test_image_budgets();

    int fails = test::failCount();
    std::fprintf(stderr, "\n%d checks, %d failures\n", test::checkCount(), fails);
    return fails ? 1 : 0;
}
