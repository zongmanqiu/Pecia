// UpdateDialog.h - the "Help > Check for Updates" page.
//
// One modal window holds the whole flow: current state, source picker,
// re-check, changelog, download progress and the update action. It replaces
// the old chain of "ConfirmDialog for the verdict + a second modal progress
// window", which could not show a changelog, could not switch source, and
// could not admit that its verdict came from a stale cache.
//
// Threading: the check and the download run on detached worker threads and
// marshal back with Fl::awake. `m_alive` is cleared when the window closes, so
// a late callback drops its result instead of touching a destroyed dialog or
// launching the updater script behind the user's back.
#pragma once

#include "DialogBase.h"

#include <FL/Fl.H>

#include <atomic>
#include <functional>
#include <memory>
#include <string>

#include "core/Updater.h"

class Theme;
class Config;
class HoverButton;
class Fl_Box;
class Fl_Group;
class Fl_Progress;
class SettingsChoice;
class MyContainer;    // mdview: litehtml document container
class ViewWidget;     // mdview: renders HTML through litehtml

class UpdateDialog : public DialogBase {
public:
    // confirmUnsaved runs before the process is handed to the updater script;
    // returning false cancels the update.
    UpdateDialog(const Theme *theme, int uiFontSize, Config *cfg,
                 std::function<bool()> confirmUnsaved);
    ~UpdateDialog() override;

    // Modal run loop (same shape as ConfirmDialog::run()). Shows whatever the
    // local manifest holds; the network is only touched by 联网检查.
    void run();

private:
    void startCheck();
    void applyCheckResult(const UpdateCheckResult &r);
    void startDownload();
    void launchDownloadedUpdate(const std::string &batPath,
                                const std::string &zipPath);
    void retryLastLaunch();

    void setStatus(const char *text);
    void renderManifest(const UpdateManifest &m);   // version fields + changelog
    void showCachedState();                         // the local manifest, no network
    void applyInstallability(bool newer);           // newer version + usable download URL
    void setInstallable(bool can);
    std::string downloadUrl() const;
    Fl_Color normalColour() const;
    Fl_Color dangerColour() const;
    void setBusy(bool busy);
    void setProgress(double frac, const std::string &text);
    void setTransferMode(bool on);   // gauge in/out + status text width
    void showNotes(const std::string &text);
    void finishFailure(const std::string &message);
    Fl_Color hintColour() const;

    void requestClose();

    static void cbRefresh(Fl_Widget *, void *);
    static void cbDownload(Fl_Widget *, void *);
    static void cbSource(Fl_Widget *, void *);
    static void cbClose(Fl_Widget *, void *);

    void onCaptionClose() FL_OVERRIDE { requestClose(); }

    Config                *m_cfg  = nullptr;
    std::function<bool()>  m_confirmUnsaved;
    UpdateManifest         m_manifest;      // what is currently displayed
    bool                   m_busy = false;  // a worker thread owns the UI
    bool                   m_canInstall = false;
    std::shared_ptr<std::atomic<bool>> m_alive = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<bool>> m_downloadCancel;
    std::string m_lastBatPath;
    std::string m_lastZipPath;

    Fl_Box          *m_status    = nullptr;
    Fl_Box          *m_curVer    = nullptr;
    Fl_Box          *m_mfVer     = nullptr;
    SettingsChoice  *m_source    = nullptr;
    // Full Markdown rendering via the same md4c -> HTML -> litehtml chain as
    // the editor's preview pane. Notes are pure text (no images), so we use
    // the synchronous ViewWidget directly - no PreviewPanel worker thread.
    std::shared_ptr<MyContainer> m_notesContainer;
    ViewWidget      *m_notes     = nullptr;
    Fl_Progress     *m_bar       = nullptr;   // gauge, visible only mid-transfer
    int              m_statusY  = 0;        // status row's y, for the resize
    HoverButton     *m_btnRefresh  = nullptr;
    HoverButton     *m_btnDownload = nullptr;
    HoverButton     *m_btnClose    = nullptr;

    // Fl_Widget::label() keeps the pointer, it does not copy - every label we
    // build at run time needs a member that outlives the call.
    std::string m_statusBuf;
    std::string m_curVerBuf;
    std::string m_mfVerBuf;
};
