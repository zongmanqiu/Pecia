#pragma once
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

// 远程图片取回回调：把 url 的原始字节写到 dest，成功返回 true。
// 缺省实现 default_remote_fetch() 用 WinHTTP 同步 GET（不弹窗，内置 3 次重试
// 与 2xx 状态码校验）。测试注入假实现，避免门禁依赖真实网络。
using RemoteFetchFn = bool (*)(const std::string& url, const std::string& dest);

RemoteFetchFn default_remote_fetch();

// Hard cap for one downloaded image response (32 MiB). This bounds both the
// WinHTTP receive loop and disk staging; Content-Length is checked before
// creating the destination and actual bytes are checked again while reading.
constexpr unsigned long long kMaxRemoteImageBytes = 32ull * 1024 * 1024;

// URL → 本地文件名（沿用URL 里的原始文件名与真实扩展名，如
// "https://x/result.png" → "result.png"）。URL 本身没有可用名字时退回
// "image_<hash><ext>"。哈希前缀 "image_" 极少出现，仅作兜底。
//
// 预览容器下载远程图与导出时的本地化**必须用同一个函数**，否则两边命名
// 不一致，导出的目录里会出现"同一张图两个名字"，甚至互相覆盖。
// 返回空串表示这个 URL 推不出可靠的文件名（调用方应保持原样，别猜）。
std::string remote_image_file_name(const std::string& url);

// Assigns stable, readable asset names for one document/render. Repeated URLs
// reuse their first name; different URLs with the same basename get _2, _3...
// The allocator is thread-safe and can be shared by preview and export.
class RemoteImageNameAllocator {
public:
    std::string assign(const std::string& url);
    // Reserve a local/generated asset name as already taken. Used before
    // remote assignment so logo.png copied from the document cannot be
    // overwritten by https://other.example/logo.png. Returns false on a
    // duplicate reservation. Names are compared case-insensitively on Windows.
    bool reserve(const std::string& name);
    // Record every regular file already present in build_dir. A basename from
    // this scan is a collision guard, NOT proof that a remote URL owns the
    // file; allowUrlBase() must not release it.
    void reserveDirectory(const std::string& dir);
    // Retained for call-order compatibility. Existing URL mappings are
    // protected here; directory/local/explicit reservations are never
    // released merely because a URL has the same basename.
    void allowUrlBase(const std::string& url);
    // Reserve a document-relative local image reference only when it maps to
    // the output root. Nested paths keep their directories and do not claim
    // the same basename at the root. Dot segments are normalized lexically.
    void reserveLocalReference(const std::string& reference);
    bool isTaken(const std::string& name) const;
    void clear();
    // Stable copy for an asynchronous export. The live allocator may be
    // cleared by a later preview refresh; the export must keep the names that
    // belonged to the HTML it started with.
    std::shared_ptr<RemoteImageNameAllocator> fork() const;
private:
    mutable std::mutex m_mutex;
    std::map<std::string, std::string> m_byUrl;
    std::vector<std::string> m_taken;
    std::vector<std::string> m_explicitNames;
    std::vector<std::string> m_localNames;
    static std::string key(const std::string& name);
};

// 预览可识别/可解码的图片扩展名（png/jpg/jpeg/gif/svg/webp/bmp/ico/avif），
// 忽略 URL ?query / #fragment。保留旧名称供现有测试与悬停命中使用。
bool is_openable_image_name(const std::string& url_or_path);
bool is_preview_image_name(const std::string& url_or_path);
// 双击后交给系统默认程序的更严格白名单：SVG 被排除，因为外部浏览器/看图器
// 可能执行其中活动内容；内嵌 resvg 预览不受影响。
bool is_external_openable_image_name(const std::string& url_or_path);

// ---------------------------------------------------------------------------
// Persistent remote-image byte cache (preview fetch layer only)
//
// This cache is NOT the asset directory. The preview still materializes a
// normally-named file into its own asset dir (remote_image_file_name(url))
// before litehtml/browser/export see it. The cache only decides where the
// bytes come from, so every downstream contract (readable names, one copy in
// the asset dir, self-contained export) stays exactly as before.
//
// Files live in <exe>/temp/remote-cache/ as remote_<hash><ext>. They are
// deliberately not "pecia_img_*.img": the existing export gate asserts that
// the old intermediate cache never comes back. Directory mtime is touched on
// every hit so the existing 7-day temp cleanup keeps an actively used cache
// and removes an abandoned one -- no second cleanup timer is introduced.
// ---------------------------------------------------------------------------
constexpr int kRemoteImageCacheTtlSeconds = 60 * 60;   // 1 hour

std::string remote_image_cache_dir();
void remote_image_cache_setRootForTests(const std::string& root);
std::string remote_image_cache_file(const std::string& url);
void ensure_remote_image_cache_dir();

// Cache -> dest. Only a non-empty file younger than ttl_seconds is used.
// Hardlink first (same volume, no duplicate bytes), copy otherwise.
bool copy_remote_image_from_cache(const std::string& url, const std::string& dest,
                                  int ttl_seconds);

// Commit a completed download at `src` into the cache, then materialize it to
// `dest`. Always tries to produce `dest`; cache failures are non-fatal.
bool commit_remote_image_cache(const std::string& url, const std::string& src,
                               const std::string& dest);

// 把 html 里的远程 <img src> 改写为 build_dir 内的本地相对文件。
// fetch == nullptr：只复用 build_dir 里已有的文件，绝不触网 —— 用于渲染
// 路径（预览必须快，容器正在后台下载那些图）。
// fetch != nullptr：缺失的图当场下载后再改写；force_refresh=true 时每次重新
// 下载并原子覆盖，失败则保留远程 URL，不复用旧图。导出走强制刷新，预览保持复用。
// allocator：预览与导出传入同一个命名器，保证同 URL 同资产名；为空时使用本地临时命名器。
// 未取到 / 无可靠文件名 → 原样保留远程 URL（不做恶化）。
void localize_remote_images(std::string& html, const std::string& build_dir,
                            RemoteFetchFn fetch = nullptr,
                            bool force_refresh = false,
                            const std::atomic<bool>* cancelled = nullptr,
                            const std::shared_ptr<RemoteImageNameAllocator>& allocator = {});

// Runs localization on a worker; completion receives the rewritten HTML and
// whether cancellation won before the operation finished.
void localize_remote_images_async(
    std::string html, const std::string& build_dir, RemoteFetchFn fetch,
    const std::shared_ptr<std::atomic<bool>>& cancelled,
    std::function<void(std::string, bool)> done,
    const std::shared_ptr<RemoteImageNameAllocator>& allocator = {});

// 数一数 html 里还剩几个远程（http/https）<img src>。本地化之后这个数就是
// "页面里仍然依赖网络、离线打开会缺图"的图片数量，导出后据此如实告知用户。
int count_remote_image_srcs(const std::string& html);
