// UpdateDialog.cpp - see UpdateDialog.h
#include "ui/UpdateDialog.h"

#include "ui/ThemeWidgets.h"
#include "ui/Layout.h"
#include "mdview/preprocess.h"   // md_to_html: Markdown -> HTML (md4c)
#include "mdview/container.h"    // MyContainer + ViewWidget (litehtml render)
#include "core/Config.h"
#include "core/I18n.h"
#include "core/Theme.h"
#include "core/Updater.h"
#include "core/OpLog.h"

#include <FL/Fl_Box.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Progress.H>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <cstdlib>
#include <ctime>
#include <thread>
#include <utility>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <shellapi.h>
#endif

namespace {

const int MARGIN   = 16;
const int GAP      = 8;
const int NOTES_H  = 202;  // grew by the height of the old bottom progress row
const int kStatusH = 40;   // two wrapped lines
const int kGaugeW  = 120;  // fixed column: the status text always starts after it
const int kGaugeH  = 18;

// One Fl::awake hop. `alive` is cleared when the window closes, so a worker
// that finishes afterwards drops its result instead of writing into a destroyed
// dialog - or, worse, launching the updater script on a user who walked away.

template <typename T>
struct Job {
    std::shared_ptr<bool> alive;
    UpdateDialog        *self;
    T                    payload;
};

// UI-side second line of defence for the download file name. core/Updater
// already rejects hostile manifest versions while parsing, but this layer is
// the one that builds the path on disk, so re-check the tag against a strict
// whitelist before it ever reaches a file API.
static std::string sanitizeVersionTag(const std::string &v) {
    std::string out;
    out.reserve(v.size());
    for (unsigned char c : v) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                        (c >= 'a' && c <= 'z') || c == '.' || c == '_' || c == '-';
        if (ok) out.push_back(static_cast<char>(c));
    }
    if (out.empty() || out == "." || out == ".." ||
        out.find("..") != std::string::npos)
        return std::string();
    return out;
}

} // namespace

