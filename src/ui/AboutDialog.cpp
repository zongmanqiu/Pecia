// AboutDialog.cpp - "About Pecia" dialog.
// Derived from DialogBase (same TitleBar/caption-button shell, border and
// theme as every other Pecia window). The whole content area is ONE
// self-drawn widget (AboutPanel) that paints every text element with fl_draw
// at explicit local coordinates - this avoids the multi-child / Fl_Box label
// alignment issues that previously made the About text spill or disappear.
#include "ui/AboutDialog.h"
#include "core/Theme.h"
#include "core/I18n.h"
#include "ui/DialogBase.h"
#include "ui/SmokeTest.h"

#include <FL/Fl_Widget.H>
#include <FL/Fl_PNG_Image.H>
#include <FL/Fl_SVG_Image.H>
#include <FL/Fl_Image_Surface.H>
#include <FL/fl_draw.H>
#include <FL/platform.H>

#if defined(_WIN32)
#include <shellapi.h>
#include <windows.h>
#include "resource.h"   // ID_QR_WECHAT / ID_QR_ALIPAY (embedded QR SVGs)
#endif

#include <cstring>
#include <string>
#include <vector>

namespace {

// Clickable repository row for the About dialog: "<localized prefix> Gitee |
// GitHub". The prefix is localized (it carries the language's own colon
// convention); the two repository names are brand names and stay as-is. Each
// name is its own hit region, so both URLs are reachable from the row.
class RepoLinksWidget : public Fl_Widget {
public:
    RepoLinksWidget(int X, int Y, int W, int H, const char *prefix,
                    const char *giteeUrl, const char *githubUrl, const Theme *theme)
        : Fl_Widget(X, Y, W, H), m_prefix(prefix ? prefix : ""), m_theme(theme) {
        box(FL_NO_BOX);
        m_link[0].label = "Gitee";
        m_link[0].url = giteeUrl ? giteeUrl : "";
        m_link[1].label = "GitHub";
        m_link[1].url = githubUrl ? githubUrl : "";
    }

    // Full row text as one string; AboutPanel::contentWidth() measures it so
    // the window is wide enough for the whole row. The leading space mirrors
    // the fixed prefix gap used by layout().
    static std::string fullLabel(const char *prefix) {
        return std::string(prefix ? prefix : "") + " Gitee | GitHub";
    }

    int handle(int event) override {
        switch (event) {
        case FL_ENTER:
        case FL_MOVE: {
            const int hit = hitAt(Fl::event_x());
            if (hit != m_hover) { m_hover = hit; redraw(); }
            return 1;
        }
        case FL_LEAVE:
            if (m_hover != -1) { m_hover = -1; redraw(); }
            return 1;
        case FL_PUSH:
            return 1;
        case FL_RELEASE: {
            if (!Fl::event_inside(this)) return 0;
            const int hit = hitAt(Fl::event_x());
#if defined(_WIN32)
            if (hit >= 0 && !m_link[hit].url.empty())
                ShellExecuteA(nullptr, "open", m_link[hit].url.c_str(), nullptr,
                              nullptr, SW_SHOWNORMAL);
#endif
            return 1;
        }
        }
        return 0;
    }
    void draw() override {
        fl_push_clip(x(), y(), w(), h());
        // Clear background first so antialiased text edges blend with a clean
        // surface instead of bleeding colors from the parent panel beneath.
        fl_rectf(x(), y(), w(), h(), m_theme ? m_theme->colors().background1 : FL_WHITE);
        const Fl_Color base = m_theme ? m_theme->colors().text1 : FL_BLACK;
        const Fl_Color hot = m_theme ? m_theme->colors().highlight3 : FL_BLUE;
        int tx = 0, ty = 0, segX[2] = {0, 0}, segW[2] = {0, 0};
        layout(&tx, &ty, segX, segW);
        fl_color(base);
        fl_draw(m_prefix.c_str(), tx, ty);
        for (int i = 0; i < 2; ++i) {
            if (i == 1) {
                fl_color(base);
                fl_draw(m_sep, segX[0] + segW[0], ty);
            }
            const Fl_Color col = (i == m_hover) ? hot : base;
            fl_color(col);
            fl_draw(m_link[i].label.c_str(), segX[i], ty);
            fl_line_style(FL_SOLID, 1);
            fl_color(col);
            fl_line(segX[i], ty + 2, segX[i] + segW[i], ty + 2);
            fl_line_style(0);
        }
        fl_pop_clip();
    }
    void setFontSize(int fs) { m_fs = fs; }
private:
    struct Link { std::string label, url; };
    // Centered row geometry; both draw() and hitAt() use this so the painted
    // links and their clickable regions can never drift apart. The prefix value
    // is trimmed by the I18n loader, so the space between the (language's own)
    // colon and "Gitee" is a fixed gap here rather than trailing whitespace.
    void layout(int *tx, int *ty, int segX[2], int segW[2]) const {
        fl_font(FL_HELVETICA, m_fs);
        const int pw  = (int)fl_width(m_prefix.c_str());
        const int lw0 = (int)fl_width(m_link[0].label.c_str());
        const int lw1 = (int)fl_width(m_link[1].label.c_str());
        const int sw  = (int)fl_width(m_sep);
        const int gap = 4;   // one space at 14px
        const int total = pw + gap + lw0 + sw + lw1;
        *tx = x() + (w() - total) / 2;
        *ty = y() + m_fs;
        segX[0] = *tx + pw + gap;
        segW[0] = lw0;
        segX[1] = segX[0] + lw0 + sw;
        segW[1] = lw1;
    }
    int hitAt(int px) const {
        int tx = 0, ty = 0, segX[2] = {0, 0}, segW[2] = {0, 0};
        layout(&tx, &ty, segX, segW);
        for (int i = 0; i < 2; ++i)
            if (px >= segX[i] && px < segX[i] + segW[i]) return i;
        return -1;
    }
    std::string m_prefix;
    const char *m_sep = " | ";
    Link m_link[2];
    const Theme *m_theme;
    int m_hover = -1;
    int m_fs = 14;
};

// Load an SVG QR code embedded as a Windows RCDATA resource (see pecia.rc and
// resource.h). Returns an Fl_SVG_Image built from the in-memory bytes, or
// nullptr if the resource is absent. Fl_SVG_Image copies the data internally,
// so the transient buffer does not need to outlive this call.
Fl_Image *loadImageResource(int resid) {
#if defined(_WIN32)
    HRSRC hrsc = FindResourceW(nullptr, MAKEINTRESOURCEW(resid), MAKEINTRESOURCEW(10)); // RT_RCDATA
    if (!hrsc) return nullptr;
    HGLOBAL hg = LoadResource(nullptr, hrsc);
    if (!hg) return nullptr;
    void *data = LockResource(hg);
    DWORD len = SizeofResource(nullptr, hrsc);
    if (!data || len == 0) return nullptr;
    Fl_SVG_Image *img = new Fl_SVG_Image(nullptr, static_cast<const unsigned char *>(data),
                                         static_cast<size_t>(len));
    // Construction fails silently into an empty image on a parse error.
    if (img->w() > 0) return img;
    delete img;
#endif
    return nullptr;
}

// Load exeDir/image/<base> as a Fl_Image*, trying .svg then .png. The caller
// passes the URL-encoded base name (no extension). Returns nullptr if absent.
Fl_Image *loadImageBase(const char *base) {
    if (!base || !*base) return nullptr;
    DWORD capacity = MAX_PATH;
    std::wstring exe;
    for (int attempt = 0; attempt < 8; ++attempt) {
        std::vector<wchar_t> buf(capacity, L'\0');
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), capacity);
        if (n == 0) return nullptr;
        if (n < capacity) {
            exe.assign(buf.data(), n);
            break;
        }
        if (capacity >= 32768) return nullptr;
        capacity *= 2;
    }
    wchar_t *slash = wcsrchr(exe.data(), L'\\');
    if (!slash) return nullptr;
    // Writing a NUL through data() does not shrink a std::wstring: the bytes
    // after it would survive and make exe + L"image\\..." point at the plain
    // exe directory instead of image/. Truncate the string itself.
    exe.resize(static_cast<size_t>(slash - exe.data()) + 1);
    const std::wstring baseWide(base, base + strlen(base));

    auto tryLoad = [&](const wchar_t *ext) -> Fl_Image * {
        std::wstring path = exe + L"image\\" + baseWide + ext;
        if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES)
            return nullptr;
        int n = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1,
                                    nullptr, 0, nullptr, nullptr);
        if (n <= 1) return nullptr;
        std::vector<char> narrow(static_cast<size_t>(n), '\0');
        if (WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1,
                                narrow.data(), n, nullptr, nullptr) <= 0)
            return nullptr;
        if (wcscmp(ext, L".svg") == 0) {
            Fl_SVG_Image *img = new Fl_SVG_Image(narrow.data());
            if (img->w() > 0) return img;
            delete img;
        } else {
            Fl_PNG_Image *img = new Fl_PNG_Image(narrow.data());
            if (img->w() > 0) return img;
            delete img;
        }
        return nullptr;
    };
    if (Fl_Image *img = tryLoad(L".svg")) return img;
    return tryLoad(L".png");
}