UpdateDialog::UpdateDialog(const Theme *theme, int uiFontSize, Config *cfg,
                           std::function<bool()> confirmUnsaved)
    : DialogBase(560, 0, I18n::get("update.title"), theme, uiFontSize, ModalDialog),
      m_cfg(cfg), m_confirmUnsaved(std::move(confirmUnsaved)) {
    static const ThemeColors kFallback;
    const ThemeColors &tc = theme ? theme->colors() : kFallback;
    const int rowH = gBtnH;
    const int W = 560;

    begin();
    initShell(I18n::get("update.title"));

    int y = contentTop() + 14;

    // No news is just the text: the gauge only exists while something is
    // transferring (setTransferMode), so an idle row is a full-width line.
    // Fl_Progress draws label(), not value(), so an empty label gives a clean
    // gauge and the percentage stays in the text beside it.
    m_statusY = y;
    m_bar = new Fl_Progress(MARGIN, y + (kStatusH - kGaugeH) / 2, kGaugeW, kGaugeH);
    m_bar->box(FL_BORDER_BOX);
    m_bar->minimum(0.0);
    m_bar->maximum(1.0);
    m_bar->value(0.0);
    m_bar->selection_color(tc.highlight2);
    m_bar->color(tc.background1);
    m_bar->label("");
    m_bar->hide();

    m_status = new Fl_Box(MARGIN, y, W - 2 * MARGIN, kStatusH);
    m_status->box(FL_NO_BOX);
    m_status->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
    m_status->labelsize(uiFontSize);
    m_status->labelcolor(tc.text1);
    y += kStatusH + 10;

    // --- source + re-check: control column left-aligned right after its label ---
    const int lblW = 64;
    Fl_Box *srcLbl = new Fl_Box(FL_NO_BOX, MARGIN, y, lblW, rowH,
                                I18n::get("update.page.source"));
    srcLbl->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    srcLbl->labelsize(uiFontSize);
    srcLbl->labelcolor(tc.text1);

    m_source = new SettingsChoice(MARGIN + lblW, y, 110, rowH);
    // Same construction as ParamDialog's --!param dropdowns (the format every
    // Lua script's parameter dialog uses): flat field background + the themed
    // 1px outline. Without this FLTK's scheme paints a raised grey button.
    m_source->box(FL_BORDER_BOX);
    m_source->down_box(FL_BORDER_BOX);
    m_source->textsize(uiFontSize);
    m_source->color(tc.background1);
    m_source->selection_color(tc.highlight2);
    m_source->textcolor(tc.text1);
    m_source->add("Gitee");
    m_source->add("GitHub");
    m_source->value(cfg ? cfg->getUpdateSource() : 0);
    m_source->callback(cbSource, this);

    // Same look as SettingsDialog's "添加到“打开方式”菜单" button: chrome
    // background (background2) + highlight1 on hover, and no press-colour
    // override, so a click darkens the base like that button does.
    m_btnRefresh = new HoverButton(0, y, 0, rowH, I18n::get("update.page.refresh"));
    m_btnRefresh->color(tc.background2);
    m_btnRefresh->selection_color(tc.highlight1);
    m_btnRefresh->labelcolor(tc.text1);
    m_btnRefresh->labelsize(uiFontSize);
    m_btnRefresh->align(FL_ALIGN_CENTER | FL_ALIGN_INSIDE);
    m_btnRefresh->fit();
    m_btnRefresh->position(MARGIN + lblW + 110 + GAP * 2, y);
    m_btnRefresh->callback(cbRefresh, this);
    y += rowH + 8;

    // --- versions ---
    const int half = (W - 2 * MARGIN) / 2;
    m_curVer = new Fl_Box(FL_NO_BOX, MARGIN, y, half, rowH, nullptr);
    m_curVer->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    m_curVer->labelsize(uiFontSize);
    m_curVer->labelcolor(tc.text1);
    m_mfVer = new Fl_Box(FL_NO_BOX, MARGIN + half, y, half, rowH, nullptr);
    m_mfVer->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    m_mfVer->labelsize(uiFontSize);
    m_mfVer->labelcolor(tc.text1);
    y += rowH + 8;

    // --- changelog (scrollable: a release note is not a one-line message) ---
    Fl_Box *notesLbl = new Fl_Box(FL_NO_BOX, MARGIN, y, W - 2 * MARGIN, uiFontSize + 4,
                                  I18n::get("update.page.notes"));
    notesLbl->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    notesLbl->labelsize(uiFontSize);
    notesLbl->labelcolor(tc.text1);
    y += uiFontSize + 4 + 4;

    // Changelog: reuse the editor's Markdown renderer (md4c -> HTML ->
    // litehtml). Notes are plain text with no images, so we drive the
    // synchronous ViewWidget directly instead of spinning up a PreviewPanel
    // worker thread. Scrollbar colours follow the live theme.
    m_notesContainer = std::make_shared<MyContainer>();
    m_notesContainer->set_viewport_size(W - 2 * MARGIN, NOTES_H);
    m_notes = new ViewWidget(MARGIN, y, W - 2 * MARGIN, NOTES_H, m_notesContainer.get());
    m_notes->box(FL_BORDER_BOX);   // the themed 1px outline, like every input
    m_notes->setScrollbarColors(tc.background3, tc.background2);
    y += NOTES_H + 8;

    // --- footer: [更新][关闭]. The dismissive button stays rightmost, the
    //     same rule every other Pecia dialog follows.
    m_btnDownload = new HoverButton(0, 0, 0, rowH, I18n::get("update.page.download"));
    m_btnDownload->callback(cbDownload, this);
    m_btnClose = new HoverButton(0, 0, 0, rowH, I18n::get("update.page.close"));
    createDialogButtonBar(0, y, W, gBarH, tc, uiFontSize,
                          { m_btnDownload, m_btnClose }, MARGIN, GAP);
    m_btnClose->callback(cbClose, this);

    size(W, y + gBarH);
    end();
    finalizeShell();

    // Nothing is installable until a manifest says so. Availability is shown by
    // dimming the LABEL only (see setInstallable) - Fl_Widget::deactivate()
    // repaints the box with an opaque grey wash, and then the hover colour is
    // wrong too.
    setInstallable(false);
}