// Placeholder for a missing QR image.
Fl_Image *placeholderImage(const char *caption) {
    const int SZ = 200;
    Fl_Image_Surface surf(SZ, SZ);
    Fl_Surface_Device::push_current(&surf);
    fl_color(0xEC, 0xEC, 0xEC);
    fl_rectf(0, 0, SZ, SZ);
    fl_color(0xC0, 0xC0, 0xC0);
    fl_rect(0, 0, SZ, SZ);
    fl_color(0x9A, 0x9A, 0x9A);
    fl_font(FL_HELVETICA, 12);
    fl_draw(caption, 0, 0, SZ, SZ, FL_ALIGN_CENTER);
    Fl_Surface_Device::pop_current();
    return surf.image();
}

// The entire About content, self-drawn in one widget so nothing can drift.
// A single centered column of lines (empty entries = blank lines). The first
// non-empty line is the app title (large), the rest are body lines. QRs sit
// centered at the bottom. Width adapts to the widest line (with side padding),
// clamped to a minimum width that fits the QRs.
class AboutPanel : public Fl_Widget {
public:
    // Width / layout constants (referenced by AboutDialog for window sizing).
    static constexpr int kSidePad  = 10;   // min distance from left/right edges
    // QR image size / gap (must match draw). SVG images are pre-scaled to an
    // Fl_RGB_Image at this resolution so they render fully (Fl_SVG_Image's own
    // on-the-fly downscale can draw only part of the art).
    static constexpr int kQrSize = 160;
    // Gap between the two QR codes. Kept generous so one code is not
    // accidentally scanned while aiming at the other.
    static constexpr int kQrGap  = 28;
    // White frame thickness drawn around each QR so it stays distinct from
    // a dark theme background (the QR's white canvas blends into the panel
    // otherwise).
    static constexpr int kQrBorder = 2;
    // Minimum window width: must fit the two QRs (2 * kQrSize) plus the QR gap
    // plus kSidePad on each side.
    static constexpr int kMinW     = 2 * kQrSize + kQrGap + 2 * kSidePad;  // = 368
    static constexpr int kMinH     = 490;
    // Index (0-based) of the line reserved for the clickable repository
    // row. The text itself is empty - RepoLinksWidget is placed over it - so
    // both the panel layout and the widget must agree on this index.
    static constexpr size_t kUrlLineIndex = 6;
    // Desired breathing room between the QR block and the window's bottom
    // border line (used when computing the adaptive window height).
    static constexpr int kBottomPad = 5;

    AboutPanel(int X, int Y, int W, int H, const Theme *theme, int fs,
               std::vector<std::string> lines)
        : Fl_Widget(X, Y, W, H), m_theme(theme), m_fs(fs), m_lines(std::move(lines)) {
        box(FL_NO_BOX);
        m_qr0Name = "微信";
        m_qr1Name = "支付宝";
        m_qr0 = qrReady(ID_QR_WECHAT, "WeChatPay", m_qr0Name.c_str());
        m_qr1 = qrReady(ID_QR_ALIPAY, "ALiPay", m_qr1Name.c_str());
    }