UpdateDialog::~UpdateDialog() {
    // Any worker still running sees this and drops its payload.
    *m_alive = false;
    if (m_downloadCancel) m_downloadCancel->store(true);
    // ViewWidget holds a raw MyContainer*, so it must die before the
    // shared_ptr container releases. Detach it from the group first (else the
    // group destructor would double-delete it), then destroy it here while
    // the container is still alive - same ordering rule as PreviewPanel::~.
    if (m_notes) {
        m_notes->clear();            // drop the litehtml doc + pending timers
        remove(m_notes);             // detach from Fl_Group
        delete m_notes;              // view dies while its container lives
        m_notes = nullptr;
    }
    // m_notesContainer releases here, after the view is gone.
}

void UpdateDialog::run() {
    position((Fl::w() - w()) / 2, (Fl::h() - h()) / 2);
    show();
    // Deliberately no network here: a user who just wants to read the release
    // notes of the version they already installed gets them from the local
    // manifest, and the last check's answer stays on disk until they ask again.
    showCachedState();
    while (shown()) Fl::wait();
}

void UpdateDialog::cbClose(Fl_Widget *, void *data) {
    static_cast<UpdateDialog *>(data)->requestClose();
}

void UpdateDialog::requestClose() {
    *m_alive = false;      // drop any in-flight worker result
    if (m_downloadCancel) m_downloadCancel->store(true);
    hide();
}

// The status line is one short string out of a fixed set of five (checking /
// check ok / check failed / local manifest / update failed), always red so it is
// findable at a glance. Nothing else goes here: the version fields and whether
// the update button is dimmed carry the rest, and an empty string means "no news".
void UpdateDialog::setStatus(const char *text) {
    m_statusBuf = text ? text : "";
    m_status->label(m_statusBuf.c_str());
    m_status->labelcolor(dangerColour());
    m_status->redraw();
}

void UpdateDialog::setBusy(bool busy) {
    m_busy = busy;
    Fl_Color fg = normalColour(), dim = hintColour();
    // Labels only: the click guards in startCheck()/startDownload()/cbSource()
    // are what actually block a second concurrent worker.
    m_btnRefresh->labelcolor(busy ? dim : fg);
    m_source->textcolor(busy ? dim : fg);
    m_btnRefresh->redraw();
    m_source->redraw();
    if (busy) setInstallable(false);
    else      setInstallable(m_canInstall);
}

void UpdateDialog::showNotes(const std::string &text) {
    if (!m_notes) return;

    // Full Markdown rendering through the same chain as the editor preview:
    // md_to_html (md4c) -> HTML -> litehtml layout in ViewWidget. Empty
    // build_dir + write_index=false mean no formula/image files and no
    // index.html write - the notes are pure text and stay fully in memory.
    const std::string html = md_to_html(text, "", "", nullptr, "", false,
                                        nullptr, false);
    m_notes->load_and_render(html);
}

// Show/hide the gauge and give the text back its full width. The text always
// starts at a fixed x in each mode, so a long translation never moves anything:
// idle it spans the row, transferring it begins right after the gauge.
void UpdateDialog::setTransferMode(bool on) {
    const int fullW = w() - 2 * MARGIN;
    const int textX = MARGIN + kGaugeW + GAP * 2;
    if (on) {
        m_bar->show();
        m_status->resize(textX, m_statusY, fullW - kGaugeW - GAP * 2, kStatusH);
    } else {
        m_bar->hide();
        m_bar->value(0.0);
        m_status->resize(MARGIN, m_statusY, fullW, kStatusH);
    }
    redraw();
}

void UpdateDialog::setProgress(double frac, const std::string &text) {
    if (frac < 0) frac = 0.0;
    m_bar->value(static_cast<float>(frac > 1.0 ? 1.0 : frac));
    m_bar->redraw();
    setStatus(text.c_str());
}