    // Localized label drawn above each QR (wechatName / alipayName).
    void setQrCaptions(const char *wechat, const char *alipay) {
        if (wechat && *wechat) m_qr0Name = wechat;
        if (alipay && *alipay) m_qr1Name = alipay;
    }

    // Localized label of the clickable repository link. It is drawn by
    // UrlWidget rather than by draw(), so contentWidth() needs it here to
    // measure the widest line correctly.
    void setUrlLabel(const char *label) { m_urlLabel = label ? label : ""; }

    // Top Y (relative to the panel top) of line `index`, using exactly the
    // advance rules of draw(). AboutDialog positions UrlWidget with this, so
    // the widget can no longer drift when lines are added, the slogan is
    // empty, or the font size changes (it used to recompute Y by hand).
    int lineTopY(size_t index) const {
        int y = 12;   // top padding (matches draw()'s starting offset)
        for (size_t i = 0; i < index && i < m_lines.size(); ++i) {
            if (m_lines[i].empty()) {
                y += 2 * (m_fs / 2 + 4);
                continue;
            }
            y += ((i == 0) ? m_fs + 14 : m_fs) + 8;
        }
        return y;
    }

    ~AboutPanel() override {
        delete m_qr0;
        delete m_qr1;
    }

    // Build a raster that draws correctly at kQrSize: SVG -> pre-rasterized at
    // kQrSize (resize() forces the nanosvg rasterization to that resolution,
    // so drawing it is 1:1 and complete); PNG -> as-is; missing -> placeholder.
    // Prefers the QR SVG embedded in the exe (resid) and falls back to an
    // exe-adjacent image/<base> file for compatibility.
    static Fl_Image *qrReady(int resid, const char *base, const char *caption) {
        Fl_Image *img = loadImageResource(resid);
        if (img) {
            if (dynamic_cast<Fl_SVG_Image *>(img)) {
                static_cast<Fl_SVG_Image *>(img)->resize(kQrSize, kQrSize);
            }
            return img;
        }
        img = loadImageBase(base);
        if (img) {
            if (dynamic_cast<Fl_SVG_Image *>(img)) {
                static_cast<Fl_SVG_Image *>(img)->resize(kQrSize, kQrSize);
            }
            return img;
        }
        return placeholderImage(caption);
    }

    // Widest line (pixels) at the current font. Called at show time when the
    // graphics context is ready so fl_measure is reliable.
    int contentWidth() const {
        fl_font(FL_HELVETICA, m_fs);
        int maxW = 0;
        for (const auto &s : m_lines) {
            int tw = 0, th = 0;
            fl_measure(s.c_str(), tw, th);
            if (tw > maxW) maxW = tw;
        }
        // Account for the URL hyperlink width (drawn by UrlWidget, not in m_lines)
        if (!m_urlLabel.empty()) {
            int urlW = 0, urlH = 0;
            fl_measure(m_urlLabel.c_str(), urlW, urlH);
            if (urlW > maxW) maxW = urlW;
        }
        return maxW + 2 * kSidePad;
    }

    // Height of the content (relative to the panel top = top padding + text
    // lines + QR block), mirroring the exact layout advance logic in draw().
    // Used by centerAndShow() to size the window so a fixed bottom margin is
    // kept whatever the font size / title bar height.
    int contentHeight() const {
        // Same advance rules as draw() via lineTopY() - one source of truth.
        int y = lineTopY(m_lines.size());
        if (m_qr0 && m_qr1) {
            // qy = (y at end of last line) + m_fs + 8, then the QR box height.
            y += m_fs + 8 + kQrSize;
        }
        return y;
    }