void UpdateDialog::finishFailure(const std::string &message) {
    setBusy(false);
    setTransferMode(false);     // nothing is transferring any more
    setStatus(message.c_str());
    // Re-evaluate instead of forcing the button dim: a failed download must be
    // retryable, and the manifest on screen still says "newer". After a failed
    // check the manifest is empty, so this resolves to "not installable".
    applyInstallability(compareVersions(PECIA_VERSION, m_manifest.version) > 0);
}

// ---------------------------------------------------------------------------
// Display helpers
// ---------------------------------------------------------------------------

Fl_Color UpdateDialog::normalColour() const {
    return theme() ? theme()->colors().text1 : FL_BLACK;
}

Fl_Color UpdateDialog::hintColour() const {
    return theme() ? theme()->colors().text2 : FL_GRAY;
}

Fl_Color UpdateDialog::dangerColour() const {
    return theme() ? theme()->colors().highlight3 : FL_RED;
}

// Availability is a LABEL colour, not a widget state: Fl_Widget::deactivate()
// repaints the box with an opaque grey wash, and then the hover fill is wrong
// too. The click guards in startCheck()/startDownload()/cbSource() are what
// actually block a second concurrent worker.
void UpdateDialog::setInstallable(bool can) {
    m_canInstall = can;
    m_btnDownload->labelcolor(can ? normalColour() : hintColour());
    m_btnDownload->redraw();
}

std::string UpdateDialog::downloadUrl() const {
    const bool github = m_source->value() == 1;
    const std::string &preferred = github ? m_manifest.urlGithub : m_manifest.urlGitee;
    if (!preferred.empty()) return preferred;
    // A manifest may publish only one mirror. Do not dim the button (or abort a
    // download) merely because the picker sits on the empty side.
    return github ? m_manifest.urlGitee : m_manifest.urlGithub;
}

// One printf-shaped helper, because the status line composes two of these.
// I18n values are DATA, never format strings: a translated "%" would make
// snprintf read garbage arguments. The translations end in a literal "%s"
// placeholder - strip it, then compose with a fixed literal format.
static std::string fmt(const char *key, const char *value) {
    std::string label = I18n::get(key);
    const std::string ph = "%s";
    const size_t pos = label.find(ph);
    if (pos != std::string::npos) label.erase(pos, ph.size());
    char buf[512];
    snprintf(buf, sizeof(buf), "%s%s", label.c_str(), value ? value : "");
    return buf;
}

void UpdateDialog::renderManifest(const UpdateManifest &m) {
    m_curVerBuf = fmt("update.page.current", PECIA_VERSION);
    m_curVer->label(m_curVerBuf.c_str());
    m_mfVerBuf = m.version.empty()
                     ? std::string(I18n::get("update.page.manifest_none"))
                     : fmt("update.page.manifest", m.version.c_str());
    m_mfVer->label(m_mfVerBuf.c_str());
    m_curVer->redraw();
    m_mfVer->redraw();
    // Release notes follow the UI language. Chinese is the source of truth, so
    // every language that has no translation yet reads the Chinese section
    // rather than nothing at all.
    const char *code = I18n::currentCode();
    const bool useEn = code && strncmp(code, "zh", 2) != 0 && !m.notesEn.empty();
    showNotes(useEn ? m.notesEn : m.notes);
}

// Two things make an update installable: a version newer than ours, and a URL
// for the source the user picked (no package hash - see core/Updater.h).
// A manifest we cannot act on is shown by keeping the update button dimmed, not
// by writing a sentence about it.
void UpdateDialog::applyInstallability(bool newer) {
    if (!newer) { setInstallable(false); return; }
    setInstallable(!downloadUrl().empty());
}

// What the last successful check left on disk. Two words say where it came from,
// which is also the honesty guard: a cached answer is never reported as "latest".
void UpdateDialog::showCachedState() {
    UpdateManifest m;
    long long age = -1;
    if (!readCachedManifest(m, age)) {
        m_manifest = UpdateManifest();
        renderManifest(m_manifest);
        setStatus("");
        setInstallable(false);
        return;
    }
    m_manifest = m;
    renderManifest(m);
    setStatus(I18n::get("update.page.local"));
    applyInstallability(compareVersions(PECIA_VERSION, m.version) > 0);
}

// ---------------------------------------------------------------------------
// Check
// ---------------------------------------------------------------------------

void UpdateDialog::startCheck() {
    if (m_busy || !m_cfg) return;
    char gb[512] = { 0 }, hb[512] = { 0 };
    m_cfg->getUpdateUrlGitee(gb, sizeof(gb));
    m_cfg->getUpdateUrlGithub(hb, sizeof(hb));
    const std::string g = gb, h = hb;
    const int source = m_source->value();

    setBusy(true);
    setStatus(I18n::get("update.page.checking"));

    std::shared_ptr<bool> alive = m_alive;
    // The worker body has its own catch-all; this one covers std::thread /
    // detach failing to start at all (rule: callbacks must never throw into
    // the FLTK event loop).
    try {
        std::thread([this, alive, source, g, h]() {
            try {
                UpdateCheckResult r = checkUpdate(PECIA_VERSION, g, h, source);
                auto *job = new Job<UpdateCheckResult>{ alive, this, r };
                Fl::awake([](void *d) {
                    auto *j = static_cast<Job<UpdateCheckResult> *>(d);
                    try {
                        if (*j->alive) j->self->applyCheckResult(j->payload);
                    } catch (...) {
                        if (*j->alive) j->self->finishFailure(
                            I18n::get("update.page.exception"));
                    }
                    delete j;
                }, job);
            } catch (...) {
                auto *job = new Job<std::string>{ alive, this,
                                                  I18n::get("update.page.failed") };
                Fl::awake([](void *d) {
                    auto *j = static_cast<Job<std::string> *>(d);
                    try {
                        if (*j->alive) j->self->finishFailure(j->payload);
                    } catch (...) {
                        opLog("UpdateDialog: failure callback exception");
                    }
                    delete j;
                }, job);
            }
        }).detach();
    } catch (...) {
        finishFailure(I18n::get("update.page.exception"));
    }
}

void UpdateDialog::applyCheckResult(const UpdateCheckResult &r) {
    // A new manifest invalidates any BAT/ZIP prepared for the previous one.
    m_lastBatPath.clear();
    m_lastZipPath.clear();
    setBusy(false);
    setTransferMode(false);     // a re-check ends any leftover transfer display
    m_manifest = r.manifest;
    renderManifest(m_manifest);

    if (!r.online && !r.fromCache) {
        setStatus(I18n::get("update.page.failed"));
        setInstallable(false);
        return;
    }
    // Whether there IS a newer version is readable in the 最新版 field and in the
    // update button; the line itself only says if the answer came from the
    // network or from the local manifest.
    setStatus(I18n::get(r.fromCache ? "update.page.local" : "update.page.ok"));
    // A fresh manifest may have come from the FALLBACK mirror (checkUpdate tries
    // the selected source first). Move the picker to the source that actually
    // answered; otherwise the download would use the URL that just failed.
    if (r.online && !r.fromCache) {
        m_source->value(r.sourceUsed);
        m_source->redraw();
        // value() 不触发 callback：镜像回退后的实际源必须显式持久化，
        // 否则下次检查仍从用户原来那个已失败的源开始。
        if (m_cfg) m_cfg->setUpdateSource(r.sourceUsed);
    }
    applyInstallability(r.hasUpdate);
}

// ---------------------------------------------------------------------------
// Download + verify + hand off to the updater script
// ---------------------------------------------------------------------------