    void draw() FL_OVERRIDE {
        fl_push_clip(x(), y(), w(), h());
        const int cx = x() + w() / 2;
        int y = this->y() + 12;

        fl_font(FL_HELVETICA, m_fs);
        for (size_t i = 0; i < m_lines.size(); ++i) {
            const std::string &s = m_lines[i];
            if (s.empty()) {
                y += 2 * (m_fs / 2 + 4);   // a blank gap worth two empty lines
                continue;
            }
            // First line = app title (large, bold); rest body text.
            bool isTitle = (i == 0);
            fl_font(isTitle ? FL_HELVETICA_BOLD : FL_HELVETICA,
                    isTitle ? m_fs + 14 : m_fs);
            fl_color(m_theme ? m_theme->colors().text1 : FL_BLACK);
            fl_draw(s.c_str(), cx - (int)fl_width(s.c_str()) / 2, y + (isTitle ? m_fs + 14 : m_fs));
            y += (isTitle ? m_fs + 14 : m_fs) + 8;   // line height + small gap
        }

        // Two QR images side by side, centered at the bottom, each with a
        // caption above it (clipped to the panel).
        if (m_qr0 && m_qr1) {
            const int totalW = 2 * kQrSize + kQrGap;
            int x0 = x() + (w() - totalW) / 2;
            if (x0 >= x() && x0 + totalW <= x() + w()) {
                // No blank gap between the sponsor line and the QR captions;
                // the captions sit directly on the following line.
                fl_font(FL_HELVETICA, m_fs);
                fl_color(m_theme ? m_theme->colors().text1 : FL_BLACK);
                int cap0 = (int)fl_width(m_qr0Name.c_str());
                fl_draw(m_qr0Name.c_str(), x0 + kQrSize / 2 - cap0 / 2, y + m_fs);
                int cap1 = (int)fl_width(m_qr1Name.c_str());
                fl_draw(m_qr1Name.c_str(), x0 + kQrSize + kQrGap + kQrSize / 2 - cap1 / 2, y + m_fs);
                int qy = y + m_fs + 8;   // images below the captions
                // Draw each QR with a white frame (kQrBorder px) around it so
                // the code stays distinct on a dark theme background. The
                // white frame box is kQrSize + 2*kQrBorder, and the QR art
                // (kQrSize) sits centred inside it.
                const int frame0x = x0 - kQrBorder;
                const int frame1x = x0 + kQrSize + kQrGap - kQrBorder;
                const int frameY = qy - kQrBorder;
                const int frameSz = kQrSize + 2 * kQrBorder;
                fl_draw_box(FL_FLAT_BOX, frame0x, frameY, frameSz, frameSz, FL_WHITE);
                fl_draw_box(FL_FLAT_BOX, frame1x, frameY, frameSz, frameSz, FL_WHITE);
                m_qr0->draw(x0, qy, kQrSize, kQrSize, 0, 0);
                m_qr1->draw(x0 + kQrSize + kQrGap, qy, kQrSize, kQrSize, 0, 0);
            }
        }
        fl_pop_clip();
    }

private:
    const Theme *m_theme;
    int m_fs;
    std::vector<std::string> m_lines;
    Fl_Image *m_qr0 = nullptr;
    Fl_Image *m_qr1 = nullptr;
    std::string m_qr0Name, m_qr1Name;
    std::string m_urlLabel;   // repository link text (measured by contentWidth)
};

// The dialog itself.
class AboutDialog : public DialogBase {
public:
    AboutDialog(const Theme *theme, int uiFontSize)
        : DialogBase(AboutPanel::kMinW, 520, I18n::get("menu.help.about"),
                     theme, uiFontSize, ModalDialog) {
        begin();
        initShell(I18n::get("menu.help.about"));

        const int fs = uiFontSize ? uiFontSize : 14;
        const int W = AboutPanel::kMinW;
        const int H = AboutPanel::kMinH;

        // "app.name" 在 16 份语言文件中都不存在；直接用产品名常量，
        // 不为一句品牌名新增 16 个键（其它回退逻辑保持不变）。
        std::string title = "Pecia";
// PECIA_VERSION comes from CMake (main target only). test_ui_smoke also
// compiles this file, so fall back when the macro is absent.
#ifndef PECIA_VERSION
#define PECIA_VERSION "0.0.0"
#endif
        title += " " PECIA_VERSION;
        const char *tagRaw = I18n::get("about.tagline");
        std::string slogan = (tagRaw && *tagRaw && strcmp(tagRaw, "about.tagline") != 0)
                                 ? std::string(tagRaw) : "";
        bool zh = I18n::currentCode() && strcmp(I18n::currentCode(), "zh-CN") == 0;
        std::string copyright = zh ? "Copyright © 2026 邱宗满"
                                   : "Copyright © 2026 Qiu Zongman";
        std::string license = I18n::getOr("about.licenseLine", "Licensed under AGPL-3.0");
        // Both repositories are reachable from the one row: Gitee is primary,
        // GitHub is its automatic mirror.
        const std::string repoGitee = "https://gitee.com/qiuzongman/pecia";
        const std::string repoGithub = "https://github.com/zongmanqiu/Pecia";
        const char *donateRaw = I18n::get("about.donate");
        std::string donate = (donateRaw && *donateRaw && strcmp(donateRaw, "about.donate") != 0)
                                 ? std::string(donateRaw) : "";

        std::vector<std::string> lines = {
            title,      // 1. name + version
            slogan,     // 2. slogan
            "",         // 3. blank
            copyright,  // 4. copyright w/ author
            license,    // 5. license
            "",         // 6. blank
            "",         // 7. URL link placeholder (drawn by UrlWidget)
            "",         // 8. blank
            donate,     // 9. sponsor
        };

        m_panel = new AboutPanel(0, TITLE_H, W, H - TITLE_H, theme, fs, std::move(lines));
        m_panel->setQrCaptions(I18n::getOr("about.wechat", "微信"),
                               I18n::getOr("about.alipay", "支付宝"));

        // Clickable repository row. Y comes from AboutPanel's own layout math
        // (lineTopY) instead of being recomputed here, so it stays on the
        // drawn line even if lines are added or the slogan is empty.
        {
            const char *repoPrefix = I18n::getOr("about.project", "项目仓库：");
            const std::string rowLabel = RepoLinksWidget::fullLabel(repoPrefix);
            m_panel->setUrlLabel(rowLabel.c_str());
            m_urlWidget = new RepoLinksWidget(0,
                                              TITLE_H + m_panel->lineTopY(AboutPanel::kUrlLineIndex),
                                              W, fs + 8, repoPrefix,
                                              repoGitee.c_str(), repoGithub.c_str(), theme);
            m_urlWidget->setFontSize(fs);
        }

        end();
        finalizeShell();
        // The panel is explicitly resized to the full window width inside
        // centerAndShow(); do NOT attach it as the window resizable, otherwise
        // shrinking the window in centerAndShow() would also shrink the panel
        // and leave it narrower than the window (content off-centre).
    }

    ~AboutDialog() override = default;

    void centerAndShow() {
        // Fit the window width to the widest line (measured once the graphics
        // context is ready), clamped to a minimum that keeps the QRs tidy and
        // a side margin from the window edges.
        int want = m_panel ? m_panel->contentWidth() : 0;
        int newW = want > 0 ? want : AboutPanel::kMinW;
        if (newW < AboutPanel::kMinW) newW = AboutPanel::kMinW;
        // Reference the modal 1px border: the content sits 1px inside the
        // window, so the panel spans the full width to keep every line and the
        // QR block centered on the true window centre.
        const int bd = 1;
        // Size the height from the actual content so the bottom margin stays a
        // small fixed value regardless of the ui font size / title bar height.
        const int bottomPad = AboutPanel::kBottomPad;
        const int ch = m_panel ? m_panel->contentHeight() : AboutPanel::kMinH;
        const int newH = ch + bottomPad + TITLE_H + 2 * bd;
        m_panel->resize(bd, TITLE_H, newW - 2 * bd, newH - TITLE_H - bd);
        if (m_urlWidget) m_urlWidget->resize(0, m_urlWidget->y(), newW, m_urlWidget->h());
        size(newW, newH);
        position((Fl::w() - newW) / 2, (Fl::h() - newH) / 2);
        show();
    }

private:
    AboutPanel *m_panel = nullptr;
    RepoLinksWidget *m_urlWidget = nullptr;
};

} // namespace

void showAboutDialog(const Theme *theme, int uiFontSize) {
    if (!theme) return;
    AboutDialog dlg(theme, uiFontSize);
    dlg.centerAndShow();
#if defined(_WIN32)
    HWND hwnd = fl_xid(&dlg);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, GetWindowLongPtrW(hwnd, GWL_EXSTYLE) | WS_EX_APPWINDOW);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
#endif
    if (ui::g_smokeMode) { dlg.hide(); return; }   // smoke test: build+show only
    while (dlg.shown()) Fl::wait();
}