void UpdateDialog::startDownload() {
    if (m_busy || !m_cfg) return;
    if (!m_lastBatPath.empty()) {
        retryLastLaunch();
        return;
    }
    if (!m_canInstall) return;
    const std::string url = downloadUrl();
    if (url.empty()) return;                            // belt and braces

    const std::string exeDir = getExeDirUtf8();
    std::string ver = sanitizeVersionTag(m_manifest.version);
    if (!ver.empty() && (ver[0] == 'v' || ver[0] == 'V')) ver.erase(0, 1);
    const std::string zipPath = exeDir + "Pecia_x64_" + ver + ".zip";
    // UI 是真正拼落盘文件名的一层：core/Updater 已在解析清单时过滤过一次，
    // 这里再做一次净化 + 最终路径校验，确保包只能落在 exeDir 内。
    if (ver.empty() ||
        zipPath.rfind(exeDir, 0) != 0 ||
        zipPath.find('\\', exeDir.size()) != std::string::npos ||
        zipPath.find('/', exeDir.size()) != std::string::npos) {
        finishFailure(I18n::get("update.page.updatefailed"));
        return;
    }

    setBusy(true);
    setTransferMode(true);
    setProgress(0.0, I18n::get("update.downloading"));

    std::shared_ptr<bool> alive = m_alive;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_downloadCancel = cancel;
    auto work = [this, alive, cancel, url, zipPath, exeDir]() {
        auto fail = [this, alive](const std::string &msg) {
            auto *job = new Job<std::string>{ alive, this, msg };
            Fl::awake([](void *d) {
                auto *j = static_cast<Job<std::string> *>(d);
                try {
                    if (*j->alive) j->self->finishFailure(j->payload);
                } catch (...) {
                    opLog("UpdateDialog: download failure callback exception");
                }
                delete j;
            }, job);
        };
        auto removePartial = [zipPath]() {
            try {
                std::error_code ec;
                std::filesystem::remove(
                    std::filesystem::u8path(zipPath), ec);
            } catch (...) {
                // Best-effort cleanup only; the transfer result is unchanged.
            }
        };

        try {
            auto progress = [this, alive](long long received, long long total) {
                auto *job = new Job<std::pair<long long, long long>>{
                    alive, this, { received, total } };
                Fl::awake([](void *d) {
                    auto *j = static_cast<Job<std::pair<long long, long long>> *>(d);
                    try {
                        if (*j->alive) {
                            const long long got = j->payload.first, all = j->payload.second;
                            char buf[96];
                            if (all > 0)
                                snprintf(buf, sizeof(buf), "%s  %.0f%%",
                                         I18n::get("update.downloading"), 100.0 * got / all);
                            else
                                snprintf(buf, sizeof(buf), "%s  %lld KB",
                                         I18n::get("update.downloading"), got / 1024);
                            // Translation is only a %s argument; fixed format.
                            j->self->setProgress(all > 0 ? (double)got / (double)all : -1.0, buf);
                        }
                    } catch (...) {
                        opLog("UpdateDialog: progress callback exception");
                    }
                    delete j;
                }, job);
            };

            if (cancel->load()) {
                removePartial();
                return;
            }
            if (!downloadFile(url, zipPath, progress, cancel.get())) {
                if (cancel->load() || !*alive) removePartial();
                fail(I18n::get("update.page.updatefailed"));
                return;
            }
            if (cancel->load() || !*alive) {
                removePartial();
                return;
            }

            const std::string batPath = exeDir + "pecia_update.bat";
            if (!writeUpdateBat(exeDir, zipPath, batPath)) {
                fail(I18n::get("update.page.updatefailed"));
                return;
            }
            if (cancel->load() || !*alive) {
                std::error_code ec;
                std::filesystem::remove(std::filesystem::u8path(batPath), ec);
                std::filesystem::remove(std::filesystem::u8path(zipPath), ec);
                return;
            }

            struct LaunchPayload {
                std::string bat;
                std::string zip;
            };
            auto *job = new Job<LaunchPayload>{
                alive, this, LaunchPayload{batPath, zipPath} };
            Fl::awake([](void *d) {
                auto *j = static_cast<Job<LaunchPayload> *>(d);
                UpdateDialog *self = j->self;
                const LaunchPayload paths = j->payload;
                const bool stillThere = *j->alive;
                delete j;
                if (!stillThere) return;   // user closed the window mid-download
                try {
                    self->launchDownloadedUpdate(paths.bat, paths.zip);
                } catch (...) {
                    self->finishFailure(I18n::get("update.page.exception"));
                }
            }, job);
        } catch (...) {
            fail(I18n::get("update.page.exception"));
        }
    };
    // Same guard as startCheck: a failing std::thread/detach must not throw
    // into the FLTK callback that called us.
    try {
        std::thread(work).detach();
    } catch (...) {
        finishFailure(I18n::get("update.page.exception"));
    }
}

namespace {

bool nonEmptyRegularFile(const std::string &utf8Path) {
    if (utf8Path.empty()) return false;
    std::error_code ec;
    const std::filesystem::path path = std::filesystem::u8path(utf8Path);
    if (!std::filesystem::is_regular_file(path, ec) || ec) return false;
    const auto size = std::filesystem::file_size(path, ec);
    return !ec && size > 0;
}

} // namespace

void UpdateDialog::retryLastLaunch() {
    if (m_busy || m_lastBatPath.empty()) return;
    if (!nonEmptyRegularFile(m_lastBatPath) ||
        !nonEmptyRegularFile(m_lastZipPath)) {
        m_lastBatPath.clear();
        m_lastZipPath.clear();
        finishFailure(I18n::get("update.page.updatefailed"));
        return;
    }
    launchDownloadedUpdate(m_lastBatPath, m_lastZipPath);
}

void UpdateDialog::launchDownloadedUpdate(const std::string &batPath,
                                          const std::string &zipPath) {
    if (!nonEmptyRegularFile(batPath) || !nonEmptyRegularFile(zipPath)) {
        m_lastBatPath.clear();
        m_lastZipPath.clear();
        finishFailure(I18n::get("update.page.updatefailed"));
        return;
    }
    m_lastBatPath = batPath;
    m_lastZipPath = zipPath;
    // Every launch/retry must re-check unsaved work; a first confirmation that
    // was cancelled must not make a later retry exit without saving.
    if (m_confirmUnsaved && !m_confirmUnsaved()) {
        setBusy(false);
        setTransferMode(false);
        applyInstallability(true);
        return;
    }
    // Updater's void launchUpdater() cannot report failure. Perform the same
    // ShellExecuteW here with an explicit result; on failure keep Pecia alive
    // and retain both BAT and ZIP so the user can retry without downloading.
    std::wstring wbat;
    int n = MultiByteToWideChar(CP_UTF8, 0, batPath.c_str(),
                                static_cast<int>(batPath.size()), nullptr, 0);
    if (n > 0) {
        wbat.resize(static_cast<size_t>(n));
        MultiByteToWideChar(CP_UTF8, 0, batPath.c_str(),
                            static_cast<int>(batPath.size()), &wbat[0], n);
    }
    HINSTANCE rc = wbat.empty() ? nullptr
        : ShellExecuteW(nullptr, L"open", wbat.c_str(), nullptr, nullptr, SW_HIDE);
    if (reinterpret_cast<INT_PTR>(rc) > 32) {
        requestClose();
        std::exit(0);
    }

    setBusy(false);
    setTransferMode(false);
    setStatus(I18n::getOr("update.page.launchfailed",
        "Could not start the updater. Pecia was not closed; try Update again."));
    applyInstallability(true);
    (void)zipPath; // retained deliberately for retry/troubleshooting
}

void UpdateDialog::cbRefresh(Fl_Widget *, void *data) {
    static_cast<UpdateDialog *>(data)->startCheck();
}

void UpdateDialog::cbDownload(Fl_Widget *, void *data) {
    static_cast<UpdateDialog *>(data)->startDownload();
}

void UpdateDialog::cbSource(Fl_Widget *, void *data) {
    auto *self = static_cast<UpdateDialog *>(data);
    if (self->m_busy || !self->m_cfg) return;
    self->m_cfg->setUpdateSource(self->m_source->value());
    // The source only decides WHICH URL a package would come from, so switching
    // it re-evaluates availability - it does not start a download or a check.
    if (self->m_manifest.version.empty()) return;
    self->applyInstallability(compareVersions(PECIA_VERSION,
                                              self->m_manifest.version) > 0);
}
