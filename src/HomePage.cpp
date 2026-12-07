/* Copyright 2022 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

#include "base/Base.h"
#include "base/AutoWin.h"
// #include "base/ScopedWin.h"
#include "base/Http.h"
#include "base/File.h"
#include "base/Pixmap.h"
#include "base/Win.h"
#include "gui/Dpi.h"
#include "base/UITask.h"

#include "gui/UIModels.h"
#include "gui/Layout.h"
#include "gui/win/WinGui.h"
#include "gui/win/WebView.h"
#include "gui/PlatformFont.h"
#include "gui/Gfx.h"
#include "gui/GuiColors.h"
#include "gui/VirtCtrl.h"
#include "gui/VirtHost.h"

#include "Settings.h"
#include "DocController.h"
#include "SumatraConfig.h"
#include "FileHistory.h"
#include "SumatraPDF.h"
#include "MainWindow.h"
#include "Commands.h"
#include "Accelerators.h"
#include "CommandPalette.h"
#include "FilterHighlightDraw.h"
#include "FileThumbnails.h"
#include "Menu.h"
#include "Translations.h"
#include "Version.h"
#include "Theme.h"
#include "AppSettings.h"
#include "AppTools.h"
#include "DarkMode.h"
#include "SvgIcons.h"
#include "PagePosition.h"
#include "IssueReport.h"
#include "ServerFiles.h"
#include "HomePage.h"
#include "HomePageCommon.h"

// Opens a URL from tip markup.
static void OpenTipUrl(Str url) {
    // documentation links open in the embedded manual browser
    if (!MaybeLaunchDocumentation(url)) {
        SumatraLaunchBrowser(url);
    }
}

static TempStr TipCommandShortcutTemp(Str cmdName) {
    int cmdId = GetCommandIdByName(cmdName);
    if (cmdId <= 0) {
        return {}; // not a command: the markup stays literal text
    }
    TempStr accel = AppendAccelKeyToMenuStringTemp(StrL(""), cmdId);
    if (len(accel) == 0 || !*accel.s) {
        return str::DupTemp(cmdName); // a command, but unbound
    }
    // AppendAccelKeyToMenuStringTemp prepends a tab.
    if (accel.s[0] == '\t') {
        return Str(accel.s + 1);
    }
    return accel;
}

// Parse command links with arguments so FrameOnCommand receives a CustomCommand.
static void RunTipCommand(HWND hwnd, Str cmd) {
    CustomCommand* custom = CreateCommandFromDefinition(cmd);
    if (custom) {
        HwndSendCommand(hwnd, custom->id);
        return;
    }
    int cmdId = GetCommandIdByName(cmd);
    if (cmdId > 0) {
        HwndSendCommand(hwnd, cmdId);
    }
}

struct TipHookInstaller {
    TipHookInstaller() {
        gTipOpenUrl = OpenTipUrl;
        gTipCommandShortcutTemp = TipCommandShortcutTemp;
        gTipRunCommand = RunTipCommand;
    }
};
static TipHookInstaller gTipHookInstaller;

// transfer-list UI constants, kept from the localsend branch
static AtomicBool gTransferRepaintPending = 0;
#define kHomeTransferListRowDy DpiScale(28)
constexpr int kThumbnailDx = 120;
constexpr int kThumbnailDy = 170;
static void ClearHomeLayoutCache(MainWindow*);

// the About box: the brand over the version, the link rows, and the footer
constexpr int kAboutBoxDx = 380;
constexpr int kAboutPadTop = 28;
constexpr int kAboutPadSide = 32;
constexpr int kAboutPadBottom = 24;
constexpr int kAboutVersionGap = 2;
// About links: the underline just below the baseline, clear of descenders
constexpr int kAboutLinkUnderlineDy = -1;
constexpr int kAboutGroupGap = 22;
constexpr int kAboutRowGap = 7;
constexpr int kAboutColGap = 20;
constexpr int kAboutFootRowGap = 10;
constexpr int kAboutSoftwareGap = 4;
constexpr int kAboutTextFontSize = 13;
constexpr int kAboutMetaFontSize = 12;

constexpr int kInnerPadding = 8;
// the home page brand: five stripes in the logo colors and the name
static const Str kHomeBrandFont = StrL("Segoe UI Semibold");
constexpr int kHomeBrandFontSize = 15;
constexpr int kHomeBrandStripeDx = 3;
constexpr int kHomeBrandStripeDy = 16;
constexpr int kHomeBrandStripeGap = 2;
constexpr int kHomeBrandGap = 10;

constexpr int kLayoutLtr = 0;

static ATOM gAtomAbout;
static HWND gHwndAbout;
static VirtRoot* gAboutRoot = nullptr;
static Tooltip* gAboutTooltip = nullptr;

// one row of the About screen's two-column table
struct AboutRow {
    Str leftTxt;
    Str rightTxt;
    Str url;
};

static AboutRow gAboutRows[] = {
    {StrL("manual"), StrL("SumatraPDF manual"), StrL("https://www.sumatrapdfreader.org/docs/SumatraPDF-documentation")},
    {StrL("version history"), StrL("What's new"), StrL("https://www.sumatrapdfreader.org/docs/Version-history")},
    {StrL("website"), StrL("SumatraPDF website"), Str(kWebsiteURL)},
    {StrL("forums"), StrL("SumatraPDF forums"), StrL("https://github.com/sumatrapdfreader/sumatrapdf/discussions")},
    {StrL("licenses"), StrL("Various Open Source"),
     StrL("https://github.com/sumatrapdfreader/sumatrapdf/blob/master/AUTHORS")},
    // filled in by AboutSourceRow()
    {StrL("source"), {}, {}},
    {StrL("more software by me"), StrL("Sumatra File Manager"), StrL("https://sumatrafilemanager.com")},
    {{}, StrL("Sumatra File Manager Web"), StrL("https://web.sumatrafilemanager.com")},
    {{}, {}, {}}};

// the rows from kAboutSoftwareRow on are the other software, in the footer
constexpr int kAboutSoftwareEnd = dimofi(gAboutRows) - 1;
constexpr int kAboutSoftwareRow = kAboutSoftwareEnd - 2;
constexpr int kAboutSourceRow = kAboutSoftwareRow - 1;

// The About box, the same in the About window, the home page's dropdown and
// the About page, including its issue-reporting and software links.
// Rows with a url are VirtLink (hit-testing, hand cursor, tooltip)
static Kind kindAboutCtrl = "aboutCtrl";

struct SumatraLogo;

struct AboutCtrl : VirtCtrl {
    SumatraLogo* logo = nullptr;
    VirtText* version = nullptr;
    Vec<VirtText*> labels;
    Vec<VirtText*> values;
    VirtLink* reportLinks[2]{};
    VirtText* softwareHeader = nullptr;
    Vec<VirtLink*> softwareLinks;
    // "Show frequently read", bottom right of the About page (not the window)
    VirtLink* showFreqRead = nullptr;
    // the dropdown has a hairline around it; the window and the page don't
    bool withBorder = false;

    // geometry, computed by UpdateLayout()
    Rect aboutRect;

    AboutCtrl();
    void Sync();
    void UpdateLayout(Rect clientRc);
    void Paint(VirtPaintCtx&) override;
};

static void OpenAboutUrl(VirtMouseEvent* ev) {
    auto* link = (VirtLink*)ev->target;
    OpenTipUrl(link->target);
}

constexpr Color kCol1 = MkRgb(196, 64, 50);
constexpr Color kCol2 = MkRgb(227, 107, 35);
constexpr Color kCol3 = MkRgb(93, 160, 40);
constexpr Color kCol4 = MkRgb(69, 132, 190);
constexpr Color kCol5 = MkRgb(112, 115, 207);
constexpr Color kColStart = MkRgb(0x3b, 0x82, 0xf6);
constexpr Color kColEnd = MkRgb(0x34, 0xd3, 0x99);

static Kind kindSumatraLogo = "sumatraLogo";

// the brand: the five logo colors as stripes before the app name in the
// window's text color
struct SumatraLogo : VirtCtrl {
    PlatformFont* font = nullptr; // not owned

    SumatraLogo();
    Size GetIdealSize() override;
    void Paint(VirtPaintCtx&) override;
};

SumatraLogo::SumatraLogo() {
    kind = kindSumatraLogo;
    flags |= vwfNoHitTest;
}

static int HomeBrandStripesDx() {
    return (5 * DpiScale(kHomeBrandStripeDx)) + (4 * DpiScale(kHomeBrandStripeGap));
}

static PlatformFont* HomeBrandFont() {
    return GetUserGuiFont(kHomeBrandFont, DpiScale(kHomeBrandFontSize));
}

Size SumatraLogo::GetIdealSize() {
    Size sz = PlatformFontMeasureText(font, StrL(kAppName));
    sz.dx += HomeBrandStripesDx() + DpiScale(kHomeBrandGap);
    sz.dy = std::max(sz.dy, DpiScale(kHomeBrandStripeDy));
    return sz;
}

void SumatraLogo::Paint(VirtPaintCtx& ctx) {
    static Color cols[] = {kCol1, kCol2, kCol3, kCol4, kCol5};
    Size txtSize = PlatformFontMeasureText(font, StrL(kAppName));
    Rect r = ctx.bounds;
    int stripeDx = DpiScale(kHomeBrandStripeDx);
    int stripeDy = DpiScale(kHomeBrandStripeDy);
    int x = r.x;
    int y = r.y + ((r.dy - stripeDy) / 2);
    for (int i = 0; i < 5; i++) {
        ctx.gfx->FillRect({x, y, stripeDx, stripeDy}, cols[i]);
        x += stripeDx + DpiScale(kHomeBrandStripeGap);
    }
    x = r.x + HomeBrandStripesDx() + DpiScale(kHomeBrandGap);
    Rect rcName(x, r.y + ((r.dy - txtSize.dy) / 2), txtSize.dx, txtSize.dy);
    ctx.gfx->DrawText(StrL(kAppName), rcName, 0, font, ThemeWindowTextColor());
}

// the About screen's virtual controls for one HWND. Positions come from
// AboutCtrl::UpdateLayout(), so the root must not run a layout of its own
static AboutCtrl* EnsureAboutCtrl(VirtRoot** rootPtr, HWND hwnd, Rect clientRc) {
    VirtRoot* root = *rootPtr;
    if (!root) {
        root = new VirtRoot(hwnd);
        *rootPtr = root;
    }
    if (!IsVirtCtrlOfKind(root->owned, kindAboutCtrl)) {
        root->SetChild(new AboutCtrl());
    }
    root->bounds = clientRc;
    root->needsLayout = false;
    auto* about = (AboutCtrl*)root->owned;
    about->SetBounds(clientRc);
    return about;
}

static PlatformFont* HomePageFont(int size);

static void OnAboutReport(VirtMouseEvent* ev) {
    HWND hwnd = ev->target->GetHwnd();
    MainWindow* win = FindMainWindowByHwnd(hwnd);
    if (!IsMainWindowValidAndNotClosing(win)) {
        return;
    }
    if (hwnd == gHwndAbout) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    HwndPostCommand(win->hwndFrame, ev->target->id);
}

AboutCtrl::AboutCtrl() {
    kind = kindAboutCtrl;
    flags |= vwfNoHitTest;
    logo = new SumatraLogo();
    AddChild(logo);
    version = new VirtText({});
    AddChild(version);
    auto addReportLink = [&](int cmdId, Str name) {
        auto* link = new VirtLink(Tr(GetCommandDescription(cmdId)));
        link->id = cmdId;
        link->name = name;
        link->withUnderline = true;
        link->underlineOffsetY = kAboutLinkUnderlineDy;
        link->onClick = MkFunc1Void(OnAboutReport);
        AddChild(link);
        return link;
    };
    reportLinks[0] = addReportLink(CmdReportBug, StrL("aboutReportBug"));
    reportLinks[1] = addReportLink(CmdRequestFeature, StrL("aboutRequestFeature"));
    AboutRow& software = gAboutRows[kAboutSoftwareRow];
    softwareHeader = new VirtText(software.leftTxt);
    AddChild(softwareHeader);
    for (int i = kAboutSoftwareRow; i < kAboutSoftwareEnd; i++) {
        auto* link = new VirtLink(gAboutRows[i].rightTxt);
        link->SetTarget(gAboutRows[i].url);
        link->SetTooltip(gAboutRows[i].url);
        link->withUnderline = true;
        link->underlineOffsetY = kAboutLinkUnderlineDy;
        link->onClick = MkFunc1Void(OpenAboutUrl);
        AddChild(link);
        VecAppend(softwareLinks, link);
    }
}

// the dropdown's frame
void AboutCtrl::Paint(VirtPaintCtx& ctx) {
    Rect r = aboutRect;
    if (r.IsEmpty()) {
        return;
    }
    ctx.gfx->FillRect(r, ThemeMainWindowBackgroundColor());
    if (withBorder) {
        ctx.gfx->DrawRect(r, ThemeEdgeColor());
    }
}

// build the rows once, then keep text, fonts and colors in step with the theme
// and the DPI. Sizing happens in UpdateLayout(), which measures what we set here
void AboutCtrl::Sync() {
    int n = kAboutSoftwareRow;
    bool canAccessDisk = CanAccessDisk();
    if (len(labels) == 0) {
        AboutRow* source = &gAboutRows[kAboutSourceRow];
        AboutSourceRow(&source->rightTxt, &source->url);
        for (int i = 0; i < n; i++) {
            AboutRow* el = &gAboutRows[i];
            auto* label = new VirtText(el->leftTxt);
            label->align = VirtTextAlign::Right;
            AddChild(label);
            VecAppend(labels, label);
            auto* link = new VirtLink(el->rightTxt);
            link->SetTarget(el->url);
            link->SetTooltip(el->url);
            link->underlineOffsetY = kAboutLinkUnderlineDy;
            link->onClick = MkFunc1Void(OpenAboutUrl);
            AddChild(link);
            VecAppend(values, link);
        }
    }

    logo->font = HomeBrandFont();
    PlatformFont* fontText = HomePageFont(kAboutTextFontSize);
    PlatformFont* fontMeta = HomePageFont(kAboutMetaFontSize);
    Color colText = ThemeWindowTextColor();
    Color colMuted = ThemeWindowDarkerTextColor();

    version->SetText(AboutVersionLineTemp());
    version->font = fontMeta;
    version->SetColor(kColText, colMuted);

    // a link only when the url can be opened: without disk access it is text
    auto syncLink = [&](VirtText* link) {
        link->font = fontText;
        link->SetColor(kColText, colText);
        link->underlineColor = colMuted;
        link->withUnderline = canAccessDisk;
        link->SetFlag(vwfNoHitTest, !canAccessDisk);
    };
    for (int i = 0; i < n; i++) {
        labels[i]->font = fontText;
        labels[i]->SetColor(kColText, colMuted);
        syncLink(values[i]);
    }

    Visibility reportVisibility = CanReportIssue() ? Visibility::Visible : Visibility::Collapse;
    for (VirtLink* link : reportLinks) {
        link->font = fontText;
        link->SetColor(kColText, colText);
        link->underlineColor = colMuted;
        link->SetVisibility(reportVisibility);
    }
    softwareHeader->font = fontMeta;
    softwareHeader->SetColor(kColText, colMuted);
    for (VirtLink* link : softwareLinks) {
        syncLink(link);
    }
}

// the box is kAboutBoxDx wide (more when a row needs it) and as tall as its
// content; it is centered in clientRc
void AboutCtrl::UpdateLayout(Rect clientRc) {
    int padTop = DpiScale(kAboutPadTop);
    int padSide = DpiScale(kAboutPadSide);
    int padBottom = DpiScale(kAboutPadBottom);
    int groupGap = DpiScale(kAboutGroupGap);
    int rowGap = DpiScale(kAboutRowGap);
    int colGap = DpiScale(kAboutColGap);

    Size logoSz = logo->GetIdealSize();
    version->sz = {};
    Size verSz = version->GetIdealSize(true);
    int n = len(labels);
    int labelDx = 0;
    int valueDx = 0;
    int rowsDy = 0;
    for (int i = 0; i < n; i++) {
        labels[i]->sz = {};
        values[i]->sz = {};
        Size l = labels[i]->GetIdealSize(true);
        Size v = values[i]->GetIdealSize(true);
        labelDx = std::max(labelDx, l.dx);
        valueDx = std::max(valueDx, v.dx);
        rowsDy += std::max(l.dy, v.dy) + (i > 0 ? rowGap : 0);
    }
    softwareHeader->sz = {};
    Size reportsSz{};
    bool showReports = reportLinks[0]->GetVisibility() == Visibility::Visible;
    if (showReports) {
        reportsSz.dx = colGap;
        for (VirtLink* link : reportLinks) {
            link->sz = {};
            Size sz = link->GetIdealSize(true);
            reportsSz.dx += sz.dx;
            reportsSz.dy = std::max(reportsSz.dy, sz.dy);
        }
    }
    Size hdrSz = softwareHeader->GetIdealSize(true);
    int linksDy = 0;
    for (VirtLink* link : softwareLinks) {
        link->sz = {};
        linksDy += DpiScale(kAboutSoftwareGap) + link->GetIdealSize(true).dy;
    }

    Rect r;
    int contentDx = std::max(labelDx + colGap + valueDx, reportsSz.dx);
    contentDx = std::max(contentDx, verSz.dx);
    r.dx = std::max(DpiScale(kAboutBoxDx), contentDx + (2 * padSide));
    r.dy = padTop + logoSz.dy + DpiScale(kAboutVersionGap) + verSz.dy + groupGap + rowsDy;
    if (showReports) {
        r.dy += reportsSz.dy + DpiScale(kAboutFootRowGap);
    }
    r.dy += groupGap + hdrSz.dy + linksDy + padBottom;
    r.x = clientRc.x + ((clientRc.dx - r.dx) / 2);
    r.y = clientRc.y + ((clientRc.dy - r.dy) / 2);
    aboutRect = r;

    int x = r.x + padSide;
    int innerDx = r.dx - (2 * padSide);
    int y = r.y + padTop;
    logo->SetBounds({x, y, logoSz.dx, logoSz.dy});
    y += logoSz.dy + DpiScale(kAboutVersionGap);
    version->SetBounds({x, y, verSz.dx, verSz.dy});
    y += verSz.dy + groupGap;

    int valueX = x + labelDx + colGap;
    for (int i = 0; i < n; i++) {
        Size l = labels[i]->GetIdealSize(true);
        Size v = values[i]->GetIdealSize(true);
        int rowDy = std::max(l.dy, v.dy);
        labels[i]->SetBounds({x, y + ((rowDy - l.dy) / 2), labelDx, l.dy});
        values[i]->SetBounds({valueX, y + ((rowDy - v.dy) / 2), v.dx, v.dy});
        y += rowDy + rowGap;
    }
    y -= rowGap;

    y += groupGap;
    if (showReports) {
        int linkX = x + ((innerDx - reportsSz.dx) / 2);
        for (VirtLink* link : reportLinks) {
            Size sz = link->GetIdealSize(true);
            link->SetBounds({linkX, y + ((reportsSz.dy - sz.dy) / 2), sz.dx, sz.dy});
            linkX += sz.dx + colGap;
        }
        y += reportsSz.dy + DpiScale(kAboutFootRowGap);
    }
    softwareHeader->SetBounds({x + ((innerDx - hdrSz.dx) / 2), y, hdrSz.dx, hdrSz.dy});
    y += hdrSz.dy;
    for (VirtLink* link : softwareLinks) {
        Size linkSz = link->GetIdealSize(true);
        y += DpiScale(kAboutSoftwareGap);
        link->SetBounds({x + ((innerDx - linkSz.dx) / 2), y, linkSz.dx, linkSz.dy});
        y += linkSz.dy;
    }
}

// Version, OS, WebView2, memory and similar facts for a bug report.
static void AppendBugReportInfo(str::Builder& s) {
    s.Append(fmt("SumatraPDF %s\n", GetAppVersionTemp()));
    s.Append(fmt("Built on: %s %s\n", StrL(__DATE__), StrL(__TIME__)));
    if (gitCommitId) {
        s.Append(fmt("Git: %s\n", gitCommitId));
    }
    Str exeType = IsDllBuild() ? StrL("dll") : StrL("static");
    Str instType = IsRunningInPortableMode() ? StrL("portable") : StrL("installed");
    s.Append(fmt("Type: %s, %s\n", exeType, instType));
    if (gIsPreReleaseBuild) {
        s.Append(StrL("Pre-release: yes\n"));
    }
    if (gIsAsanBuild) {
        s.Append(StrL("ASan: yes\n"));
    }

    OSVERSIONINFOEX ver{};
    if (GetOsVersion(ver)) {
        TempStr os = OsNameFromVerTemp(ver);
        int buildNumber = (int)ver.dwBuildNumber & 0xFFFF;
        Str arch = StrL("64-bit");
        if (IsProcess32()) {
            arch = IsRunningInWow64() ? StrL("32-bit (Wow64)") : StrL("32-bit");
        }
        s.Append(fmt("OS: Windows %s, build %d, %s\n", os, buildNumber, arch));
    }
    if (IsOs64()) {
        s.Append(StrL("OS architecture: 64-bit\n"));
    } else {
        s.Append(StrL("OS architecture: 32-bit\n"));
    }

    TempStr wv = GetWebView2VersionTemp();
    if (len(wv) == 0) {
        s.Append(StrL("WebView2: not installed\n"));
    } else {
        s.Append(fmt("WebView2: %s\n", wv));
    }

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        float physMemGB = (float)ms.ullTotalPhys / (float)(1024 * 1024 * 1024);
        s.Append(fmt("Physical memory: %.2f GB (%d%% in use)\n", physMemGB, (int)ms.dwMemoryLoad));
    }

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    s.Append(fmt("Processors: %d\n", (int)si.dwNumberOfProcessors));
    TempStr cpuName = ReadRegStrTemp(HKEY_LOCAL_MACHINE, StrL(R"(HARDWARE\DESCRIPTION\System\CentralProcessor\0)"),
                                     StrL("ProcessorNameString"));
    if (cpuName) {
        s.Append(fmt("Processor: %s\n", cpuName));
    }

    int screenDx = GetSystemMetrics(SM_CXSCREEN);
    int screenDy = GetSystemMetrics(SM_CYSCREEN);
    int dpi = DpiGet();
    s.Append(fmt("Screen: %dx%d, DPI %d (%d%%)\n", screenDx, screenDy, dpi, MulDiv(dpi, 100, 96)));

    char country[32] = {}, lang[32]{};
    GetLocaleInfoA(LOCALE_USER_DEFAULT, LOCALE_SISO3166CTRYNAME, country, dimof(country) - 1);
    GetLocaleInfoA(LOCALE_USER_DEFAULT, LOCALE_SISO639LANGNAME, lang, dimof(lang) - 1);
    s.Append(fmt("Locale: %s-%s\n", Str(lang), Str(country)));

    Str theme = ThemeGetNameAt(ThemeGetCurrentIndex());
    if (theme) {
        s.Append(fmt("Theme: %s\n", theme));
    }
}

static void CopyAboutInfoToClipboard() {
    str::Builder info;
    info.Reserve(1024);
    AppendBugReportInfo(info);
    CopyTextToClipboard(ToStr(info));
}

// prepares the About tree for hwnd and computes its geometry
static AboutCtrl* UpdateAboutLayout(VirtRoot** rootPtr, HWND hwnd, Rect clientRc, bool hover = false) {
    DpiScope dpiScope(hwnd);
    AboutCtrl* about = EnsureAboutCtrl(rootPtr, hwnd, clientRc);
    about->withBorder = hover;
    about->Sync();
    about->UpdateLayout(clientRc);
    return about;
}

static void DrawAbout(Gfx* gfx, VirtRoot* root, Rect clientRc) {
    gfx->FillRect(clientRc, ThemeMainWindowBackgroundColor());
    root->Paint(gfx, clientRc);
}

static void OnPaintAbout(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    SetLayout(hdc, kLayoutLtr);
    Rect clientRc = HwndClientRect(hwnd);
    UpdateAboutLayout(&gAboutRoot, hwnd, clientRc);
    Gfx* gfx = GfxCreate(hdc);
    DrawAbout(gfx, gAboutRoot, clientRc);
    delete gfx;
    EndPaint(hwnd, &ps);
}

static void CreateInfotipForLink(Str tooltip, const Rect& rc) {
    // moving straight to another link: show its text at its rect
    if (gAboutTooltip != nullptr) {
        gAboutTooltip->SetSingle(tooltip, rc, false);
        return;
    }

    Tooltip::CreateArgs args;
    args.parent = gHwndAbout;
    args.font = GetAppFont();
    args.isRtl = IsUIRtl();

    gAboutTooltip = new Tooltip();
    gAboutTooltip->Create(args);
    gAboutTooltip->SetSingle(tooltip, rc, false);
}

static void DeleteInfotip() {
    if (gAboutTooltip == nullptr) {
        return;
    }
    // gAboutTooltip->Hide();
    delete gAboutTooltip;
    gAboutTooltip = nullptr;
}

static LRESULT CALLBACK WndProcAbout(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Point pt;

    // the links are VirtLinks: let the tree hit-test, click and set the
    // cursor. Its GetTooltipTemp() drives this window's own Tooltip
    if (gAboutRoot && gAboutRoot->owned) {
        LRESULT res = 0;
        switch (msg) {
            case WM_MOUSEMOVE:
            case WM_MOUSELEAVE:
            case WM_LBUTTONDOWN:
            case WM_LBUTTONUP:
                if (gAboutRoot->OnMessage(msg, wp, lp, res)) {
                    return res;
                }
                break;
            case WM_SETCURSOR: {
                pt = HwndGetCursorPos(hwnd);
                Point ptLocal{0, 0};
                ILayout* el = ElementFromPoint(gAboutRoot, pt, &ptLocal);
                VirtCtrl* w = el ? el->AsVirtCtrl() : nullptr;
                if (w && w->OnSetCursor(ptLocal)) {
                    TempStr tip = w->GetTooltipTemp(ptLocal);
                    if (tip && *tip.s) {
                        Rect r = w->BoundsInWindow();
                        CreateInfotipForLink(tip, r);
                    }
                    return TRUE;
                }
                DeleteInfotip();
                return DefWindowProc(hwnd, msg, wp, lp);
            }
        }
    }

    switch (msg) {
        case WM_CREATE:
            ReportIf(gHwndAbout);
            DarkModeApplyToTitleBar(hwnd);
            break;

        case WM_ERASEBKGND:
            // do nothing, helps to avoid flicker
            return TRUE;

        case WM_PAINT:
            OnPaintAbout(hwnd);
            break;

        case WM_SETCURSOR:
            DeleteInfotip();
            return DefWindowProc(hwnd, msg, wp, lp);

        case WM_CHAR:
            if (VK_ESCAPE == wp) {
                DestroyWindow(hwnd);
            }
            break;

        case WM_KEYDOWN:
            if ('C' == wp && IsCtrlPressed()) {
                CopyAboutInfoToClipboard();
            }
            break;

        case WM_COMMAND:
            if (CmdCopySelection == LOWORD(wp)) {
                CopyAboutInfoToClipboard();
            }
            break;

        case WM_DESTROY:
            DeleteInfotip();
            delete gAboutRoot;
            gAboutRoot = nullptr;
            ReportIf(!gHwndAbout);
            gHwndAbout = nullptr;
            break;

        default:
            return DefWindowProc(hwnd, msg, wp, lp);
    }
    return 0;
}

constexpr const WCHAR* kAboutClassName = L"SUMATRA_PDF_ABOUT";

void ShowAboutWindow(MainWindow* win) {
    if (gHwndAbout) {
        SetActiveWindow(gHwndAbout);
        return;
    }

    if (!gAtomAbout) {
        WNDCLASSEX wcex;
        FillWndClassEx(wcex, kAboutClassName, WndProcAbout);
        HMODULE h = GetModuleHandleW(nullptr);
        wcex.hIcon = LoadIcon(h, MAKEINTRESOURCE(GetAppIconID()));
        gAtomAbout = RegisterClassEx(&wcex);
        ReportIf(!gAtomAbout);
    }

    WCHAR* title = CWStrTemp(Tr("About SumatraPDF"));
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    int x = CW_USEDEFAULT;
    int y = CW_USEDEFAULT;
    int dx = CW_USEDEFAULT;
    int dy = CW_USEDEFAULT;
    HINSTANCE h = GetModuleHandleW(nullptr);
    gHwndAbout = CreateWindowExW(0, kAboutClassName, title, style, x, y, dx, dy, win->hwndFrame, nullptr, h, nullptr);
    if (!gHwndAbout) {
        return;
    }

    HwndSetRtl(gHwndAbout, IsUIRtl());

    // the client area is the box
    AboutCtrl* about = UpdateAboutLayout(&gAboutRoot, gHwndAbout, HwndClientRect(gHwndAbout));
    dx = about->aboutRect.dx;
    dy = about->aboutRect.dy;

    // resize the new window to just match these dimensions
    Rect wRc = HwndWindowRect(gHwndAbout);
    Rect cRc = HwndClientRect(gHwndAbout);
    wRc.dx += dx - cRc.dx;
    wRc.dy += dy - cRc.dy;
    MoveWindow(gHwndAbout, wRc.x, wRc.y, wRc.dx, wRc.dy, FALSE);

    HwndPositionInCenterOf(gHwndAbout, win->hwndFrame);
    ShowWindow(gHwndAbout, SW_SHOW);
}

static void ShowFrequentlyRead(VirtMouseEvent* ev) {
    auto* win = (MainWindow*)ev->target->userData;
    gSettings->showStartPage = true;
    HomePageRelayout(win);
    win->RedrawAll(true);
}

void DrawAboutPage(MainWindow* win, Gfx* gfx) {
    HWND hwnd = win->hwndCanvas;
    Rect clientRc = HwndClientRect(hwnd);
    AboutCtrl* about = UpdateAboutLayout(&win->homeRoot, hwnd, clientRc);

    bool showLink = HasPermission(Perm::SavePreferences | Perm::DiskAccess) && SettingsRememberOpenedFiles();
    if (showLink && !about->showFreqRead) {
        auto* link = new VirtLink(Tr("Show frequently read"));
        link->withUnderline = true;
        link->isRtl = IsUIRtl();
        link->userData = (uintptr_t)win;
        link->onClick = MkFunc1Void(ShowFrequentlyRead);
        about->showFreqRead = link;
        about->AddChild(link);
    }
    if (about->showFreqRead) {
        VirtLink* link = about->showFreqRead;
        link->visibility = showLink ? Visibility::Visible : Visibility::Collapse;
        link->font = HomePageFont(kAboutTextFontSize);
        link->SetColor(kColText, ThemeWindowTextColor());
        link->underlineColor = ThemeWindowTextDisabledColor();
        link->sz = {0, 0}; // re-measure: the font may have changed with the DPI
        Size txtSize = link->GetIdealSize(true);
        Rect r = {0, 0, txtSize.dx, txtSize.dy};
        PositionRB(clientRc, r);
        MoveXY(r, -DpiScale(kInnerPadding), -DpiScale(kInnerPadding));
        link->SetBounds(r);
    }
    DrawAbout(gfx, win->homeRoot, clientRc);
}

/* alternate static page to display when no document is loaded */

#define kThumbsMarginLeft DpiScale(40)
#define kThumbsMarginRight DpiScale(40)
#define kThumbsMarginTop DpiScale(50)
#define kThumbsMarginBottom DpiScale(40)
#define kThumbsSpaceBetweenX DpiScale(24)
#define kThumbsSpaceBetweenY DpiScale(60)
// caption below each thumbnail: the file name over the page count
#define kThumbsCaptionGapY DpiScale(10)
#define kThumbsCaptionDy DpiScale(34)
#define kThumbsCaptionLineDy DpiScale(18)
// the reading-progress line along the bottom edge of a thumbnail
#define kThumbsProgressDy DpiScale(3)
// the selection ring sits this far outside the page
#define kThumbsSelectionGap DpiScale(4)
#define kThumbsBottomBoxDy DpiScale(50)
#define kHomeListThumbDx DpiScale(30)
#define kHomeListThumbDy DpiScale(40)
#define kHomeListRowDy DpiScale(46)
#define kHomeListRowGapDx DpiScale(8)

// ThumbnailLayout::fileSize cache: AppendBlanks zero-fills, so set
// kSizeNotFetched after each AppendBlanks (default member init never runs).
constexpr i64 kSizeNotFetched = -2;
constexpr i64 kSizeFetchFail = -1;

struct ThumbnailLayout {
    Rect rcCell; // the grid slot; rcPage is the thumbnail inside it
    Rect rcPage;
    Size szThumb;
    Rect rcText;
    Rect rcListRow;
    Rect rcListThumb;
    Rect rcListFileName;
    Rect rcListPath;
    Rect rcListSize;
    Rect rcListProgress;
    Rect rcListRemove;
    Rect rcListPin;
    Rect rcListBadge;        // SumatraPDF Web's Server badge, after the file name
    FileState* fs = nullptr; // info needed to draw the thumbnail
    // Cached file::GetSize() so we don't hit the disk on every paint.
    // AppendBlanks zero-fills, so set to kSizeNotFetched after AppendBlanks.
    i64 fileSize = kSizeNotFetched;
    // false until MeasureHomeListRowText() has split rcListFileName into name +
    // directory. Also relies on AppendBlanks zero-fill, so false must mean "not
    // measured yet"
    bool listTextMeasured = false;
};

static TempStr FileSizeForHomeListTemp(i64 size);

// size of t's file, kSizeFetchFail if unknown or still being looked up
static i64 HomeFileSize(ThumbnailLayout& t) {
    if (t.fileSize != kSizeNotFetched) {
        return t.fileSize;
    }
    i64 size = GetHomeFileSize(t.fs->filePath);
    // not cached in t while pending, so the repaint after the lookup sees it
    if (size == kHomeFileSizePending) {
        return kSizeFetchFail;
    }
    t.fileSize = size < 0 ? kSizeFetchFail : size;
    return t.fileSize;
}

// SumatraPDF Web's server-only documents, after the local ones
static void AppendServerOnlyFiles(Vec<FileState*>& files, const StrVec& filterWords) {
    Vec<FileState*> serverOnly;
    ServerOnlyFileStates(serverOnly);
    for (FileState* fs : serverOnly) {
        if (len(filterWords) == 0 || FilterMatches(path::GetBaseNameTemp(fs->filePath), filterWords)) {
            VecAppend(files, fs);
        }
    }
}

static ServerFileState HomeServerState(ThumbnailLayout& t) {
    if (!t.fs) {
        return ServerFileState::None;
    }
    if (IsServerOnlyFile(t.fs->filePath)) {
        return ServerFileState::Same;
    }
    return GetServerFileState(t.fs->filePath, HomeFileSize(t));
}

// true if r overlaps the visible thumbs band (optionally with a small margin)
static bool IsHomeThumbOnScreen(const Rect& r, const Rect& thumbsArea, int marginY = 0) {
    if (r.IsEmpty() || thumbsArea.IsEmpty()) {
        return false;
    }
    Rect band = thumbsArea;
    if (marginY > 0) {
        band.y -= marginY;
        band.dy += 2 * marginY;
    }
    return !r.Intersect(band).IsEmpty();
}

// HomePageViewMode setting ("thumbnails" or "list")
bool HomePageIsListView() {
    return gSettings && str::EqI(gSettings->homePageViewMode, StrL("list"));
}

void SetHomePageListView(bool listView) {
    Str mode = listView ? StrL("list") : StrL("thumbnails");
    str::ReplaceWithCopy(&gSettings->homePageViewMode, mode);
}

struct HomePageLayout {
    // args in
    Gfx* gfx = nullptr;
    Rect rc;
    MainWindow* win = nullptr;

    Rect rcIconOpen;
    Rect rcIconListView;
    Rect rcIconThumbnailView;
    Rect rcLogo;

    VirtText* freqRead = nullptr;
    VirtText* openDoc = nullptr;
    VirtText* hideShowFreqRead = nullptr;
    Vec<ThumbnailLayout> thumbnails; // info for each thumbnail
    int totalContentDy = 0;          // total height of all thumbnail rows
    int thumbsVisibleDy = 0;         // visible height for thumbnails area
    Rect rcThumbsArea;               // clip rect for thumbnails

    // search filter
    StrVec filterWords;
    Vec<u8> highlighted;
    Rect rcSearchBorder; // border rect drawn around the edit control

    // tip layout
    Rect rcTip;     // background rect for tip area
    Rect rcTipText; // where the markup goes inside the band
    bool hasTip = false;

    ~HomePageLayout();
};

// freqRead / openDoc are borrowed from the persistent chrome tree (owned by
// win->homeRoot), not created per layout
HomePageLayout::~HomePageLayout() = default;

// --- home page chrome as a VirtCtrl tree ---
// The chrome (header, view-mode buttons, "Open a document..." link, logo row)
// lives for as long as the window, so hover / pressed state survives the
// repaints that scrolling and filtering cause. Geometry still comes from
// LayoutHomePage(): HomePageSyncChrome() just feeds it into the tree. The
// [palette] logo [help] row is an HBox of virt controls.

// Leaf home-page controls: no MainWindow*. Wire onClick / hwndForCmds when
// building the chrome so the same VirtCtrl types stay reusable.

struct HomeViewIconCtrl : VirtCtrl {
    Pixmap* pixmap = nullptr; // not owned, from GetCachedPixmapForSvg()
    // true for the "show as list" button, false for "show as thumbnails"
    bool listView = false;

    HomeViewIconCtrl();
    void Paint(VirtPaintCtx&) override;
};

struct HomeOpenDocCtrl : VirtCtrl {
    Pixmap* pixmap = nullptr; // not owned, from GetCachedPixmapForSvg()
    VirtText* text = nullptr; // child
    // icon position, relative to our bounds
    Rect rcIconLocal;

    HomeOpenDocCtrl();
    void Paint(VirtPaintCtx&) override;
};

// the brand along the top of the home page. An HBox sizes and places the virt
// controls; they are also our VirtCtrl children so paint / hit-test / delete
// stay on this tree.
struct HomeLogoRow : VirtCtrl {
    HBox* box = nullptr;

    HomeLogoRow();
    ~HomeLogoRow() override;

    void AddItem(VirtCtrl*);
    Size GetIdealSize() override;
    void SetBounds(Rect) override;
};

struct HomeEntryCtrl;

// the pin icon of a list-view row. It is drawn by DrawHomeListRow, so this is a
// hit target only (the row's ✕ is a VirtCloseButton, which draws itself)
struct HomeListIconCtrl : VirtCtrl {
    bool isPin = true;

    HomeListIconCtrl();
    void OnGetTooltip(VirtTooltipEvent*);
};

// one file entry (a thumbnail or a list row): hit-testing, hover, clicks and
// painting of the row / thumbnail content
struct HomeEntryCtrl : VirtCtrl {
    Str filePath; // owned
    int idx = 0;
    VirtCloseButton* closeBtn = nullptr;
    VirtCloseButton* removeBtn = nullptr;
    HomeListIconCtrl* pinBtn = nullptr;
    // a SumatraPDF Web file with no history entry
    bool serverOnly = false;

    HomeEntryCtrl();
    ~HomeEntryCtrl() override;
    void Paint(VirtPaintCtx&) override;
};

// page-level list: still knows the MainWindow so it can wire entry actions and
// keep keyboard selection in sync
struct HomeEntriesCtrl : VirtCtrl {
    MainWindow* win = nullptr;
    HomeSelection selection;
    // entry the mouse is on, -1 for none. Drives the ✕ button and the keyboard
    // selection, which follows the mouse
    int activeIdx = -1;
    Point lastHoverPt{-1, -1};
    const StrVec* filterWords = nullptr;
    Vec<u8>* highlighted = nullptr;

    HomeEntriesCtrl();
    void OnMouseMove(VirtMouseEvent*);

    HomeEntryCtrl* EntryAt(int idx);
    HomeEntryCtrl* EntryForCtrl(VirtCtrl*);
    void SetEntryCount(int n);
    void SetActiveEntry(int idx);
    void UpdateCloseBtnVisibility();
};

// the tip band at the bottom. The markup is its VirtRichText child, which draws
// itself and runs its own links; double-clicking the band anywhere else picks another
// tip
struct HomeTipCtrl : VirtCtrl {
    // for link commands inside the tip markup (like VirtRichText)
    HWND hwndForCmds = nullptr;
    // onDoubleClick (VirtCtrl): double-click outside a link picks another tip
    VirtRichText* rich = nullptr; // owned, as our only child
    Str richFor;                  // owned, the markup `rich` was parsed from

    ~HomeTipCtrl() override;
    void SetTipLine(Str line, PlatformFont* font);
    void Sync(const Rect& rcTip, const Rect& rcText);
    void Paint(VirtPaintCtx&) override;
};

// paints the border and background around the home search edit (the edit
// itself is a real HWND on top). Decoration only, never a click target
struct HomeSearchBorderCtrl : VirtCtrl {
    HomeSearchBorderCtrl();
    void Paint(VirtPaintCtx&) override;
};

static Kind kindHomeChromeCtrl = "homeChromeCtrl";
// 和 kindHomeChromeCtrl 定义在一起的地方（HomePage.cpp 顶部 kind 常量区）
static Kind kindHomeTransferListCtrl = "homeTransferListCtrl" /* 选一个未被占用的数值，比如已有最大值+1 */;
static Kind kindHomeTransferRowCtrl = "homeTransferRowCtrl" /* 再+1 */;

struct HomeTransferListCtrl;

struct HomeChromeCtrl : VirtCtrl {
    HomeTipCtrl* tip = nullptr;
    HomeSearchBorderCtrl* searchBorder = nullptr;
    HomeEntriesCtrl* entries = nullptr;
    VirtText* hdr = nullptr;
    HomeLogoRow* logoRow = nullptr;
    SumatraLogo* logo = nullptr;
    HomeViewIconCtrl* thumbView = nullptr;
    HomeViewIconCtrl* listView = nullptr;
    HomeTransferListCtrl* transferList = nullptr; // 新增
    HomeOpenDocCtrl* openDoc = nullptr;
    // chrome-less About dropdown under the logo; shown after the tooltip delay
    VirtHost* aboutHover = nullptr;

    ~HomeChromeCtrl() override;
};

static HomeChromeCtrl* EnsureHomeChrome(MainWindow* win);
static HomeChromeCtrl* HomeChrome(MainWindow* win);
static HomeEntriesCtrl* HomeEntries(MainWindow* win);
static void HideHomeAboutHover(MainWindow* win);
static void ShowHomeAboutHover(MainWindow* win);
static void HomePageSyncChrome(HomePageLayout& l);
static Rect HomeSelectionOutlineRect(const ThumbnailLayout& t);
static Rect HomeOutlinePaintClip(const Rect& thumbsArea, const Rect& searchBorder, const Rect& tip, bool hasTip);

static int HomePageIconSize() {
    int sz = DpiScale(gSettings->toolbarSize);
    if (sz < 1) {
        sz = DpiScale(16);
    }
    return RoundUp(sz, 4);
}

constexpr int kThumbsMiddleMargin = 32;
// draw a gray separator line between list-view rows
static bool gShowListSeparatorLine = false;
constexpr int kSearchEditDy = 28;
constexpr int kSearchThumbnailsGapY = 28;
constexpr int kHomeHeaderTopY = 24;
constexpr int kHomeSearchMaxDx = 340;

static PlatformFont* HomePageFont(int size) {
    return GetUserGuiFont(StrL("auto"), DpiScale(size));
}

static void HomeSelectFromSearchReturnCol(MainWindow* win);
static void HomePageShowSelectionTooltip(MainWindow* win);

// 在 HomeTransferRowCtrl::Paint 里，替换掉原来单色的 gfx->FillRect(rcBarFg, ...)
static Color LerpColor(Color c0, Color c1, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    u8 r = (u8)(GetRValue(c0) + (GetRValue(c1) - GetRValue(c0)) * t);
    u8 g = (u8)(GetGValue(c0) + (GetGValue(c1) - GetGValue(c0)) * t);
    u8 b = (u8)(GetBValue(c0) + (GetBValue(c1) - GetBValue(c0)) * t);
    return MkRgb(r, g, b);
}

void DrawGradientBar(Gfx* gfx, Rect rcFg, int rcBgDx, Color colStart, Color colEnd) {
    if (rcFg.IsEmpty()) return;
    int radius = DpiScale(8); // 圆角直径
    int stepDx = DpiScale(2); // 条纹宽度，越小越平滑，但绘制调用次数越多
    int n = std::max(1, rcBgDx / stepDx);
    int dn = std::max(1, rcFg.dx / stepDx);
    for (int i = 0; i < dn; i++) {
        float t = (float)i / (float)(n - 1 > 0 ? n - 1 : 1);
        Color c = LerpColor(colStart, colEnd, t);
        Rect strip{rcFg.x + i * stepDx, rcFg.y, stepDx, rcFg.dy};
        gfx->FillRect(strip, c);
        // gfx->FillRoundedRect(strip, radius, c, ThemeControlBackgroundColor());
    }
}

// --- 动画沙漏 ---------------------------------------------------------------
//
// 用 Gfx 图元画，而不是位图：Gfx 只有 DrawPixmap(pix, rect)，既不能旋转也不能
// 调透明度，而传输中的图标必须“动起来”。这里用 FillQuads / DrawLineAA /
// FillRect 画出沙漏，并让上层的沙流到下层。

// 一个周期：上半漏空、下半填满。
constexpr double kHourglassPeriodSec = 2.0;

// 动画时间（秒）。用系统时钟而非帧计数：定时器间隔会抖动，
// 累加帧数会让动画忽快忽慢。
static double HomeHourglassTimeSec() {
    static i64 startMs = GetTickCount64();
    return (double)(GetTickCount64() - startMs) / 1000.0;
}

// p 是周期内相位 0..1；t 是动画时间（秒）。
static void DrawHourglassAnim(Gfx* gfx, Rect r, double t, Color frameCol, Color sandCol) {
    int d = std::min(r.dx, r.dy);
    if (d < 8) {
        return;
    }
    int x = r.x + (r.dx - d) / 2;
    int y = r.y + (r.dy - d) / 2;
    int cx = x + d / 2;

    int capH = std::max(1, d / 10);
    int top = y + capH + std::max(1, d / 12);
    int bot = y + d - capH - std::max(1, d / 12);
    int H = (bot - top) / 2; // 半高（top 到颈）
    if (H <= 0) {
        return;
    }
    int neck = top + H;
    int halfW = d * 3 / 10;

    // t 单调递增且 >= 0，取小数部分即可得到 [0,1) 的相位。
    double p = t / kHourglassPeriodSec;
    p = p - (double)(i64)p;

    // 玻璃轮廓：上下两个汇聚到颈部的三角形 + 上下盖。
    gfx->DrawLineAA({cx - halfW, top}, {cx, neck}, frameCol, 1.0f);
    gfx->DrawLineAA({cx + halfW, top}, {cx, neck}, frameCol, 1.0f);
    gfx->DrawLineAA({cx - halfW, bot}, {cx, neck}, frameCol, 1.0f);
    gfx->DrawLineAA({cx + halfW, bot}, {cx, neck}, frameCol, 1.0f);
    gfx->FillRect({cx - halfW - d / 10, top - capH, 2 * halfW + d / 5, capH}, frameCol);
    gfx->FillRect({cx - halfW - d / 10, bot, 2 * halfW + d / 5, capH}, frameCol);

    // 上半：剩下的沙，液面从 top 降到 neck。
    int topLevel = top + (int)(p * H);
    int wTop = (int)((double)halfW * (neck - topLevel) / H);
    if (wTop > 0) {
        Point q[] = {
            {cx - wTop, topLevel},
            {cx + wTop, topLevel},
            {cx, neck},
            {cx, neck},
        };
        gfx->FillQuads(q, 1, sandCol);
    }

    // 下半：已落下的沙，堆顶从 bot 升到 neck。
    int botLevel = bot - (int)(p * H);
    int wBot = (int)((double)halfW * (botLevel - neck) / H);
    if (wBot > 0) {
        Point q[] = {
            {cx - wBot, botLevel},
            {cx + wBot, botLevel},
            {cx + halfW, bot},
            {cx - halfW, bot},
        };
        gfx->FillQuads(q, 1, sandCol);
    }

    // 中间细流：只在真正“漏沙”（两端都还有沙）时画。
    if (p > 0.02 && p < 0.98 && botLevel > neck + 1 && topLevel < neck - 1) {
        gfx->FillRect({cx, neck, std::max(1, d / 20), botLevel - neck}, sandCol);
    }
}

struct HomeTransferRowCtrl : VirtCtrl {
    FileUploadState* item = nullptr; // not owned
    const StrVec* filterWords = nullptr;
    Vec<u8>* highlighted = nullptr;
    Rect rcIconLast{}; // Paint 时记下的图标矩形（局部坐标），供动画只失效这一块

    // 沙漏动画每帧调用：只重绘图标所在小矩形，不重绘整行/整列表。
    void InvalidateIcon() {
        if (!rcIconLast.IsEmpty()) {
            Invalidate(rcIconLast);
        }
    }

    HomeTransferRowCtrl() {
        kind = kindHomeTransferRowCtrl;
        // flags |= vwfNoHitTest;
        cursor = CursorId::Hand;
        onGetTooltip = MkMethod1<HomeTransferRowCtrl, VirtTooltipEvent*, &HomeTransferRowCtrl::OnGetTooltip>(this);
    }

    void OnGetTooltip(VirtTooltipEvent* ev) {
        // logf("Row::OnGetTooltip called, item=%p, filePath=%s\n", item, item ? Str(item->filePath) : StrL("null"));
        if (!item) return;
        ev->tip = str::DupTemp(Str(item->filePath));
    }

    void Paint(VirtPaintCtx& ctx) override {
        if (!item || !filterWords || !highlighted) {
            return;
        }
        Gfx* gfx = ctx.gfx;
        Rect r = ctx.content;
        PlatformFont* font = HomePageFont(12); // 与 HomeEntryCtrl::Paint 一致的取字体方式
        gfx->FillRect(ctx.content, ThemeWindowControlBackgroundColor());

        gfx->PushClip(ctx.clip);

        int padding = DpiScale(8);
        int colGap = DpiScale(8);
        int gap = DpiScale(4);
        int rowH = kHomeTransferListRowDy;
        int panelW = r.dx - 3 * padding;

        // --- 每个文件的进度行 ---
        int pctW = DpiScale(80);   // 百分比列
        int prgW = DpiScale(100);  // 进度条列
        int sizeW = DpiScale(200); // 已上传/总大小列
        // 文件名列：窗口窄时不能变成负数（否则文件名整列被裁掉）。
        // 空间不够时先压缩 size 列，再压缩进度条列，文件名至少留一个最小宽度。
        int minNameW = DpiScale(80);
        int fileNameW = panelW - prgW - pctW - sizeW - 3 * colGap;
        if (fileNameW < minNameW) {
            int deficit = minNameW - fileNameW;
            int shrinkSize = std::min(deficit, std::max(0, sizeW - DpiScale(80)));
            sizeW -= shrinkSize;
            deficit -= shrinkSize;
            int shrinkPrg = std::min(deficit, std::max(0, prgW - DpiScale(40)));
            prgW -= shrinkPrg;
            deficit -= shrinkPrg;
            fileNameW = panelW - prgW - pctW - sizeW - 3 * colGap;
            if (fileNameW < DpiScale(20)) {
                fileNameW = DpiScale(20); // 极端窄时宁可重叠也不画负矩形
            }
        }
        int col1X = r.x;
        int col2X = col1X + fileNameW + colGap;
        int col3X = col2X + prgW + colGap;
        int col4X = col3X + pctW + colGap;

        FileUploadState* fs = item;

        // 文件名（取 basename）
        TempStr baseName = path::GetBaseNameTemp(Str(fs->filePath));
        Rect rcName{r.x, r.y, fileNameW, rowH};
        u32 nameFmt = gfxTextEllipsis | gfxTextVCenter | gfxTextLeft;
        DrawMaybeHighlightedText(gfx, rcName, baseName, *filterWords, *highlighted, ThemeMainWindowBackgroundColor(),
                                 IsUIRtl(), false, gfxTextEllipsis, HomePageFont(14), ThemeWindowTextColor());
        // gfx->DrawText(baseName, rcName, nameFmt, font, ThemeWindowTextColor());

        // 第二列：进度条。高度就用 barH（之前只拿它算 y，高度却用了 rowH - padding，
        // 结果是 12px 高的条按 6px 居中，上下不对称）。
        int barH = DpiScale(6);
        Rect rcBar = {col2X, r.y + (rowH - barH) / 2, prgW, barH};

        // 外框 + 按比例填充，仿 NotifProgressCtrl::Paint
        Color col = AccentColor(ThemeMainWindowBackgroundColor(), 60);
        // gfx->DrawRect(rcBar, col);
        gfx->FillRoundedRect(rcBar, DpiScale(8), kColorTransparent, col);
        if (fs->totalBytes > 0) {
            Rect rcFill = rcBar;
            // rcFill.x += 2;
            rcFill.dx = (int)(rcBar.dx * fs->uploadedBytes.Load() / fs->totalBytes);
            // rcFill.y += 2;
            // rcFill.dy -= 3;
            // Color colStart = MkRgb(0x3b, 0x82, 0xf6);
            // Color colEnd = MkRgb(0x06, 0xb6, 0xd4);
            // Color colEnd = MkRgb(0x34, 0xd3, 0x99);
            int radius = rcBar.dy; // capsule ends: diameter == bar height
            // if (rcFill.dx < 0) {
            //     // gfx->FillRect(rcFill, col);
            //     DrawGradientBar(gfx, rcFill, rcBar.dx, colStart, colEnd);
            // } else if (rcFill.dx == 0){
            //     gfx->FillRoundedRectGradient(rcBar, radius, colStart, colEnd, /*horizontal=*/true);
            // } else {
            gfx->PushClipRounded(rcBar, radius);
            gfx->FillRectGradient(rcFill, kColStart, kColEnd);
            gfx->PopClip();
            // }
        }

        int iconDx = DpiScale(20);
        int iconDy = iconDx;

        // 百分比
        int filePct = (fs->totalBytes > 0) ? (int)(fs->uploadedBytes.Load() * 100 / fs->totalBytes) : 0;
        // TempStr statusText = item->done ? str::FormatTemp("\u2713 %s", StrL("完成")) : str::FormatTemp("%d%%",
        // item->percent);
        TempStr pctStr = fs->isDone ? (fs->isFailed ? Tr("失败") : Tr("完成")) : fmt("(%d%%)", filePct);
        Rect rcPct = {col3X, r.y, pctW, rowH};
        Rect pgRct = rcPct;
        {
            int iconY = pgRct.y + (pgRct.dy - iconDy) / 2; // 垂直居中
            int iconX = pgRct.x;                            // LTR 下图标在文字左边
            Rect rcIcon = {iconX, iconY, iconDx, iconDy};
            if (fs->isDone) {
                rcIconLast = {}; // 不再动画
                Pixmap* progressIcon = GetCachedPixmapForSvg(
                    Str(fs->isFailed ? gIconFailed : gIconDone), iconDx, iconDy);
                if (progressIcon) {
                    ctx.gfx->DrawPixmap(progressIcon, rcIcon);
                }
            } else {
                // 传输中：动画沙漏（静态位图无法旋转/淡出，见 DrawHourglassAnim）。
                rcIconLast = rcIcon; // 动画定时器只失效这块
                DrawHourglassAnim(gfx, rcIcon, HomeHourglassTimeSec(), ThemeWindowTextColor(),
                                   MkRgb(0xE0, 0x9A, 0x3A));
            }
            // 图标占用的宽度要从 sizeRect 里扣掉，剩余空间才给文字
            pgRct.x += iconDx + gap;
            pgRct.dx = pgRct.dx - (iconDx + gap);
        }
        gfx->FillRect(pgRct, ThemeWindowControlBackgroundColor());
        u32 statusFmt = gfxTextVCenter | gfxTextLeft;
        // 失败用错误色，而不是“禁用”灰（灰色看起来像不可用，不像出错）。
        Color statusCol = !fs->isFailed ? ThemeWindowTextColor() : MkRgb(0xD0, 0x3A, 0x3A);
        gfx->DrawText(pctStr, pgRct, statusFmt, font, statusCol);

        // 已上传 / 总大小
        // TempStr sizeStr = fmt("%s / %s", str::FormatSizeShortTemp(fs->uploadedBytes.Load()),
        // str::FormatSizeShortTemp(fs->totalBytes));
        TempStr sizeTextLeft = fmt("%s", str::FormatSizeShortTemp(fs->uploadedBytes.Load()));
        TempStr sizeTextRight = fmt("%s", str::FormatSizeShortTemp(fs->totalBytes));
        Rect rcSize = {col4X, r.y, sizeW, rowH};
        // 上传图标：画在 size 文字前面（RTL 需要镜像方向）
        // 图标尺寸只随 DPI 变，缓存住避免每帧每行都做一次链表查找。
        static Pixmap* sUploadIcon = nullptr;
        static int sUploadIconDx = 0;
        if (!sUploadIcon || sUploadIconDx != iconDx) {
            sUploadIcon = GetCachedPixmapForSvg(Str(gIconUpload), iconDx, iconDy);
            sUploadIconDx = iconDx;
        }
        Pixmap* uploadIcon = sUploadIcon;
        Rect sizeRect = rcSize; // 原来给 size 文字用的矩形
        if (uploadIcon) {
            int iconY = sizeRect.y + (sizeRect.dy - iconDy) / 2; // 垂直居中
            int iconX;
            // if (isRtl) {
            //     iconX = sizeRect.x; // RTL 下 size 在左侧，图标贴在 size 右边
            // } else {
            iconX = sizeRect.x; // LTR 下图标在 size 文字左边
            // }
            ctx.gfx->DrawPixmap(uploadIcon, {iconX, iconY, iconDx, iconDy});
            // 图标占用的宽度要从 sizeRect 里扣掉，剩余空间才给文字
            sizeRect.x += iconDx + gap;
            sizeRect.dx = sizeRect.dx / 2 - (iconDx + gap);
        }
        gfx->FillRect(sizeRect, ThemeWindowControlBackgroundColor());
        u32 sizeUploadFmt = gfxTextVCenter | gfxTextEllipsis | gfxTextLeft;
        gfx->DrawText(sizeTextLeft, sizeRect, sizeUploadFmt, font, ThemeWindowTextDisabledColor());
        static Pixmap* sCloudUploadIcon = nullptr;
        static int sCloudUploadIconDx = 0;
        if (!sCloudUploadIcon || sCloudUploadIconDx != iconDx) {
            sCloudUploadIcon = GetCachedPixmapForSvg(Str(gIconCloudUpload), iconDx, iconDy);
            sCloudUploadIconDx = iconDx;
        }
        Pixmap* cloudUploadIcon = sCloudUploadIcon;
        Rect sizeRtRect = sizeRect; // 原来给 size 文字用的矩形
        if (cloudUploadIcon) {
            int iconY = sizeRtRect.y + (sizeRtRect.dy - iconDy) / 2; // 垂直居中
            int iconX;
            sizeRtRect.x += sizeRtRect.dx;
            // if (isRtl) {
            //     iconX = sizeRect.x; // RTL 下 size 在左侧，图标贴在 size 右边
            // } else {
            iconX = sizeRtRect.x; // LTR 下图标在 size 文字左边
            // }
            ctx.gfx->DrawPixmap(cloudUploadIcon, {iconX, iconY, iconDx, iconDy});
            // 图标占用的宽度要从 sizeRect 里扣掉，剩余空间才给文字
            sizeRtRect.x += iconDx + gap;
            // sizeRtRect.dx -= iconDx + gap + padding;
        }
        gfx->FillRect(sizeRtRect, ThemeWindowControlBackgroundColor());
        u32 sizeCloudUploadFmt = gfxTextVCenter | gfxTextEllipsis | gfxTextLeft;
        gfx->DrawText(sizeTextRight, sizeRtRect, sizeCloudUploadFmt, font, ThemeWindowTextDisabledColor());

        gfx->PopClip();
    }
};

static void HomeTransferRowOpenClicked(MainWindow* win, VirtMouseEvent* ev) {
    auto* row = (HomeTransferRowCtrl*)ev->target;
    if (!row->item || len(row->item->filePath) == 0) {
        return;
    }
    // 传输中/失败的文件本地可能还没有落盘，只有完成的才允许点开
    if (!row->item->isDone || row->item->isFailed) {
        return;
    }
    LoadArgs args(Str(row->item->filePath), win);
    args.activateExisting = !ev->isCtrl;
    args.activateExistingInWindow = true;
    StartLoadDocument(&args);
}

static void HomeTransferCloseClicked(HomeTransferListCtrl* tl, VirtMouseEvent*);

struct HomeTransferListCtrl : VirtCtrl {
    MainWindow* win = nullptr; // 用于关闭时找到 chrome->entries 做还原
    // 不再持有 items 指针字段——每次用的时候直接从 win->uploadProgress 现取，
    // 避免"构造一次、永久生效"的假设（win->uploadProgress 可能被替换/清空）
    // UploadProgress* up = nullptr;
    // Vec<FileUploadState*>* items;
    VirtCloseButton* closeBtn = nullptr;
    StrVec filterWords;
    Vec<u8> highlighted;
    // 过滤结果缓存：SetBounds 在滚动/布局时频繁触发，而搜索词和文件数量
    // 大多数时候没变，没必要每次都对全部文件跑一遍 basename + 匹配。
    // 用 uploadProgress 指针一起做键：新一次上传可能数量相同但内容不同。
    Str lastFilterQuery{};
    UploadProgress* lastFilterUp = nullptr;
    int lastFilterCount = -1;
    Vec<FileUploadState*> filteredRows;

    ~HomeTransferListCtrl() override {
        str::Free(lastFilterQuery);
    }
    int rowH = 0;
    int headerH = 0;
    int padding = 0;
    int scrollY = 0;   // 独立于 win->homePageScrollY，只管这个控件内部
    int contentDy = 0; // 所有行叠起来的总高度（不含 header）
    int visibleDy = 0; // 可视区域高度（不含 header）
    // must be saved explicitly — the
    // initializer list below only
    // touches `items`, so without this
    // line `win` stays nullptr and
    // HomeTransferCloseClicked/EnsureHomeChrome(win)
    // calls later would cras

    // HomeTransferListCtrl(MainWindow* win) : win(win), up(win->uploadProgress ? win->uploadProgress : nullptr),
    // items(win->uploadProgress ? &win->uploadProgress->fileStates : nullptr) {
    HomeTransferListCtrl(MainWindow* win) : win(win) {
        // items = MakeFakeTransferItems();
        // items = &win->uploadProgress->fileStates;
        kind = kindHomeTransferListCtrl;
        flags |= vwfNoHitTest | vwfClipChildren; // 关键：裁剪超出自身 bounds 的子控件
        // rowH = DpiScale(28);
        rowH = kHomeTransferListRowDy;
        headerH = kHomeTransferListRowDy;
        padding = DpiScale(8);

        closeBtn = new VirtCloseButton();
        closeBtn->onClick = MkFunc1(HomeTransferCloseClicked, this);
        AddChild(closeBtn);

        // 不在这里调用 SetEntryCount：uploadProgress 此刻大概率还是 nullptr，
        // 真正的行数同步挪到 SetBounds() 里，每次都重新计算
        // SetEntryCount(items ? len(*items) : 0);
    }

    // 小助手：每次用的时候现取，而不是缓存
    Vec<FileUploadState*>* CurrentItems() const {
        if (!win || !win->uploadProgress) {
            return nullptr;
        }
        return &win->uploadProgress->fileStates;
    }

    HomeTransferRowCtrl* EntryAt(int idx) {
        // children[0] 是 closeBtn，行从 children[1] 开始
        return (HomeTransferRowCtrl*)ChildAt(idx + 1);
    }

    // 行控件的 item 指向 fileStates；释放 UploadProgress 前必须清空，否则 tooltip/点击/绘制会访问野指针
    void ClearRowItems() {
        for (int i = 0; i < ChildCount() - 1; i++) {
            EntryAt(i)->item = nullptr;
        }
    }

    void SetEntryCount(int n) {
        // ChildCount() 包含 closeBtn，行数 = ChildCount() - 1
        while (ChildCount() - 1 > n) {
            RemoveChild(children[ChildCount() - 1], true);
        }
        while (ChildCount() - 1 < n) {
            auto* row = new HomeTransferRowCtrl();
            row->onClick = MkFunc1(HomeTransferRowOpenClicked, win);
            AddChild(row);
        }

        // for (int i = 0; i < n; i++) {
        //     EntryAt(i)->item = (*items)[i];
        // }
    }

    // 完全照抄 LayoutHomePage 里 thumbsStartX/thumbsContentWidth 的算法，
    // 只依赖 r.dx（== 画布宽度），自给自足，任何调用路径(首次布局/缓存滚动)
    // 都会得到一致结果，因为公式本身是纯函数、不依赖外部状态
    static void ComputeAlignedContentBounds(int rcDx, int nFilesForLayout, int& outStartX, int& outWidth) {
        int colsForLayout = (rcDx - kThumbsMarginLeft - kThumbsMarginRight + kThumbsSpaceBetweenX) /
                            (kThumbnailDx + kThumbsSpaceBetweenX);
        int cols = std::max(colsForLayout, 1);
        int startX = kThumbsMarginLeft + ((rcDx - (cols * kThumbnailDx) - ((cols - 1) * kThumbsSpaceBetweenX) -
                                           kThumbsMarginLeft - kThumbsMarginRight) /
                                          2);
        if (startX < DpiScale(kInnerPadding)) {
            startX = DpiScale(kInnerPadding);
        } else if (nFilesForLayout == 0) {
            startX = kThumbsMarginLeft;
        }
        outStartX = startX;
        outWidth = (cols * kThumbnailDx) + ((cols - 1) * kThumbsSpaceBetweenX);
    }

    void SetBounds(Rect r) override {
        // Point po = parent ? parent->ChildOriginInWindow() : Point{0,0};
        // logf("TransferList: parent origin=(%d,%d), incoming r=(%d,%d,%d,%d)\n",
        //      po.x, po.y, r.x, r.y, r.dx, r.dy);
        VirtCtrl::SetBounds(r);
        // logf("TransferList: resulting bounds=(%d,%d,%d,%d)\n",
        //      bounds.x, bounds.y, bounds.dx, bounds.dy);

        Vec<FileUploadState*>* allItems = CurrentItems();
        int nAll = allItems ? len(*allItems) : 0;
        // 数量固定不变（上传开始前一次性创建，全程只改内容不增删），
        // 只在第一次拿到有效数据时建一次行控件，之后永远跳过
        // if (!entriesInited && n > 0) {
        //     SetEntryCount(n);
        //     entriesInited = true;
        // }
        // --- filter, same pattern as LayoutHomePage ---
        TempStr searchQuery = win->homeSearch ? win->homeSearch->GetTextTemp() : Str();
        bool hasFilter = searchQuery && searchQuery.s[0];
        bool needRefilter = lastFilterUp != win->uploadProgress || lastFilterCount != nAll ||
                            !str::Eq(Str(searchQuery), lastFilterQuery);
        if (needRefilter) {
            lastFilterUp = win->uploadProgress;
            lastFilterCount = nAll;
            str::Free(lastFilterQuery);
            lastFilterQuery = str::Dup(Str(searchQuery));

            filterWords.Reset();
            if (hasFilter) {
                SplitFilterToWords(searchQuery, filterWords);
            }
            VecReset(filteredRows);
            for (int i = 0; i < nAll; i++) {
                FileUploadState* it = (*allItems)[i];
                TempStr baseName = path::GetBaseNameTemp(Str(it->filePath));
                if (hasFilter && !FilterMatches(baseName, filterWords)) {
                    continue;
                }
                VecAppend(filteredRows, it);
            }
        }
        Vec<FileUploadState*>& filtered = filteredRows;

        int rowCount = len(filtered);
        SetEntryCount(rowCount);

        int margin, rowDx;
        ComputeAlignedContentBounds(r.dx, rowCount, margin, rowDx);
        int diam = DpiScale(18);
        // closeBtn->SetBounds({r.x + r.dx - margin - diam, r.y + margin, diam, diam});
        Rect rcClose{r.x + margin + rowDx - diam, r.y + ((headerH - diam) / 2), diam, diam};
        closeBtn->SetBounds(rcClose);

        margin += r.x; // r.x恒为0,但保留以防未来复用到非0起点的容器
        // int rowCount = entriesInited ? n : 0; // 未初始化前不布局任何行

        // --- 滚动相关的几何计算 ---
        int topY = r.y + headerH * 2 + padding;
        visibleDy = std::max(0, r.dy - (topY - r.y));
        contentDy = rowCount * rowH;

        int maxScrollY = std::max(0, contentDy - visibleDy);
        if (scrollY > maxScrollY) {
            scrollY = maxScrollY;
        }
        if (scrollY < 0) {
            scrollY = 0;
        }

        int y = topY - scrollY;
        int visibleTop = r.y + topY - r.y; // 等价于 topY，写全是为了强调这是绝对坐标
        for (int i = 0; i < rowCount; i++) {
            HomeTransferRowCtrl* row = EntryAt(i);
            // HomeTransferRowCtrl* row = (HomeTransferRowCtrl*)children[/* skip closeBtn */ i + 1];
            // EntryAt(i)->SetBounds({margin, y, rowDx, rowH});
            row->item = filtered[i]; // 直接指向当前数据，不做拷贝
            row->filterWords = &filterWords;
            row->highlighted = &highlighted;
            Rect rcRow{margin, y, rowDx, rowH};
            row->SetBounds(rcRow);
            // 完全滚出可视区的行没必要参与命中测试/绘制，直接折叠
            bool onScreen = (y + rowH > topY) && (y < r.y + r.dy - rowH);
            row->visibility = onScreen ? Visibility::Visible : Visibility::Collapse;
            // logf("TransferRow[%d]: item=%p absoluteRect=(%d,%d,%d,%d) resultingBounds=(%d,%d,%d,%d)\n",
            //      i, row->item,
            //      rcRow.x, rcRow.y, rcRow.dx, rcRow.dy,
            //      row->bounds.x, row->bounds.y, row->bounds.dx, row->bounds.dy);
            y += rowH;
        }
    }

    // 提供给外部滚轮/滚动条调用
    void ScrollBy(int dy) {
        int maxScrollY = std::max(0, contentDy - visibleDy);
        int newScrollY = std::clamp(scrollY + dy, 0, maxScrollY);
        if (newScrollY != scrollY) {
            scrollY = newScrollY;
            SetBounds(lastBounds); // 用已保存的绝对矩形重新走一遍布局
            HwndInvalidateRect(win->hwndCanvas, lastBounds, false);
        }
    }

    void Paint(VirtPaintCtx& ctx) override {
        Vec<FileUploadState*>* items = CurrentItems();
        if (!items || len(*items) == 0) {
            // 数据已经消失（比如传输被取消/清空），本帧不画任何内容；
            // 是否连带隐藏自己交给 HomePageSyncChrome 统一的可见性判断处理
            return;
        }

        UploadProgress* up = win->uploadProgress;

        Gfx* gfx = ctx.gfx;
        Rect r = ctx.content;
        int left, rowDx;
        ComputeAlignedContentBounds(bounds.dx, len(*items), left, rowDx);
        Rect visibleRec = {r.x + left - DpiScale(10), r.y, r.dx - (left - DpiScale(10)) * 2, r.dy};
        gfx->FillRect(visibleRec, ThemeControlBackgroundColor());
        // Color colStart = MkRgb(0x3b, 0x82, 0xf6);
        // Color colEnd = MkRgb(0x06, 0xb6, 0xd4);
        // DrawGradientBar(gfx, r, colStart, colEnd);

        // Paint() 内 r 是局部坐标，left 直接就是局部坐标(因为公式基于 rcDx 而非绝对窗口坐标)
        PlatformFont* font = HomePageFont(14);
        // int nDone = 0;
        // for (auto& it : *items) {
        //     if (it->isDone) {
        //         nDone++;
        //     }
        // }
        // 标题文字宽度让出关闭按钮的位置，避免文字被按钮盖住
        int diam = DpiScale(18);
        int nTotal = up->nTotal;
        // 局部量：之前是列表成员，在 Paint 里被赋值（绘制时改状态）。
        i64 totalBytes = up->totalBytes;
        i64 uploadedBytes = up->uploadedBytes.Load();
        int nCompleted = AtomicIntGet(&up->nCompleted);
        int globalPct = (totalBytes > 0) ? (int)(uploadedBytes * 100 / totalBytes) : 0;
        // 格式串必须是字面量：fmt() 是 FormatTemp(const char*, ...)，
        // 所以把可翻译文本作为参数传入，而不是拼接进格式串。
        // 全部发完时不该再说“正在上传”。
        bool allDone = nTotal > 0 && nCompleted >= nTotal;
        TempStr title =
            allDone ? fmt("%s  (%s / %s)", Tr("上传完成"), str::FormatSizeShortTemp(uploadedBytes),
                          str::FormatSizeShortTemp(totalBytes))
                    : fmt("%s: %d / %d  (%d%%, %s / %s)", Tr("正在上传"), nCompleted, nTotal,
                          globalPct, str::FormatSizeShortTemp(uploadedBytes),
                          str::FormatSizeShortTemp(totalBytes));
        Rect rcTitle{r.x + left, r.y, rowDx - diam - padding, headerH};
        gfx->DrawText(title, rcTitle, gfxTextVCenter | gfxTextLeft, font, ThemeWindowTextColor());

        // Color lineCol = AccentColor(ThemeMainWindowBackgroundColor(), 30);
        // gfx->DrawLine(Rect(r.x + left, r.y + headerH, rowDx, 0), lineCol);
        int barX = r.x + left;
        int barW = rowDx;
        int barH = DpiScale(8);
        Rect rcBar{barX, r.y + headerH + padding, barW, barH};

        // 外框 + 按比例填充，仿 NotifProgressCtrl::Paint
        Color col = AccentColor(ThemeMainWindowBackgroundColor(), 60);
        // gfx->DrawRect(rcBar, col);
        gfx->FillRoundedRect(rcBar, DpiScale(8), kColorTransparent, col);
        Rect rcFill = rcBar;
        // rcFill.x += 2;
        // rcFill.dx = (rcBar.dx - 3) * std::clamp(items[0].percent, 0, 100) / 100;
        rcFill.dx = (rcBar.dx) * globalPct / 100;
        // rcFill.y += 2;
        // rcFill.dy -= 3;
        int radius = rcBar.dy;
        if (rcFill.dx > 0) {
            // gfx->FillRect(rcFill, col);
            // DrawGradientBar(gfx, rcFill, rcBar.dx, kColStart, colEnd);
            gfx->PushClipRounded(rcBar, radius);
            gfx->FillRectGradient(rcFill, kColStart, kColEnd);
            gfx->PopClip();
        }
        // children (rows + closeBtn) 由 PaintChildren 自动递归绘制

        PaintChildren(ctx);
    }
};

// 点击传输面板的 ✕：关闭传输 UI，还原成正常的缩略图/列表视图
static void HomeTransferCloseClicked(HomeTransferListCtrl* tl, VirtMouseEvent*) {
    logf("HomeTransferCloseClicked is clicked!\n");
    MainWindow* win = tl->win;
    if (!IsMainWindowValid(win)) {
        return;
    }
    // 传输进行中时工作线程还在读写 UploadProgress，不能在这里 delete：
    // 进行中 -> 只标记取消；工作线程停下后 Send 调用 Cancel() 通知接收端，再由 OnUploadFinishedUI 释放
    // 已完成 -> 后台线程不再访问，可以直接释放
    UploadProgress* up = win->uploadProgress;
    win->uploadProgress = nullptr;
    tl->ClearRowItems();
    // 传输列表即将收起：沙漏动画不再需要。
    KillTimer(win->hwndCanvas, kHomeTransferAnimTimerID);
    if (up) {
        if (AtomicBoolGet(&up->finished)) {
            delete up;
        } else {
            AtomicBoolSet(&up->cancelled, true);
        }
    }
    // 立即收起 transferList：DrawHomePageLayout 先画树、最后才 Sync，
    // 不重新布局的话 transferList 仍是 Visible，PaintTree 还会去画行控件
    HomePageRelayout(win);

    // HomeChromeCtrl* chrome = EnsureHomeChrome(win);
    // chrome->transferList->visibility = Visibility::Collapse;
    // chrome->entries->visibility = Visibility::Visible;

    // transferList 占用的区域和 entries 占用的区域是同一块（HomePageSyncChrome
    // 里两者都被 SetBounds 成 l.rcThumbsArea），所以只需要 invalidate 这一块，
    // 不需要走完整的 ScheduleRepaint/整窗口重绘
    HwndInvalidateRect(win->hwndCanvas, tl->lastBounds, false);
}

static bool HomePageSelectTransferRow(MainWindow* win) {
    if (win->uploadProgress) {
        // re-run SetBounds so the row set / rcClose reflect the new filter immediately
        HomeChromeCtrl* chrome = EnsureHomeChrome(win);
        if (chrome->transferList) {
            chrome->transferList->SetBounds(chrome->transferList->lastBounds);
        }
        HwndInvalidateRect(win->hwndCanvas, chrome->transferList->lastBounds, false);
        return true;
    }
    return false;
}

static void OnUploadProgressUI(UploadProgressUIData* d) {
    AtomicBoolSet(&gTransferRepaintPending, false);
    AutoDelete del(d);
    MainWindow* win = d->win;
    if (!IsMainWindowValid(win)) return; // 窗口可能在异步过程中被关闭
    if (AtomicBoolGet(&d->progress->cancelled)) return;   // 用户已点 ✕，不要再挂回窗口
    win->uploadProgress = d->progress;
    if (!win->IsCurrentTabAbout()) {
        return; // 已经离开首页，不用再画
    }

    HomeChromeCtrl* chrome = EnsureHomeChrome(win);
    HomeTransferListCtrl* tl = chrome->transferList;
    // logf("OnUploadProgressUI: tl=%p\n", tl);
    if (!tl) {
        return;
    }
    // logf("OnUploadProgressUI: win->uploadProgress=%p\n", win->uploadProgress);
    // logf("OnUploadProgressUI: win->uploadProgress->nTotal=%d\n", win->uploadProgress->nTotal);
    if (!win->uploadProgress || win->uploadProgress->nTotal < 1) {
        return;
    }
    if (tl->visibility != Visibility::Visible) {
        chrome->entries->visibility = Visibility::Collapse;
        tl->visibility = Visibility::Visible;
    }
    // 传输进行中：驱动沙漏动画。重复 SetTimer 同 id 只会重置，不会叠加。
    SetTimer(win->hwndCanvas, kHomeTransferAnimTimerID, 33, nullptr);
    // 关键区别于 ScheduleRepaint(win, ...) 的 HwndInvalidate(hwnd)：
    // 这里只标记 transferList 自己的绝对矩形为脏区，不重绘整个画布。
    // tl->lastBounds 是 VirtCtrl::SetBounds 保存的、传入时的绝对窗口坐标
    // （src/gui/VirtCtrl.cpp:102-114），正好是我们要重绘的区域。

    // https://deepwiki.com/search/windowshomepagelayout_87fb179e-3cfc-44a0-8e73-34089a4c6d06
    // tl->lastBounds 是 VirtCtrl 的成员,只有在 SetBounds() 被真正调用过一次之后才会被赋上有效值(lastBounds =
    // r;),而默认构造时是 Rect{}(即 0,0,0,0)——一个空矩形。
    //
    // chrome->transferList->SetBounds(l.rcThumbsArea) 这一行只在 HomePageSyncChrome 里执行,而 HomePageSyncChrome
    // 只在一次真正的 WM_PAINT/DrawHomePage 绘制流程里才会被调用。也就是说:
    //
    //     传输刚开始时,chrome->transferList 刚被 EnsureHomeChrome 创建出来,还没有经历过任何一次完整的绘制流程,所以
    //     tl->lastBounds 还是 {0,0,0,0}。 这时 OnUploadProgressUI 调用 HwndInvalidateRect(hwnd, tl->lastBounds,
    //     false),传入的是空矩形,InvalidateRect 直接被跳过,根本没有请求 WM_PAINT。 于是既不会触发
    //     DrawHomePage,也不会触发 HomePageSyncChrome,tl->lastBounds
    //     永远得不到第一次真正赋值——形成"先有鸡还先有蛋"的死锁:没有 paint 就没有 bounds,没有 bounds
    //     就没有(有效的)invalidate 去触发 paint。
    //     直到传输全部完成时,某个别的代码路径(比如完成通知、RedrawAll、或窗口被其它事件触发了一次整窗口重绘)恰好做了一次不依赖
    //     tl->lastBounds 的全量 invalidate/重绘,这才是整个生命周期里第一次真正跑到
    //     HomePageSyncChrome,transferList->SetBounds(l.rcThumbsArea) 才第一次被执行、lastBounds
    //     第一次被填上正确值——这正好和你观察到的"只有全部完成后才显示"完全吻合。
    if (tl->lastBounds.IsEmpty()) {
        // 还没有经历过一次真正的布局(SetBounds 从未被调用过),
        // 局部 invalidate 会因为空矩形被直接跳过——必须先来一次全窗口重绘
        // 才能让 HomePageSyncChrome 跑一遍，把 lastBounds 填上正确值
        HwndInvalidate(win->hwndCanvas, false);
    } else {
        HwndInvalidateRect(win->hwndCanvas, tl->lastBounds, false);
    }
}

void HomePageAnimTick(MainWindow* win) {
    if (!win || !win->hwndCanvas) {
        return;
    }
    // 没有传输、或传输已结束：自己收掉定时器。
    if (!win->uploadProgress || AtomicBoolGet(&win->uploadProgress->finished)) {
        KillTimer(win->hwndCanvas, kHomeTransferAnimTimerID);
        return;
    }
    HomeChromeCtrl* chrome = HomeChrome(win);
    if (!chrome || !chrome->transferList || chrome->transferList->visibility != Visibility::Visible) {
        return;
    }
    // 只失效每行的沙漏图标，而不是整个列表：列表 Paint 会重画标题、
    // 总进度条和每一行（含 4 次 SVG 缓存查找与多次 fmt），
    // 以 30fps 全量重绘在文件多时开销明显。
    HomeTransferListCtrl* tl = chrome->transferList;
    for (int i = 0; i < tl->ChildCount() - 1; i++) {
        tl->EntryAt(i)->InvalidateIcon();
    }
}

void OnUploadProgress(MainWindow* win, UploadProgress* p) {
    if (AtomicBoolGet(&p->cancelled)) return;
    // 限流：已有一个刷新在排队时不再 Post，它会读到最新进度
    if (InterlockedExchange(&gTransferRepaintPending, 1) != 0) return;
    auto d = new UploadProgressUIData{win, p};
    uitask::Post(MkFunc0(OnUploadProgressUI, d), "UploadProgress");
}

// 上传线程在所有工作线程结束后 Post 过来。uitask 按顺序执行，之前 Post 的
// OnUploadProgressUI 都已处理完，所以这里是 progress 唯一的回收点；
// 例外：已完成且仍在显示 -> 留给用户看结果，点 ✕ 或下次上传时再释放
void OnUploadFinishedUI(UploadProgressUIData* d) {
    AutoDelete del(d);
    UploadProgress* p = d->progress;
    MainWindow* win = d->win;
    if (IsMainWindowValid(win)) {
        if (win->uploadInFlight == p) {
            win->uploadInFlight = nullptr;
        }
        if (win->uploadProgress == p && !AtomicBoolGet(&p->cancelled)) {
            AtomicBoolSet(&p->finished, true);
            // 传输结束：沙漏不再需要动画（行内图标已切成完成/失败）。
            KillTimer(win->hwndCanvas, kHomeTransferAnimTimerID);
            win->RedrawAll(false);
            return;
        }
        if (win->uploadProgress == p) {
            win->uploadProgress = nullptr;
        }
        KillTimer(win->hwndCanvas, kHomeTransferAnimTimerID);
    }
    delete p;
}

void HomeTransferDiscardFinished(MainWindow* win) {
    UploadProgress* up = win->uploadProgress;
    if (!up || !AtomicBoolGet(&up->finished)) return;
    win->uploadProgress = nullptr;
    HomeChromeCtrl* chrome = HomeChrome(win);
    if (chrome && chrome->transferList) {
        chrome->transferList->ClearRowItems();
    }
    delete up;
    HomePageRelayout(win);
    win->RedrawAll(false);
}

// 窗口销毁时调用（~MainWindow，在 HomePageDestroyChrome 之前）
// 已完成 -> 直接释放；仍在上传 -> 标记取消，worker 停下后 OnUploadFinishedUI
// 发现窗口已无效，会自己 delete
void HomeTransferFreeOnWindowDestroy(MainWindow* win) {
    if (win->hwndCanvas) {
        KillTimer(win->hwndCanvas, kHomeTransferAnimTimerID);
    }
    UploadProgress* up = win->uploadProgress;
    win->uploadProgress = nullptr;
    HomeChromeCtrl* chrome = HomeChrome(win);
    if (chrome && chrome->transferList) {
        chrome->transferList->ClearRowItems();
    }
    if (up) {
        if (AtomicBoolGet(&up->finished)) {
            delete up;
        } else {
            AtomicBoolSet(&up->cancelled, true);
        }
    }
    if (win->uploadInFlight) {
        AtomicBoolSet(&win->uploadInFlight->cancelled, true);
        win->uploadInFlight = nullptr;
    }
}

bool HomeTransferOnMouseWheel(MainWindow* win, int delta) {
    HomeChromeCtrl* chrome = EnsureHomeChrome(win);
    if (chrome->transferList && chrome->transferList->visibility == Visibility::Visible) {
        int scrollStep = kHomeTransferListRowDy * 3;
        int scrollBy = delta > 0 ? -scrollStep : scrollStep;
        chrome->transferList->ScrollBy(scrollBy);
        return true;
    }
    return false;
}

bool HomeTransferVscroll(MainWindow* win, WPARAM wp) {
    HomeChromeCtrl* chrome = EnsureHomeChrome(win);
    if (chrome->transferList && chrome->transferList->visibility == Visibility::Visible) {
        USHORT vmsg = LOWORD(wp);
        int rowDy = kHomeListRowDy;
        int lineDy = rowDy, pageDy = rowDy * 3;
        int by = 0;
        switch (vmsg) {
            case SB_LINEUP:
                by = -lineDy;
                break;
            case SB_LINEDOWN:
                by = lineDy;
                break;
            case SB_PAGEUP:
                by = -pageDy;
                break;
            case SB_PAGEDOWN:
                by = pageDy;
                break;
            case SB_THUMBTRACK:
            case SB_THUMBPOSITION: {
                int pos = (int)(short)HIWORD(wp);
                if (win->overlayScrollV) pos = win->overlayScrollV->nTrackPos;
                by = pos - chrome->transferList->scrollY;
                break;
            }
            case SB_TOP:
                by = -chrome->transferList->scrollY;
                break;
            case SB_BOTTOM:
                by = INT_MAX;
                break;
        }
        chrome->transferList->ScrollBy(by);
        return true;
    }
    return false;
}

struct HomeSearchEdit : Edit {
    MainWindow* win = nullptr;

    void WndProc(ControlBase::WndProcEvent* ev) {
        if (ev->msg == WM_KEYDOWN && ev->wparam == VK_DOWN) {
            // down from the search box moves into the file list (issue #1136),
            // restoring the column we left from when going up
            if (win) {
                HomeSelectFromSearchReturnCol(win);
                HwndSetFocus(win->hwndCanvas);
                HwndInvalidate(win->hwndCanvas);
                HomePageShowSelectionTooltip(win);
            }
            ev->result = 0;
            ev->didHandle = true;
            return;
        }
        if (ev->msg == WM_KEYDOWN && ev->wparam == VK_ESCAPE) {
            SetText(StrL(""));
            if (win) {
                HwndSetFocus(win->hwndCanvas);
                win->RedrawAll(true);
            }
            ev->result = 0;
            ev->didHandle = true;
            return;
        }
        if (ev->msg == WM_MOUSEWHEEL) {
            // the home page scrolls, not the one-line edit
            ev->result = SendMessageW(GetParent(ev->hwnd), ev->msg, ev->wparam, ev->lparam);
            ev->didHandle = true;
            return;
        }
        Edit::WndProc(ev);
    }
};

// Cue banner when the search field is empty: "Search N files (Ctrl + F)".
static void UpdateHomeSearchCueBanner(MainWindow* win) {
    if (!win || !win->homeSearch) {
        return;
    }
    // Tr returns Str; pass .s into type-safe fmt for the format string.
    TempStr cue = fmt(Tr("Search %d files (Ctrl + F)").s, CountHomePageFiles());
    EditSetCueText(win->homeSearch, cue);
}

static void HomeSearchTextChanged(MainWindow* win) {
    win->homePageScrollY = 0;
    // the filter changed the list, so select its first entry (#1136)
    HomePageSelectFirst(win);
    HomePageRelayout(win);
    if (HomePageSelectTransferRow(win)) return;
    HwndInvalidate(win->hwndCanvas);
}

// the keyboard selection outline is hidden while the search box has the focus
static void HomeSearchFocusChanged(MainWindow* win) {
    HwndInvalidate(win->hwndCanvas);
}

static void PlaceHomeSearchEdit(MainWindow* win, const Rect& rcSearchBorder) {
    if (!win || !win->homeSearchLayout || rcSearchBorder.IsEmpty()) {
        return;
    }
    int searchEditDy = DpiScale(kSearchEditDy);
    Rect rcEdit = {rcSearchBorder.x + 1, rcSearchBorder.y + 1, rcSearchBorder.dx - 2, searchEditDy};
    LayoutToSize(win->homeSearchLayout, rcEdit.Size());
    win->homeSearchLayout->SetBounds(rcEdit);
}

static void EnsureHomeSearchCreated(MainWindow* win) {
    if (win->homeSearch) {
        UpdateHomeSearchCueBanner(win);
        return;
    }
    HWND parent = win->hwndCanvas;
    PlatformFont* font = HomePageFont(14);

    Edit::CreateArgs args;
    args.parent = parent;
    args.font = font;
    // the home page draws the box around it, so the edit has no border of its own
    auto* e = new HomeSearchEdit();
    e->win = win;
    e->Create(args);
    // Edit::Create wired Edit::WndProc; re-route to HomeSearchEdit for Esc/Down/wheel
    e->onWndProc = MkMethod1<HomeSearchEdit, ControlBase::WndProcEvent*, &HomeSearchEdit::WndProc>(e);
    e->SetColors(ThemeWindowTextColor(), ThemeControlBackgroundColor());
    e->onTextChanged = MkFunc0(HomeSearchTextChanged, win);
    e->onFocus = MkFunc0(HomeSearchFocusChanged, win);
    e->onKillFocus = MkFunc0(HomeSearchFocusChanged, win);
    win->homeSearch = e;
    UpdateHomeSearchCueBanner(win);
    // add left/right padding so text doesn't overlap the border
    int margin = DpiScale(6);
    EditSetMargins(e, margin, margin);
    // restore the query from before the edit control was destroyed
    // (e.g. by switching to a document tab and back)
    if (len(win->homeSearchQuery) > 0) {
        e->SetText(win->homeSearchQuery);
    }
    // the box is kSearchEditDy tall but the edit is only as tall as its text,
    // so a one-child HBox centers it in there instead of us doing that by hand
    auto* box = new HBox();
    box->alignCross = CrossAxisAlign::CrossCenter;
    box->AddChild(e, 1);
    win->homeSearchLayout = box;
    e->SetIsVisible(false);
}

void HomePageHideSearch(MainWindow* win) {
    if (win && win->homeSearch) {
        win->homeSearch->SetIsVisible(false);
    }
}

void HomePageDestroySearch(MainWindow* win) {
    if (!win || !win->homeSearch) {
        return;
    }
    TempStr query = win->homeSearch->GetTextTemp();
    str::ReplaceWithCopy(&win->homeSearchQuery, query);
    // destroying the edit's window pumps messages, and the canvas answers most
    // of them by calling us again (see WndProcCanvas), so drop our pointers
    // before deleting - otherwise the re-entered call deletes the tree twice
    ILayout* layout = win->homeSearchLayout;
    win->homeSearchLayout = nullptr;
    win->homeSearch = nullptr;
    // the layout owns the edit
    delete layout;
}

// after a theme change; the edit paints itself from these (see
// Edit::OnMessageReflect and the reflection in WndProcCanvas)
void HomePageUpdateSearchColors(MainWindow* win) {
    if (win->homeSearch) {
        win->homeSearch->SetColors(ThemeWindowTextColor(), ThemeControlBackgroundColor());
    }
}

// The search edit survives while the frame moves between monitors. Its HFONT
// and text margins do not follow WM_DPICHANGED automatically, and the page's
// cached rectangles were measured at the previous DPI.
void HomePageOnDpiChanged(MainWindow* win, int dpi) {
    HideHomeAboutHover(win);
    ClearHomeLayoutCache(win);
    if (!win || dpi <= 0) {
        return;
    }
    if (win->homeSearch) {
        int fontSize = DpiScaleByDpi(dpi, 14);
        win->homeSearch->SetFont(GetUserGuiFont(StrL("MS Shell Dlg"), fontSize));
        int margin = DpiScaleByDpi(dpi, 6);
        EditSetMargins(win->homeSearch, margin, margin);
    }
    HomePageRelayout(win);
    if (win->hwndCanvas) {
        HwndInvalidate(win->hwndCanvas, true);
    }
}

// --- scroll-friendly layout cache: full LayoutHomePage only when content/size/
// filter changes; pure scrollY changes just offset stored thumb rects ---
struct HomePageLayoutCache {
    bool valid = false;
    int dpi = 0;
    Rect canvasRc;
    int scrollY = 0;
    int nFiles = 0;
    bool listView = false;
    bool sortByFreq = false;
    bool showTips = false;
    bool isRtl = false;
    int tipIdx = -1;
    bool tipIsPromo = false;
    Str filterText; // owned

    Rect rcThumbsArea;
    Rect rcSearchBorder;
    Rect rcIconOpen;
    Rect rcIconListView;
    Rect rcIconThumbnailView;
    Rect rcLogo;
    Rect rcTip;
    Rect rcFreqRead;
    Rect rcOpenDoc;
    int totalContentDy = 0;
    int thumbsVisibleDy = 0;
    Rect rcTipText;
    bool hasTip = false;
    Vec<ThumbnailLayout> thumbs;
    StrVec filterWords;
    Vec<u8> highlighted;
};

// The layout belongs to the window: its home chrome entries are laid out and
// painted from these rects, so a second window must not overwrite them.
static HomePageLayoutCache& HomeLayout(MainWindow* win) {
    if (!win->homeLayout) {
        win->homeLayout = new HomePageLayoutCache();
    }
    return *win->homeLayout;
}

static void ClearHomeLayoutCache(MainWindow* win) {
    if (!win || !win->homeLayout) {
        return;
    }
    auto& c = *win->homeLayout;
    c.valid = false;
    str::Free(c.filterText);
    c.filterText = {};
    VecReset(c.thumbs);
    c.filterWords.Reset();
    VecReset(c.highlighted);
    c.hasTip = false;
    c.nFiles = 0;
    c.scrollY = 0;
}

// The cache holds raw FileState* (ThumbnailLayout::fs) owned by gSettings.
// Reloading settings frees and rebuilds those, so the cache has to be dropped
// first or hover / selection reads freed memory (crash 8c34d7eda). It is
// rebuilt on the next HomePageRelayout.
// must be called before the FileState objects the cache points at are freed
void HomePageInvalidateLayoutCache() {
    for (MainWindow* win : gWindows) {
        ClearHomeLayoutCache(win);
    }
}

void HomePageFocusSearch(MainWindow* win) {
    EnsureHomeSearchCreated(win);
    HomePageRelayout(win);
    if (win->homeSearch) {
        win->homeSearch->SetIsVisible(true);
        EditSetFocus(win->homeSearch);
        EditSelectAll(win->homeSearch);
    }
}

static void OffsetThumbnailLayouts(Vec<ThumbnailLayout>& thumbs, int dy) {
    if (dy == 0) {
        return;
    }
    for (ThumbnailLayout& t : thumbs) {
        t.rcCell.y += dy;
        t.rcPage.y += dy;
        t.rcText.y += dy;
        t.rcListRow.y += dy;
        t.rcListThumb.y += dy;
        t.rcListFileName.y += dy;
        t.rcListPath.y += dy;
        t.rcListSize.y += dy;
        t.rcListProgress.y += dy;
        t.rcListRemove.y += dy;
        t.rcListPin.y += dy;
        t.rcListBadge.y += dy;
    }
}

static TempStr HomeSearchQueryTemp(MainWindow* win) {
    if (win->homeSearch) {
        return win->homeSearch->GetTextTemp();
    }
    // edit is created after paint; keep filtering with the remembered query
    return win->homeSearchQuery;
}

static bool HomeLayoutCacheMatches(MainWindow* win, const Rect& rc, Str filterText) {
    auto& c = HomeLayout(win);
    if (!c.valid) {
        return false;
    }
    if (c.dpi != DpiGet()) {
        return false;
    }
    if (c.canvasRc != rc) {
        return false;
    }
    if (c.listView != HomePageIsListView()) {
        return false;
    }
    if (c.sortByFreq != (gSettings && gSettings->homePageSortByFrequentlyRead)) {
        return false;
    }
    if (c.showTips != (gSettings && gSettings->showTips)) {
        return false;
    }
    if (c.isRtl != IsUIRtl()) {
        return false;
    }
    if (c.tipIdx != gSelectedTipIdx || c.tipIsPromo != gSelectedIsPromo) {
        return false;
    }
    if (!str::Eq(c.filterText, filterText)) {
        return false;
    }
    // pin/remove/reorder changes FileState pointers or order → invalidate
    // (nFiles alone is not enough: pin does not change count)
    return true;
}

// true if cached thumb FileState* sequence still matches the current file list
static bool HomeLayoutCacheFilesMatch(MainWindow* win, const Vec<FileState*>& files) {
    auto& c = HomeLayout(win);
    if (len(files) != c.nFiles || len(c.thumbs) != c.nFiles) {
        return false;
    }
    for (int i = 0; i < c.nFiles; i++) {
        if (c.thumbs[i].fs != files[i]) {
            return false;
        }
    }
    return true;
}

static void SaveHomeLayoutCache(const HomePageLayout& l, Str filterText, int scrollY) {
    auto& c = HomeLayout(l.win);
    c.valid = true;
    c.dpi = DpiGet();
    c.canvasRc = l.rc;
    c.scrollY = scrollY;
    c.nFiles = len(l.thumbnails);
    c.listView = HomePageIsListView();
    c.sortByFreq = gSettings && gSettings->homePageSortByFrequentlyRead;
    c.showTips = gSettings && gSettings->showTips;
    c.isRtl = IsUIRtl();
    c.tipIdx = gSelectedTipIdx;
    c.tipIsPromo = gSelectedIsPromo;
    str::ReplaceWithCopy(&c.filterText, filterText);
    c.rcThumbsArea = l.rcThumbsArea;
    c.rcSearchBorder = l.rcSearchBorder;
    c.rcIconOpen = l.rcIconOpen;
    c.rcIconListView = l.rcIconListView;
    c.rcIconThumbnailView = l.rcIconThumbnailView;
    c.rcLogo = l.rcLogo;
    c.rcTip = l.rcTip;
    c.rcFreqRead = l.freqRead ? l.freqRead->lastBounds : Rect{};
    c.rcOpenDoc = l.openDoc ? l.openDoc->lastBounds : Rect{};
    c.totalContentDy = l.totalContentDy;
    c.thumbsVisibleDy = l.thumbsVisibleDy;
    c.rcTipText = l.rcTipText;
    c.hasTip = l.hasTip;
    c.thumbs = l.thumbnails;
    c.filterWords = l.filterWords;
    c.highlighted = l.highlighted;
}

// rebuild chrome VirtText + copy cached geometry into l (no full layout)
static void ApplyHomeLayoutCache(HomePageLayout& l, int scrollY) {
    auto* win = l.win;
    auto& c = HomeLayout(win);
    bool isRtl = IsUIRtl();

    // clamp scroll using cached content height
    int maxScrollY = std::max(0, c.totalContentDy - c.thumbsVisibleDy);
    if (scrollY > maxScrollY) {
        scrollY = maxScrollY;
        win->homePageScrollY = scrollY;
    }
    if (scrollY < 0) {
        scrollY = 0;
        win->homePageScrollY = 0;
    }

    int dy = c.scrollY - scrollY; // content moves opposite scroll direction
    OffsetThumbnailLayouts(c.thumbs, dy);
    c.scrollY = scrollY;

    l.rcThumbsArea = c.rcThumbsArea;
    l.rcSearchBorder = c.rcSearchBorder;
    l.rcIconOpen = c.rcIconOpen;
    l.rcIconListView = c.rcIconListView;
    l.rcIconThumbnailView = c.rcIconThumbnailView;
    l.rcLogo = c.rcLogo;
    l.rcTip = c.rcTip;
    l.totalContentDy = c.totalContentDy;
    l.thumbsVisibleDy = c.thumbsVisibleDy;
    l.rcTipText = c.rcTipText;
    l.hasTip = c.hasTip;
    l.thumbnails = c.thumbs;
    l.filterWords = c.filterWords;
    l.highlighted = c.highlighted;

    PlatformFont* hdrFont = HomePageFont(24);
    PlatformFont* fontText = HomePageFont(14);

    Str txt = Tr("Recently Opened");
    if (gSettings->homePageSortByFrequentlyRead) {
        txt = Tr("Frequently Read");
    }
    HomeChromeCtrl* chrome = EnsureHomeChrome(win);
    VirtText* hdr = chrome->hdr;
    hdr->SetText(txt);
    hdr->font = hdrFont;
    hdr->isRtl = isRtl;
    hdr->SetBounds(c.rcFreqRead);
    l.freqRead = hdr;

    VirtText* openDoc = chrome->openDoc->text;
    openDoc->SetText(Tr("Open..."));
    openDoc->font = fontText;
    openDoc->isRtl = isRtl;
    openDoc->withUnderline = false;
    openDoc->SetBounds(c.rcOpenDoc);
    l.openDoc = openDoc;
}

static void LayoutHomePage(HomePageLayout& l) {
    EnsureTipsParsed();

    Vec<FileState*> allFileStates;
    if (gSettings->homePageSortByFrequentlyRead) {
        FileHistoryGetFrequencyOrder(allFileStates);
    } else {
        FileHistoryGetRecentlyOpenedOrder(allFileStates);
    }
    auto rc = l.rc;
    auto* win = l.win;

    TempStr searchQuery = HomeSearchQueryTemp(win);
    bool hasFilter = searchQuery && searchQuery.s[0];
    if (hasFilter) {
        SplitFilterToWords(searchQuery, l.filterWords);
    }
    Vec<FileState*> fileStates;
    for (int i = 0; i < len(allFileStates); i++) {
        FileState* fs = allFileStates[i];
        // a state without a path can't be opened or thumbnailed - don't show it
        if (len(fs->filePath) == 0) {
            continue;
        }
        if (hasFilter) {
            TempStr baseName = path::GetBaseNameTemp(fs->filePath);
            if (!FilterMatches(baseName, l.filterWords)) {
                continue;
            }
        }
        VecAppend(fileStates, fs);
    }
    ServerFilesEnsureListed();
    AppendServerOnlyFiles(fileStates, l.filterWords);

    bool isRtl = IsUIRtl();
    PlatformFont* fontText = HomePageFont(13);

    // --- Pre-compute thumbnail grid x offset so header can align with it ---
    // use unfiltered count so layout stays stable when search filters results
    int nFilesForLayout = len(allFileStates);
    Size frame = ThumbnailFrameSize();
    int colsForLayout =
        (rc.dx - kThumbsMarginLeft - kThumbsMarginRight + kThumbsSpaceBetweenX) / (frame.dx + kThumbsSpaceBetweenX);
    int thumbsColsForLayout = std::max(colsForLayout, 1);
    int thumbsStartX = rc.x + kThumbsMarginLeft +
                       ((rc.dx - (thumbsColsForLayout * frame.dx) - ((thumbsColsForLayout - 1) * kThumbsSpaceBetweenX) -
                         kThumbsMarginLeft - kThumbsMarginRight) /
                        2);
    if (thumbsStartX < DpiScale(kInnerPadding)) {
        thumbsStartX = DpiScale(kInnerPadding);
    } else if (nFilesForLayout == 0) {
        thumbsStartX = kThumbsMarginLeft;
    }
    int thumbsContentWidth = (thumbsColsForLayout * frame.dx) + ((thumbsColsForLayout - 1) * kThumbsSpaceBetweenX);

    // --- Step 1: one header row. The brand ends on the first column's right
    // edge, the Open link and view icons end on the last column's, and the
    // search field sits on the center line between them ---
    Rect rcIconView(0, 0, 0, 0);
    rcIconView.dx = rcIconView.dy = HomePageIconSize();

    HomeChromeCtrl* chrome = EnsureHomeChrome(win);
    // the section title is no longer shown; empty bounds keep it unpainted
    VirtText* hdr = chrome->hdr;
    hdr->SetBounds({});
    l.freqRead = hdr;

    int searchEditDy = DpiScale(kSearchEditDy);
    int searchThumbsGap = DpiScale(kSearchThumbnailsGapY);
    int borderDy = searchEditDy + 2; // 1px border on each side

    chrome->logo->font = HomeBrandFont();
    Size logoRowSize = chrome->logoRow->GetIdealSize();

    int hdrY = DpiScale(kHomeHeaderTopY);
    int iconGap = DpiScale(4);
    int rowDy = std::max({rcIconView.dy, borderDy, logoRowSize.dy});
    // every row item (brand, link, search box, view icons) is centered on the
    // row's vertical centerline
    int centerY = hdrY + (rowDy / 2);
    int viewIconsDx = (2 * rcIconView.dx) + iconGap;

    VirtText* openDoc = chrome->openDoc->text;
    openDoc->SetText(Tr("Open..."));
    openDoc->font = fontText;
    openDoc->isRtl = isRtl;
    openDoc->withUnderline = false;
    Size txtSize = openDoc->GetIdealSize(true);
    int iconDx = HomePageIconSize();

    HomeHeaderIn hin;
    hin.gridX = thumbsStartX;
    hin.gridDx = thumbsContentWidth;
    hin.pageX = DpiScale(kInnerPadding);
    hin.pageDx = rc.dx - (2 * hin.pageX);
    hin.firstColDx = frame.dx;
    hin.brandDx = logoRowSize.dx;
    hin.openIconDx = iconDx;
    hin.openTextGap = DpiScale(6);
    hin.openTextDx = txtSize.dx;
    hin.viewIconsDx = viewIconsDx;
    hin.gapX = DpiScale(16);
    hin.searchMinDx = DpiScale(200);
    hin.searchMaxDx = DpiScale(kHomeSearchMaxDx);
    HomeHeaderOut hdrRow;
    LayoutHomeHeader(hin, hdrRow);

    l.rcLogo = {};
    if (hdrRow.showBrand) {
        l.rcLogo = {hdrRow.brandX, centerY - (logoRowSize.dy / 2), logoRowSize.dx, logoRowSize.dy};
    }

    /* view-mode icons at the right edge */
    l.rcIconThumbnailView = {hdrRow.viewIconsX, centerY - (rcIconView.dy / 2), rcIconView.dx, rcIconView.dy};
    l.rcIconListView = {l.rcIconThumbnailView.x + rcIconView.dx + iconGap, l.rcIconThumbnailView.y, rcIconView.dx,
                        rcIconView.dy};

    /* "Open..." link before the icons */
    Rect rcIconOpen(hdrRow.openX, centerY - (iconDx / 2), iconDx, iconDx);
    Rect rcOpenDoc;
    if (hdrRow.showOpenText) {
        rcOpenDoc = {rcIconOpen.x + iconDx + hin.openTextGap, centerY - (txtSize.dy / 2), txtSize.dx, txtSize.dy};
    }
    l.rcSearchBorder = {hdrRow.searchX, centerY - (borderDy / 2), hdrRow.searchDx, borderDy};

    if (isRtl) {
        auto mirrorX = [&rc](Rect& r) { r.x = rc.dx - r.x - r.dx; };
        mirrorX(l.rcLogo);
        mirrorX(l.rcIconThumbnailView);
        mirrorX(l.rcIconListView);
        mirrorX(rcIconOpen);
        mirrorX(rcOpenDoc);
        mirrorX(l.rcSearchBorder);
    }
    l.rcIconOpen = rcIconOpen;
    openDoc->SetBounds(rcOpenDoc);
    l.openDoc = openDoc;

    int headerBottomY = hdrY + rowDy + searchThumbsGap;

    // --- Step 2: calculate tip area at the bottom (before thumbnails) ---
    int tipHeight = 0;
    PlatformFont* fontTip = HomePageFont(12);
    HomeTipCtrl* tipCtrl = EnsureHomeChrome(l.win)->tip;
    tipCtrl->SetTipLine(SelectedTipLine(), fontTip);
    VirtRichText* tip = tipCtrl->rich;
    if (tip) {
        int tipPadding = DpiScale(8);
        tipHeight = tip->MinIntrinsicHeight(hdrRow.rowDx) + (2 * tipPadding);
    }

    // --- Step 3: middle area for thumbnails/list ---
    // content starts directly after headerBottomY (which includes kSearchThumbnailsGapY)
    int thumbsTopY = headerBottomY;
    int thumbsBottomY = rc.dy - tipHeight - kThumbsMiddleMargin;
    int thumbsVisibleDy = std::max(0, thumbsBottomY - thumbsTopY);

    l.rcThumbsArea = {0, thumbsTopY, rc.dx, thumbsVisibleDy};
    logf("HomePage: rcSearchBorder=(%d,%d,%d,%d) rcThumbsArea=(%d,%d,%d,%d)\n", l.rcSearchBorder.x, l.rcSearchBorder.y,
         l.rcSearchBorder.dx, l.rcSearchBorder.dy, l.rcThumbsArea.x, l.rcThumbsArea.y, l.rcThumbsArea.dx,
         l.rcThumbsArea.dy);

    int nFiles = len(fileStates);
    bool showList = HomePageIsListView();
    // Leave room above the first row so RoundRect / selection outline top edges
    // aren't clipped by rcThumbsArea (they extend a few px upward).
    int thumbsContentPadTop = showList ? DpiScale(2) : DpiScale(5);
    int thumbsRows = 0;
    int thumbsContentDy = 0;
    if (showList) {
        thumbsRows = nFiles;
        thumbsContentDy = nFiles * kHomeListRowDy;
    } else {
        thumbsRows = (nFiles + thumbsColsForLayout - 1) / thumbsColsForLayout;
        if (thumbsRows > 0) {
            // the last row's caption hangs below its thumbnails (issue #6234)
            thumbsContentDy = (thumbsRows * (frame.dy + kThumbsSpaceBetweenY)) - kThumbsSpaceBetweenY +
                              kThumbsCaptionGapY + kThumbsCaptionDy;
        }
    }
    if (thumbsContentDy > 0) {
        thumbsContentDy += thumbsContentPadTop;
    }

    int scrollY = win->homePageScrollY;
    int maxScrollY = std::max(0, thumbsContentDy - thumbsVisibleDy);
    if (scrollY > maxScrollY) {
        scrollY = maxScrollY;
        win->homePageScrollY = scrollY;
    }
    l.totalContentDy = thumbsContentDy;
    l.thumbsVisibleDy = thumbsVisibleDy;

    Point ptOff(thumbsStartX, thumbsTopY + thumbsContentPadTop - scrollY);

    if (showList) {
        int listX = thumbsStartX;
        if (isRtl) {
            listX = rc.dx - thumbsStartX - thumbsContentWidth;
        }
        int listIconDx = l.rcIconListView.dx;
        int listIconGap = DpiScale(6);
        // fixed size column — never call file::GetSize during layout (disk/network I/O)
        int listSizeDx = DpiScale(56);
        bool showProgress = gSettings && gSettings->showHomePageReadingProgress;
        int listProgressDx = showProgress ? DpiScale(56) : 0;
        int listProgressGap = listProgressDx > 0 ? listIconGap : 0;
        // one-row margin so a quick scroll still has measured name/path splits ready
        int listPrefetchY = kHomeListRowDy;
        for (int row = 0; row < nFiles; row++) {
            ThumbnailLayout& thumb = *VecAppendBlanks(l.thumbnails, 1);
            thumb.fileSize = kSizeNotFetched;
            FileState* fs = fileStates[row];
            thumb.fs = fs;
            Rect rcRow(listX, ptOff.y + (row * kHomeListRowDy), thumbsContentWidth, kHomeListRowDy);
            thumb.rcListRow = rcRow;
            bool onScreen = IsHomeThumbOnScreen(rcRow, l.rcThumbsArea, listPrefetchY);

            Rect rcThumb(rcRow.x, rcRow.y + ((rcRow.dy - kHomeListThumbDy) / 2), kHomeListThumbDx, kHomeListThumbDy);
            Rect rcPin(rcRow.x + rcRow.dx - listIconDx, rcRow.y + ((rcRow.dy - listIconDx) / 2), listIconDx,
                       listIconDx);
            Rect rcRemove(rcPin.x - listIconGap - listIconDx, rcPin.y, listIconDx, listIconDx);
            Rect rcSize(rcRemove.x - listIconGap - listSizeDx, rcRow.y, listSizeDx, rcRow.dy);
            Rect rcProgress(rcSize.x - listProgressGap - listProgressDx, rcRow.y, listProgressDx, rcRow.dy);
            Rect rcFileName(rcThumb.x + rcThumb.dx + kHomeListRowGapDx, rcRow.y,
                            rcProgress.x - (rcThumb.x + rcThumb.dx + kHomeListRowGapDx) - kHomeListRowGapDx, rcRow.dy);
            if (isRtl) {
                rcThumb.x = rcRow.x + rcRow.dx - rcThumb.dx;
                rcPin.x = rcRow.x;
                rcRemove.x = rcPin.x + listIconDx + listIconGap;
                rcSize.x = rcRemove.x + listIconDx + listIconGap;
                rcProgress.x = rcSize.x + rcSize.dx + listProgressGap;
                rcFileName.x = rcProgress.x + rcProgress.dx + kHomeListRowGapDx;
                rcFileName.dx = rcThumb.x - rcFileName.x - kHomeListRowGapDx;
            }
            rcFileName.dx = std::max(rcFileName.dx, 0);
            // rcFileName is the whole name+path span; MeasureHomeListRowText()
            // splits it when the row is first painted. Doing it here would
            // measure text for every history entry on every layout, and doing it
            // only for rows that happen to be on screen *now* left rows scrolled
            // in later without their directory (#5870 follow-up).
            thumb.rcListThumb = rcThumb;
            thumb.rcListPin = rcPin;
            thumb.rcListRemove = rcRemove;
            thumb.rcListSize = rcSize;
            thumb.rcListProgress = rcProgress;
            thumb.rcListFileName = rcFileName;
            // already-cached in-memory thumb size only (no LoadThumbnail / disk)
            if (onScreen && fs->thumbnail) {
                thumb.szThumb = Size(fs->thumbnail->width, fs->thumbnail->height);
            }
        }
    } else {
        int thumbPrefetchY = frame.dy + kThumbsSpaceBetweenY;
        for (int row = 0; row < thumbsRows; row++) {
            for (int col = 0; col < thumbsColsForLayout; col++) {
                if ((row * thumbsColsForLayout) + col >= nFiles) {
                    // no more files to display
                    thumbsRows = col > 0 ? row + 1 : row;
                    break;
                }
                ThumbnailLayout& thumb = *VecAppendBlanks(l.thumbnails, 1);
                thumb.fileSize = kSizeNotFetched;
                FileState* fs = fileStates[(row * thumbsColsForLayout) + col];
                thumb.fs = fs;

                Rect rcCell(ptOff.x + (col * (frame.dx + kThumbsSpaceBetweenX)),
                            ptOff.y + (row * (frame.dy + kThumbsSpaceBetweenY)), frame.dx, frame.dy);
                if (isRtl) {
                    rcCell.x = rc.dx - rcCell.x - rcCell.dx;
                }
                bool onScreen = IsHomeThumbOnScreen(rcCell, l.rcThumbsArea, thumbPrefetchY);
                Rect rcPage = rcCell;
                // only use already-resident thumbnails for aspect adjust — never LoadThumbnail
                // during layout (disk I/O dominated scroll/paint CPU)
                if (onScreen && fs->thumbnail) {
                    Size szThumb(fs->thumbnail->width, fs->thumbnail->height);
                    // a thumbnail smaller than the frame (a whole page, a cover)
                    // sits at the bottom of its cell, centered
                    if (szThumb != frame) {
                        Size drawn = ThumbnailDrawSize(szThumb, frame);
                        rcPage = Rect(rcCell.x + ((rcCell.dx - drawn.dx) / 2), rcCell.y + rcCell.dy - drawn.dy,
                                      drawn.dx, drawn.dy);
                    }
                    thumb.szThumb = szThumb;
                }
                thumb.rcCell = rcCell;
                thumb.rcPage = rcPage;
                thumb.rcText = Rect(rcCell.x, rcCell.y + rcCell.dy + kThumbsCaptionGapY, rcCell.dx, kThumbsCaptionDy);
            }
        }
    }

    // layout tip at the bottom
    if (tip) {
        Rect rcClient = HwndClientRect(win->hwndCanvas);
        int tipPadding = DpiScale(8);

        int tipY = rcClient.dy - tipHeight;
        // background spans full window width
        l.rcTip = {0, tipY, rcClient.dx, tipHeight};
        l.hasTip = true;

        // text area aligned with the header row
        int tipStartX = hdrRow.rowX;
        if (isRtl) {
            tipStartX = rc.dx - hdrRow.rowX - hdrRow.rowDx;
        }
        int tipStartY = tipY + tipPadding;
        l.rcTipText = {tipStartX, tipStartY, hdrRow.rowDx, tip->MinIntrinsicHeight(hdrRow.rowDx)};
    }
}

static void DrawHomeViewButton(Gfx* gfx, Pixmap* icon, Rect r, bool selected, bool hovered) {
    if (selected || hovered) {
        Color bg = AccentColor(ThemeMainWindowBackgroundColor(), selected ? 28 : 14);
        gfx->FillRoundedRect(r, DpiScale(4), bg);
    }
    if (icon) {
        gfx->DrawPixmap(icon, {r.x, r.y, icon->width, icon->height});
    }
}

static Rect FitRectInRect(Size src, Rect dst) {
    if (src.dx <= 0 || src.dy <= 0 || dst.dx <= 0 || dst.dy <= 0) {
        return dst;
    }
    int dx = dst.dx;
    int dy = src.dy * dx / src.dx;
    if (dy > dst.dy) {
        dy = dst.dy;
        dx = src.dx * dy / src.dy;
    }
    Rect r(dst.x + ((dst.dx - dx) / 2), dst.y + ((dst.dy - dy) / 2), dx, dy);
    return r;
}

static TempStr FileSizeForHomeListTemp(i64 size) {
    if (size < 0) {
        return str::DupTemp(StrL(""));
    }
    return str::FormatSizeShortTemp(size, nullptr);
}

// light blue outline marking the keyboard-selected list row (issue #1136).
// A fixed color: it has to read as "selected" against both the light and the
// dark page background. A thumbnail gets a ring in the text color instead
constexpr Color kHomeSelectionColor = MkRgb(0x4c, 0xa6, 0xff);

static void DrawHomeRoundedOutline(Gfx* gfx, const Rect& r, int radius, Color color, int thickness) {
    Rect line = r;
    for (int i = 0; i < thickness && !line.IsEmpty(); i++) {
        gfx->FillRoundedRect(line, std::max(radius - (2 * i), 1), kColorTransparent, color);
        line.Inflate(-1, -1);
    }
}

static void DrawHomeSelectionOutline(Gfx* gfx, const Rect& r, int radius) {
    int penDx = DpiScale(2);
    Color col = HomePageIsListView() ? kHomeSelectionColor : ThemeWindowTextColor();
    DrawHomeRoundedOutline(gfx, r, radius, col, penDx);
}

// SumatraPDF Web's Server badge: amber pill, teal on a dark theme; "Server ≠"
// when the server copy has a different size
constexpr Color kServerBadgeBg = MkRgb(0x8a, 0x5a, 0x00);
constexpr Color kServerBadgeBgDark = MkRgb(0x11, 0x5e, 0x59);
constexpr Color kServerBadgeFgDark = MkRgb(0xcc, 0xfb, 0xf1);

static Str ServerBadgeLabel(ServerFileState st) {
    return st == ServerFileState::Differs ? Tr("Server ≠") : Tr("Server");
}

static Size HomeServerBadgeSize(Gfx* gfx, ServerFileState st) {
    if (st == ServerFileState::None) {
        return {};
    }
    Size sz = gfx->MeasureText(ServerBadgeLabel(st), HomePageFont(11));
    return {sz.dx + DpiScale(12), sz.dy + DpiScale(2)};
}

static void DrawHomeServerBadge(Gfx* gfx, Rect r, ServerFileState st) {
    if (st == ServerFileState::None || r.IsEmpty()) {
        return;
    }
    bool light = IsLightColor(ThemeMainWindowBackgroundColor());
    Color bg = light ? kServerBadgeBg : kServerBadgeBgDark;
    Color fg = light ? kColWhite : kServerBadgeFgDark;
    gfx->FillRoundedRect(r, r.dy / 2, bg);
    gfx->DrawText(ServerBadgeLabel(st), r, gfxTextCenter | gfxTextVCenter, HomePageFont(11), fg);
}

// Give the file name the width it needs and put the directory path in what's
// left, right-aligned (mirrored for RTL). Done on first paint of a row, not
// during layout: measuring every history entry made layout (and so scrolling)
// slow, and measuring only the rows visible at layout time meant rows scrolled
// into view later never got a directory.
static void MeasureHomeListRowText(Gfx* gfx, ThumbnailLayout& thumb, PlatformFont* font, bool isRtl) {
    if (thumb.listTextMeasured) {
        return;
    }
    thumb.listTextMeasured = true;

    Rect rcFileName = thumb.rcListFileName;
    TempStr fileName = path::GetBaseNameTemp(thumb.fs->filePath);
    int nameDx = gfx->MeasureText(fileName, font).dx + DpiScale(4);
    // the Server badge goes right after the name
    Size badge = HomeServerBadgeSize(gfx, HomeServerState(thumb));
    int badgeDx = badge.dx > 0 ? badge.dx + kHomeListRowGapDx : 0;
    int minPathDx = DpiScale(80);
    // a server-only file isn't in a directory yet
    bool noPath = IsServerOnlyFile(thumb.fs->filePath);
    if (badgeDx == 0 && (noPath || nameDx + kHomeListRowGapDx + minPathDx > rcFileName.dx)) {
        // no room for a path, the name gets the whole span
        return;
    }
    if (noPath || nameDx + badgeDx + kHomeListRowGapDx + minPathDx > rcFileName.dx) {
        nameDx = std::min(nameDx, std::max(rcFileName.dx - badgeDx, 0));
    } else {
        int pathDx = rcFileName.dx - nameDx - badgeDx - kHomeListRowGapDx;
        int pathX = isRtl ? rcFileName.x : rcFileName.x + nameDx + badgeDx + kHomeListRowGapDx;
        thumb.rcListPath = Rect(pathX, rcFileName.y, pathDx, rcFileName.dy);
    }
    if (isRtl) {
        rcFileName.x = rcFileName.x + rcFileName.dx - nameDx;
    }
    rcFileName.dx = nameDx;
    thumb.rcListFileName = rcFileName;
    if (badge.dx > 0) {
        int y = rcFileName.y + ((rcFileName.dy - badge.dy) / 2);
        int x = isRtl ? rcFileName.x - kHomeListRowGapDx - badge.dx : rcFileName.x + nameDx + kHomeListRowGapDx;
        thumb.rcListBadge = Rect(x, y, badge.dx, badge.dy);
    }
}

// True when keyboard focus is in the home search box (hide list selection then).
static bool HomeSearchHasFocus(MainWindow* win) {
    return win && win->homeSearch && GetFocus() == win->homeSearch->hwnd;
}

static void DrawHomeListRow(Gfx* gfx, ThumbnailLayout& thumb, const StrVec& filterWords, Vec<u8>& highlighted,
                            PlatformFont* fontText, Color backgroundColor, bool isRtl, bool isSelected) {
    FileState* fs = thumb.fs;
    Rect row = thumb.rcListRow;
    MeasureHomeListRowText(gfx, thumb, fontText, isRtl);
    if (isSelected) {
        DrawHomeSelectionOutline(gfx, HomeSelectionOutlineRect(thumb), 4);
    }

    if (gShowListSeparatorLine) {
        Color lineCol = AccentColor(ThemeMainWindowBackgroundColor(), 30);
        gfx->DrawLine(Rect(row.x, row.y + row.dy - 1, row.dx, 0), lineCol);
    }

    // LoadThumbnail only hits disk the first time; result stays on fs->thumbnail
    Pixmap* thumbImg = LoadThumbnail(fs);
    Rect thumbBox = thumb.rcListThumb;
    if (thumbImg) {
        Size szThumb(thumbImg->width, thumbImg->height);
        Rect thumbDst = FitRectInRect(szThumb, thumbBox);
        gfx->DrawPixmap(thumbImg, thumbDst);
        thumb.szThumb = szThumb;
    }
    Str path = fs->filePath;
    TempStr fileName = path::GetBaseNameTemp(path);
    u32 nameFmt = gfxTextEllipsis | gfxTextVCenter | (isRtl ? gfxTextRight : gfxTextLeft);
    DrawMaybeHighlightedText(gfx, thumb.rcListFileName, fileName, filterWords, highlighted, backgroundColor, isRtl,
                             false, nameFmt, fontText, ThemeWindowTextColor());
    DrawHomeServerBadge(gfx, thumb.rcListBadge, HomeServerState(thumb));

    // directory path, right-aligned and muted, in the space the file name doesn't need.
    // Must use DrawTextW: dirPath is UTF-8; DrawTextA treated it as the system ANSI
    // code page and mangled non-ASCII path characters (#5824).
    if (!thumb.rcListPath.IsEmpty()) {
        TempStr dirPath = path::GetDirTemp(path);
        u32 pathFmt = gfxTextVCenter | gfxTextPathEllipsis | (isRtl ? gfxTextLeft : gfxTextRight);
        Rect pathRect = thumb.rcListPath;
        gfx->DrawText(dirPath, pathRect, pathFmt, fontText, ThemeWindowDarkerTextColor());
    }

    // file::GetSize once per row, then cache on ThumbnailLayout (scroll reuses
    // it). kSizeNotFetched = not tried; kSizeFetchFail = GetSize failed; >= 0
    // is a real size (including empty files).
    bool serverOnly = IsServerOnlyFile(path);
    TempStr fileSize = FileSizeForHomeListTemp(serverOnly ? ServerFileSize(path) : HomeFileSize(thumb));
    u32 sizeFmt = gfxTextVCenter | gfxTextEllipsis | (isRtl ? gfxTextLeft : gfxTextRight);
    Rect sizeRect = thumb.rcListSize;
    gfx->DrawText(fileSize, sizeRect, sizeFmt, fontText, ThemeWindowTextColor());

    if (!thumb.rcListProgress.IsEmpty()) {
        TempStr progress = FormatFileStateProgressTemp(fs);
        if (len(progress) > 0) {
            u32 progFmt = gfxTextVCenter | gfxTextEllipsis | (isRtl ? gfxTextLeft : gfxTextRight);
            gfx->DrawText(progress, thumb.rcListProgress, progFmt, fontText, ThemeWindowTextColor());
        }
    }

    // a server-only file has no history entry to pin
    if (serverOnly) {
        return;
    }
    if (fs->isPinned) {
        gfx->FillRect(thumb.rcListPin, ThemeControlBackgroundColor());
    }
    {
        int pinDx = thumb.rcListPin.dx > 0 ? thumb.rcListPin.dx : DpiScale(16);
        int pinDy = thumb.rcListPin.dy > 0 ? thumb.rcListPin.dy : pinDx;
        Pixmap* pin = GetCachedPixmapForSvg(Str(gIconPin), pinDx, pinDy);
        if (pin) {
            gfx->DrawPixmap(pin, thumb.rcListPin);
        }
    }
}

// a soft shadow under the page: three translucent layers, each a little
// larger and lower than the last
static void DrawHomeThumbnailShadow(Gfx* gfx, const Rect& page) {
    bool light = IsLightColor(ThemeMainWindowBackgroundColor());
    u8 alphas[] = {light ? (u8)10 : (u8)40, light ? (u8)14 : (u8)50, light ? (u8)26 : (u8)80};
    for (int i = 0; i < 3; i++) {
        int grow = DpiScale(3 - i);
        Rect r(page.x - grow, page.y + DpiScale(i + 1), page.dx + (2 * grow), page.dy + grow);
        gfx->FillRects(&r, 1, kColBlack, alphas[i]);
    }
}

// one thumbnail: the page image with a hairline and a shadow, the caption
// (with search-filter highlights) and the page count under it
static void DrawHomeThumbnail(Gfx* gfx, ThumbnailLayout& thumb, const StrVec& filterWords, Vec<u8>& highlighted,
                              PlatformFont* fontText, Color backgroundColor, bool isRtl) {
    FileState* fs = thumb.fs;
    const Rect& page = thumb.rcPage;
    DrawHomeThumbnailShadow(gfx, page);
    // disk load only first time; stays on fs->thumbnail afterwards
    Pixmap* thumbImg = LoadThumbnail(fs);
    if (thumbImg) {
        Size size(thumbImg->width, thumbImg->height);
        if (size != thumb.szThumb) {
            HomePageThumbnailChanged(fs);
            thumb.szThumb = size;
        }
        gfx->PushClip(page);
        // note: we used to invert bitmaps in dark theme but that doesn't
        // make sense for thumbnails
        gfx->DrawPixmap(thumbImg, page);
        gfx->PopClip();
    } else {
        gfx->FillRect(page, ThemeControlBackgroundColor());
    }
    gfx->DrawRect(page, ThemeEdgeColor());
    // opposite the close button
    ServerFileState srv = HomeServerState(thumb);
    Size badge = HomeServerBadgeSize(gfx, srv);
    if (badge.dx > 0) {
        int margin = DpiScale(4);
        int x = isRtl ? page.x + page.dx - margin - badge.dx : page.x + margin;
        DrawHomeServerBadge(gfx, Rect(x, page.y + margin, badge.dx, badge.dy), srv);
    }

    float progress = 0;
    TempStr meta = HomeThumbnailMetaTemp(fs, &progress);
    if (progress > 0) {
        int dx = (int)((float)page.dx * progress);
        int x = isRtl ? page.x + page.dx - dx : page.x;
        gfx->FillRect({x, page.y + page.dy - kThumbsProgressDy, dx, kThumbsProgressDy}, ThemeAccentColor());
    }

    Rect rcName = thumb.rcText;
    rcName.dy = kThumbsCaptionLineDy;
    Str path = fs->filePath;
    TempStr fileName = path::GetBaseNameTemp(path);
    u32 fmt = gfxTextEllipsis | (isRtl ? gfxTextRight : gfxTextLeft);
    DrawMaybeHighlightedText(gfx, rcName, fileName, filterWords, highlighted, backgroundColor, isRtl, false, fmt,
                             fontText, ThemeWindowTextColor());
    if (len(meta) > 0) {
        Rect rcMeta(rcName.x, rcName.y + rcName.dy, rcName.dx, thumb.rcText.dy - rcName.dy);
        gfx->DrawText(meta, rcMeta, fmt, HomePageFont(12), ThemeWindowDarkerTextColor());
    }
}

// Slack so the first/last row's rounded outline isn't cut by rcThumbsArea.
// The search field and tip band stay outside this clip (issue #5978).
static Rect HomeOutlinePaintClip(const Rect& thumbsArea, const Rect& searchBorder, const Rect& tip, bool hasTip) {
    if (thumbsArea.IsEmpty()) {
        return {};
    }
    Rect clip = thumbsArea;
    clip.Inflate(0, DpiScale(8));
    if (!searchBorder.IsEmpty() && clip.y < searchBorder.Bottom()) {
        int d = searchBorder.Bottom() - clip.y;
        clip.y += d;
        clip.dy -= d;
    }
    if (hasTip && !tip.IsEmpty() && clip.y + clip.dy > tip.y) {
        clip.dy = tip.y - clip.y;
    }
    if (clip.dx <= 0 || clip.dy <= 0) {
        return {};
    }
    return clip;
}

static TempStr RectCsvTemp(const Rect& r) {
    return fmt("%d,%d,%d,%d", r.x, r.y, r.dx, r.dy);
}

static bool HomeVScrollShown(MainWindow* win) {
    auto& c = HomeLayout(win);
    if (ScrollbarsUseOverlay()) {
        return win->overlayScrollV && c.valid && c.totalContentDy > c.thumbsVisibleDy;
    }
    return (GetWindowLongW(win->hwndCanvas, GWL_STYLE) & WS_VSCROLL) != 0;
}

// The home page's keyboard state: which entry the arrows have selected, how
// many entries are currently shown (the search box filters them) and whether
// the search box has the focus. A test driving the home page with keys waits on
// this instead of sleeping after each key, which is what made tests/issue-1136
// flaky: a key posted while focus was still moving went to the wrong window.
// search / outline / outlineFull are canvas rects so a test can check that the
// hover outline does not paint over the search field (issue #5978).
TempStr HomeSelectionResultTemp(int* exitCodeOut) {
    auto finish = [&](int code, TempStr s) -> TempStr {
        if (exitCodeOut) {
            *exitCodeOut = code;
        }
        return s;
    };
    MainWindow* win = len(gWindows) > 0 ? gWindows[0] : nullptr;
    if (!win) {
        return finish(2, str::DupTemp(StrL("NOTREADY no-window")));
    }
    auto& c = HomeLayout(win);
    HomeEntriesCtrl* entriesCtrl = HomeEntries(win);
    if (!c.valid || !entriesCtrl) {
        return finish(2, str::DupTemp(StrL("NOTREADY no-layout")));
    }
    int sel = win->homePageSelIdx;
    Str path;
    if (sel >= 0 && sel < len(c.thumbs) && c.thumbs[sel].fs) {
        path = c.thumbs[sel].fs->filePath;
    }
    int searchFocus = HomeSearchHasFocus(win) ? 1 : 0;
    // the search box is created while the home page lays out; until it exists
    // Up from the first row has nowhere to move the focus to
    int searchBox = win->homeSearch ? 1 : 0;
    Rect search = c.rcSearchBorder;
    Rect outlineFull;
    Rect outline;
    const auto& selection = entriesCtrl->selection;
    bool showSel = !HomePageIsListView() && !searchFocus && sel >= 0 && sel < len(c.thumbs);
    showSel = showSel && (!selection.explicitSelection || selection.Contains(path));
    if (showSel) {
        outlineFull = HomeSelectionOutlineRect(c.thumbs[sel]);
        outline = outlineFull.Intersect(HomeOutlinePaintClip(c.rcThumbsArea, c.rcSearchBorder, c.rcTip, c.hasTip));
    }
    // caption rect of the last thumbnail: with the band scrolled to the bottom
    // it must fit inside the thumbs area (issue #6234)
    Rect lastCaption;
    if (!HomePageIsListView() && len(c.thumbs) > 0) {
        lastCaption = c.thumbs[len(c.thumbs) - 1].rcText;
    }
    // the tip shown (promo or tip, index) and its band, for picking another one
    Rect tipRect = c.hasTip ? c.rcTip : Rect{};
    // the header row's items, which must not overlap (issue #6367)
    Rect open = c.rcIconOpen.Union(c.rcOpenDoc);
    Rect views = c.rcIconThumbnailView.Union(c.rcIconListView);
    Rect tipText = c.hasTip ? c.rcTipText : Rect{};
    TempStr header = fmt("vbar=%d logo=%s open=%s views=%s tipText=%s", HomeVScrollShown(win) ? 1 : 0,
                         RectCsvTemp(c.rcLogo), RectCsvTemp(open), RectCsvTemp(views), RectCsvTemp(tipText));
    str::Builder out;
    out.Append(fmt(
        "OK sel=%d entries=%d searchFocus=%d searchBox=%d search=%s outline=%s outlineFull=%s path=%s "
        "listView=%d listIcon=%s thumbsArea=%s lastCaption=%s tip=%d,%d tipRect=%s %s",
        sel, len(c.thumbs), searchFocus, searchBox, RectCsvTemp(search), RectCsvTemp(outline), RectCsvTemp(outlineFull),
        path, HomePageIsListView() ? 1 : 0, RectCsvTemp(c.rcIconListView), RectCsvTemp(c.rcThumbsArea),
        RectCsvTemp(lastCaption), gSelectedIsPromo ? 1 : 0, gSelectedTipIdx, RectCsvTemp(tipRect), header));
    out.Append(fmt("\nmarquee=%s selected=", RectCsvTemp(selection.marquee)));
    for (int i = 0; i < len(c.thumbs); i++) {
        if (selection.Contains(c.thumbs[i].fs->filePath)) {
            out.Append(fmt("%d,", i));
        }
    }
    return finish(0, ToStrTemp(out));
}

// What the home page list drew for each row: the path, the size text as drawn,
// and the size column's rect. Reads the layout cache, so it needs a paint to
// have happened; NOTREADY until then. A test can't sample the size text from
// the pixels instead: the column's position depends on the window width, the
// DPI and the theme, so a fixed sample band lands on the path (identical for
// two renders of the same file) on any other machine. Used by tests/issue-5870.ts.
TempStr HomeListRowsResultTemp(int* exitCodeOut) {
    str::Builder out;
    auto finish = [&](int code) -> TempStr {
        if (exitCodeOut) {
            *exitCodeOut = code;
        }
        return ToStrTemp(out);
    };

    MainWindow* win = len(gWindows) > 0 ? gWindows[0] : nullptr;
    if (!win) {
        out.Append(StrL("NOTREADY no-window\n"));
        return finish(2);
    }
    auto& c = HomeLayout(win);
    if (!c.valid) {
        out.Append(StrL("NOTREADY no-layout\n"));
        return finish(2);
    }
    if (!c.listView) {
        out.Append(StrL("ERROR not-list-view\n"));
        return finish(1);
    }
    out.Append(fmt("OK rows=%d\n", len(c.thumbs)));
    for (int i = 0; i < len(c.thumbs); i++) {
        ThumbnailLayout& t = c.thumbs[i];
        Rect r = t.rcListSize;
        Str path = t.fs ? t.fs->filePath : Str{};
        // fileSize is fetched when a row is first drawn, so an off-screen row
        // still reads kSizeNotFetched and its size text is empty
        TempStr progress;
        if (gSettings && gSettings->showHomePageReadingProgress) {
            progress = FormatFileStateProgressTemp(t.fs);
        }
        if (str::IsNull(progress)) {
            progress = StrL("");
        }
        out.Append(fmt("row=%d size='%s' sizeRect=%d,%d,%d,%d progress='%s' path=%s\n", i,
                       FileSizeForHomeListTemp(t.fileSize), r.x, r.y, r.dx, r.dy, progress, path));
        // 0: not on the server, 1: same size, 2: different size
        out.Append(fmt("server=%d\n", (int)HomeServerState(t)));
        // the stored content hash: "<sha1> <size> <mtime>", empty if none
        out.Append(fmt("hash=%s\n", len(t.fs->contentSha1) > 0 ? t.fs->contentSha1 : StrL("")));
    }
    return finish(0);
}

//--- home page chrome VirtCtrls

HomeViewIconCtrl::HomeViewIconCtrl() {
    cursor = CursorId::Hand;
}

void HomeViewIconCtrl::Paint(VirtPaintCtx& ctx) {
    bool selected = (listView == HomePageIsListView());
    DrawHomeViewButton(ctx.gfx, pixmap, ctx.bounds, selected, HasFlag(vwfHovered));
}

HomeOpenDocCtrl::HomeOpenDocCtrl() {
    cursor = CursorId::Hand;
}

void HomeOpenDocCtrl::Paint(VirtPaintCtx& ctx) {
    if (!pixmap) {
        return;
    }
    Rect r = {ctx.bounds.x + rcIconLocal.x, ctx.bounds.y + rcIconLocal.y, pixmap->width, pixmap->height};
    ctx.gfx->DrawPixmap(pixmap, r);
}

HomeLogoRow::HomeLogoRow() {
    flags |= vwfNoHitTest;
    box = new HBox();
    box->alignMain = MainAxisAlign::MainStart;
    box->alignCross = CrossAxisAlign::CrossCenter;
}

HomeLogoRow::~HomeLogoRow() {
    // the buttons and logo are VirtCtrl children; don't let HBox delete them
    if (box) {
        VecClear(box->children);
        delete box;
        box = nullptr;
    }
}

void HomeLogoRow::AddItem(VirtCtrl* c) {
    AddChild(c);
    box->AddChild(c);
}

Size HomeLogoRow::GetIdealSize() {
    box->gap = DpiScale(10);
    return {box->MinIntrinsicWidth(0), box->MinIntrinsicHeight(0)};
}

void HomeLogoRow::SetBounds(Rect r) {
    VirtCtrl::SetBounds(r);
    box->gap = DpiScale(10);
    box->Layout(Tight(r.Size()));
    box->SetBounds(r);
}

HomeSearchBorderCtrl::HomeSearchBorderCtrl() {
    SetFlag(vwfNoHitTest, true);
}

// border and fill around the search edit; the edit HWND sits inside, so only
// the 1px frame and the padding around it are actually visible
void HomeSearchBorderCtrl::Paint(VirtPaintCtx& ctx) {
    ctx.gfx->FillRoundedRect(ctx.bounds, DpiScale(6), ThemeControlBackgroundColor(), ThemeEdgeColor());
}

//--- tip links

HomeTipCtrl::~HomeTipCtrl() {
    str::Free(richFor);
}

// re-parses when the markup changes; the parse is what the band draws
void HomeTipCtrl::SetTipLine(Str line, PlatformFont* font) {
    if (rich && str::Eq(richFor, line)) {
        rich->font = font;
        rich->hwndForCmds = hwndForCmds;
        return;
    }
    if (rich) {
        RemoveChild(rich, true);
        rich = nullptr;
    }
    str::ReplaceWithCopy(&richFor, line);
    if (len(line) == 0) {
        return;
    }
    rich = ParseTip(line);
    rich->font = font;
    rich->hwndForCmds = hwndForCmds;
    AddChild(rich);
}

// no band of its own: the markup (VirtRichText child) sits on the page
void HomeTipCtrl::Paint(VirtPaintCtx&) {}

// rcTip is the whole band (its background), rcText where the markup goes
void HomeTipCtrl::Sync(const Rect& rcTip, const Rect& rcText) {
    if (!rich || rcTip.IsEmpty()) {
        visibility = Visibility::Collapse;
        return;
    }
    visibility = Visibility::Visible;
    SetBounds(rcTip);
    rich->SetBounds(rcText);
}

//--- file entries

static Rect HomeEntryRect(const ThumbnailLayout& t);

// the ✕ sits in the top-right corner of the thumbnail (top-left in RTL)
static Rect HomeCloseBtnRectForThumb(const Rect& thumb) {
    int sz = DpiScale(18);
    int margin = DpiScale(5);
    int bx = IsUIRtl() ? (thumb.x + margin) : (thumb.x + thumb.dx - sz - margin);
    int by = thumb.y + margin;
    return {bx, by, sz, sz};
}

// the ✕ of a thumbnail / list row: forget the file it belongs to
static void HomeForgetEntryClicked(MainWindow* win, VirtMouseEvent* ev) {
    auto* entry = (HomeEntryCtrl*)ev->target->parent;
    TempStr path = str::DupTemp(entry->filePath);
    if (len(path) > 0) {
        ForgetFileFromFrequentlyRead(win, path);
    }
}

static void HomePinEntryClicked(MainWindow* win, VirtMouseEvent* ev) {
    auto* entry = (HomeEntryCtrl*)ev->target->parent;
    TempStr path = str::DupTemp(entry->filePath);
    if (len(path) == 0) {
        return;
    }
    FileState* fs = FileHistoryFindByPath(path);
    if (!fs) {
        return;
    }
    fs->isPinned = !fs->isPinned;
    ScheduleSaveSettings();
    win->DeleteToolTip();
    HomePageRelayout(win);
    win->RedrawAll(true);
}

static void HomeEntryOpenClicked(MainWindow* win, VirtMouseEvent* ev) {
    auto* entry = (HomeEntryCtrl*)ev->target;
    if (len(entry->filePath) == 0) {
        return;
    }
    auto* entries = (HomeEntriesCtrl*)entry->parent;
    if (ev->isCtrl) {
        entries->selection.Toggle(entry->filePath);
        win->DeleteToolTip();
        HwndInvalidate(win->hwndCanvas);
        return;
    }
    entries->selection.Reset();
    HomePageOpenFile(win, entry->filePath);
}

static void HomeViewModeClicked(MainWindow* win, VirtMouseEvent* ev) {
    auto* btn = (HomeViewIconCtrl*)ev->target;
    if (btn->listView == HomePageIsListView()) {
        return;
    }
    SetHomePageListView(btn->listView);
    if (btn->listView) {
        win->DeleteToolTip();
    }
    win->homePageScrollY = 0;
    ScheduleSaveSettings();
    HomePageRelayout(win);
    win->RedrawAll(true);
}

static void HomeOpenDocClicked(MainWindow* win, VirtMouseEvent*) {
    HwndSendCommand(win->hwndFrame, CmdOpenFile);
}

static void HomeTipBandDoubleClicked(MainWindow* win, VirtMouseEvent* ev) {
    ev->didHandle = true;
    PickAnotherRandomTip();
    // painting reuses the layout, which holds the parsed tip
    HomePageRelayout(win);
    HwndInvalidate(win->hwndCanvas);
}

HomeListIconCtrl::HomeListIconCtrl() {
    cursor = CursorId::Hand;
    onGetTooltip = MkMethod1<HomeListIconCtrl, VirtTooltipEvent*, &HomeListIconCtrl::OnGetTooltip>(this);
}

void HomeListIconCtrl::OnGetTooltip(VirtTooltipEvent* ev) {
    auto* entry = (HomeEntryCtrl*)parent;
    FileState* fs = FileHistoryFindByPath(entry->filePath);
    bool pinned = fs && fs->isPinned;
    ev->tip = str::DupTemp(pinned ? Tr("Unpin") : Tr("Pin"));
}

HomeEntryCtrl::~HomeEntryCtrl() {
    str::Free(filePath);
}

HomeEntryCtrl::HomeEntryCtrl() {
    cursor = CursorId::Hand;
}

// paints this entry's list row or thumbnail, from our window's layout entry at
// our index (HomePageSyncChrome created us from it)
void HomeEntryCtrl::Paint(VirtPaintCtx& ctx) {
    auto* entries = (HomeEntriesCtrl*)parent;
    if (!entries || !entries->win || !entries->filterWords || !entries->highlighted) {
        return;
    }
    MainWindow* win = entries->win;
    auto& cache = HomeLayout(win);
    if (idx < 0 || idx >= len(cache.thumbs)) {
        return;
    }
    ThumbnailLayout* t = &cache.thumbs[idx];
    Gfx* gfx = ctx.gfx;
    bool isRtl = IsUIRtl();
    PlatformFont* fontText = HomePageFont(13);
    Color backgroundColor = ThemeMainWindowBackgroundColor();
    // no selection chrome while typing in the search box
    auto& selection = entries->selection;
    bool isSelected = !HomeSearchHasFocus(win) &&
                      (selection.explicitSelection ? selection.Contains(filePath) : idx == win->homePageSelIdx);
    // ctx.clip is the entries band (vwfClipChildren on the parent): an entry
    // scrolled partially out must not paint over the header / tip band
    gfx->PushClip(ctx.clip);
    if (HomePageIsListView()) {
        DrawHomeListRow(gfx, *t, *entries->filterWords, *entries->highlighted, fontText, backgroundColor, isRtl,
                        isSelected);
    } else {
        DrawHomeThumbnail(gfx, *t, *entries->filterWords, *entries->highlighted, fontText, backgroundColor, isRtl);
    }
    gfx->PopClip();
}

HomeEntryCtrl* HomeEntriesCtrl::EntryAt(int idx) {
    return (HomeEntryCtrl*)ChildAt(idx);
}

// the wnd the mouse is on may be one of an entry's buttons
HomeEntryCtrl* HomeEntriesCtrl::EntryForCtrl(VirtCtrl* w) {
    while (w && w != this) {
        if (w->parent == this) {
            return (HomeEntryCtrl*)w;
        }
        w = w->parent;
    }
    return nullptr;
}

void HomeEntriesCtrl::SetEntryCount(int n) {
    while (ChildCount() > n) {
        RemoveChild(children[ChildCount() - 1], true);
    }
    while (ChildCount() < n) {
        auto* e = new HomeEntryCtrl();
        e->idx = ChildCount();
        e->onClick = MkFunc1(HomeEntryOpenClicked, win);

        e->closeBtn = new VirtCloseButton();
        // it sits on the thumbnail, so it needs the circle behind it
        e->closeBtn->withCircle = true;
        e->closeBtn->onClick = MkFunc1(HomeForgetEntryClicked, win);
        e->closeBtn->visibility = Visibility::Collapse;
        e->AddChild(e->closeBtn);

        e->removeBtn = new VirtCloseButton();
        e->removeBtn->SetTooltip(Tr("Remove from Frequently Read"));
        e->removeBtn->onClick = MkFunc1(HomeForgetEntryClicked, win);
        e->removeBtn->visibility = Visibility::Collapse;
        e->AddChild(e->removeBtn);

        e->pinBtn = new HomeListIconCtrl();
        e->pinBtn->onClick = MkFunc1(HomePinEntryClicked, win);
        e->pinBtn->visibility = Visibility::Collapse;
        e->AddChild(e->pinBtn);

        AddChild(e);
    }
    if (activeIdx >= n) {
        activeIdx = -1;
    }
}

// the ✕ shows on the entry the mouse is on, and only in thumbnail view
void HomeEntriesCtrl::UpdateCloseBtnVisibility() {
    bool canShow = CanAccessDisk() && !HomePageIsListView();
    int n = ChildCount();
    for (int i = 0; i < n; i++) {
        HomeEntryCtrl* e = EntryAt(i);
        bool show = canShow && (i == activeIdx) && !e->serverOnly;
        e->closeBtn->visibility = show ? Visibility::Visible : Visibility::Collapse;
    }
}

void HomeEntriesCtrl::SetActiveEntry(int idx) {
    if (idx == activeIdx) {
        return;
    }
    activeIdx = idx;
    UpdateCloseBtnVisibility();
    if (idx >= 0 && idx != win->homePageSelIdx) {
        win->homePageSelIdx = idx;
    }
    HwndInvalidate(win->hwndCanvas);
    if (idx >= 0) {
        // the tip is anchored to the active entry, never to the cursor
        HomePageShowSelectionTooltip(win);
    }
}

// mouse events bubble up to us from the entry (or one of its buttons) that was
// hit, so this is where the active entry is tracked
HomeEntriesCtrl::HomeEntriesCtrl() {
    onMouseMove = MkMethod1<HomeEntriesCtrl, VirtMouseEvent*, &HomeEntriesCtrl::OnMouseMove>(this);
}

void HomeEntriesCtrl::OnMouseMove(VirtMouseEvent* ev) {
    // keyboard nav invalidates the canvas and Windows may re-send WM_MOUSEMOVE
    // with the same coordinates: ignore those so the selection doesn't snap
    // back under a stationary cursor
    if (ev->ptWindow == lastHoverPt) {
        return;
    }
    lastHoverPt = ev->ptWindow;
    HomeEntryCtrl* e = EntryForCtrl(ev->hit);
    SetActiveEntry(e ? e->idx : -1);
    return;
}

// TOOLTIPS_CLASS default for TTDT_INITIAL
static int TooltipInitialDelayMs() {
    int ms = (int)GetDoubleClickTime();
    return ms > 0 ? ms : 500;
}

constexpr UINT_PTR kHomeAboutHoverTimerID = 100;
constexpr UINT_PTR kHomeAboutHoverHideTimerID = 102;
// long enough to cross from the title onto the popup. The cursor is read when
// the timer fires, not when the leave message was queued.
constexpr UINT kAboutHoverHideDelayMs = 200;

static HomeChromeCtrl* HomeChrome(MainWindow* win) {
    if (!win || !win->homeRoot) {
        return nullptr;
    }
    if (!IsVirtCtrlOfKind(win->homeRoot->owned, kindHomeChromeCtrl)) {
        return nullptr;
    }
    return (HomeChromeCtrl*)win->homeRoot->owned;
}

static Rect HomeLogoScreenRect(HomeChromeCtrl* chrome) {
    if (!chrome || !chrome->logo) {
        return {};
    }
    HWND hwnd = chrome->GetHwnd();
    if (!hwnd) {
        return {};
    }
    Rect logo = chrome->logo->BoundsInWindow();
    Point origin = HwndClientToScreen(hwnd, Point());
    return {origin.x + logo.x, origin.y + logo.y, logo.dx, logo.dy};
}

static bool CursorOverHomeLogo(HomeChromeCtrl* chrome) {
    return HomeLogoScreenRect(chrome).Contains(GetCursorPosition());
}

static bool CursorOverAboutHover(HomeChromeCtrl* chrome) {
    return chrome && chrome->aboutHover && chrome->aboutHover->IsVisible() &&
           chrome->aboutHover->ScreenRect().Contains(GetCursorPosition());
}

static void CancelHomeAboutHoverTimer(MainWindow* win) {
    if (win && win->hwndCanvas) {
        KillTimer(win->hwndCanvas, kHomeAboutHoverTimerID);
        KillTimer(win->hwndCanvas, kHomeAboutHoverHideTimerID);
    }
}

static void HideHomeAboutHover(MainWindow* win) {
    CancelHomeAboutHoverTimer(win);
    HomeChromeCtrl* chrome = HomeChrome(win);
    if (chrome && chrome->aboutHover) {
        chrome->aboutHover->Show(false);
    }
}

static bool CursorOverAboutOrLogo(MainWindow* win) {
    HomeChromeCtrl* chrome = HomeChrome(win);
    return CursorOverHomeLogo(chrome) || CursorOverAboutHover(chrome);
}

static void CALLBACK HomeAboutHoverHideTimerProc(HWND hwnd, UINT, UINT_PTR id, DWORD) {
    KillTimer(hwnd, id);
    MainWindow* win = FindMainWindowByHwnd(hwnd);
    if (!win || !IsMainWindowValidAndNotClosing(win)) {
        return;
    }
    if (CursorOverAboutOrLogo(win)) {
        return;
    }
    HideHomeAboutHover(win);
}

static void ScheduleHideHomeAboutHover(MainWindow* win) {
    if (!win || !win->hwndCanvas || CursorOverAboutOrLogo(win)) {
        return;
    }
    HomeChromeCtrl* chrome = HomeChrome(win);
    if (!chrome || !chrome->aboutHover || !chrome->aboutHover->IsVisible()) {
        return;
    }
    SetTimer(win->hwndCanvas, kHomeAboutHoverHideTimerID, kAboutHoverHideDelayMs, HomeAboutHoverHideTimerProc);
}

static void OnHomeAboutHoverLeave(MainWindow* win) {
    ScheduleHideHomeAboutHover(win);
}

static void CALLBACK HomeAboutHoverTimerProc(HWND hwnd, UINT, UINT_PTR id, DWORD) {
    KillTimer(hwnd, id);
    MainWindow* win = FindMainWindowByHwnd(hwnd);
    if (!win || !IsMainWindowValidAndNotClosing(win)) {
        return;
    }
    ShowHomeAboutHover(win);
}

static void OnHomeLogoEnter(MainWindow* win) {
    if (!win || !win->hwndCanvas || !win->IsCurrentTabAbout()) {
        return;
    }
    HomeChromeCtrl* chrome = HomeChrome(win);
    if (chrome && chrome->aboutHover && chrome->aboutHover->IsVisible()) {
        return;
    }
    CancelHomeAboutHoverTimer(win);
    SetTimer(win->hwndCanvas, kHomeAboutHoverTimerID, (UINT)TooltipInitialDelayMs(), HomeAboutHoverTimerProc);
}

static void OnHomeLogoLeave(MainWindow* win) {
    ScheduleHideHomeAboutHover(win);
}

// chrome-less About box under the home-page logo; links stay clickable
static void ShowHomeAboutHover(MainWindow* win) {
    if (!win || !IsMainWindowValidAndNotClosing(win) || !win->IsCurrentTabAbout()) {
        return;
    }
    HomeChromeCtrl* chrome = HomeChrome(win);
    if (!chrome || !chrome->logo || !CursorOverHomeLogo(chrome)) {
        return;
    }

    if (!chrome->aboutHover) {
        VirtHost::CreateArgs args;
        args.parent = win->hwndFrame;
        args.className = WStrL(L"SUMATRA_ABOUT_HOVER");
        args.isPopup = true;
        args.noActivate = true;
        args.visible = false;
        args.bgColor = ThemeMainWindowBackgroundColor();
        args.userData = win;
        chrome->aboutHover = VirtHost::Create(args);
        if (!chrome->aboutHover) {
            return;
        }
        chrome->aboutHover->onMouseLeave = MkFunc0(OnHomeAboutHoverLeave, win);
        ULONG_PTR cls = GetClassLongPtrW(chrome->aboutHover->native, GCL_STYLE);
        SetClassLongPtrW(chrome->aboutHover->native, GCL_STYLE, (LONG_PTR)(cls | CS_DROPSHADOW));
    }

    VirtHost* host = chrome->aboutHover;
    host->bgColor = ThemeMainWindowBackgroundColor();
    DpiScope dpiScope(host->native);

    Rect measureRc{0, 0, 2000, 2000};
    AboutCtrl* about = UpdateAboutLayout(&host->vroot, host->native, measureRc, true);
    Size box = about->aboutRect.Size();
    if (box.IsEmpty()) {
        return;
    }

    Rect logoScreen = HomeLogoScreenRect(chrome);
    Rect pos{logoScreen.x + ((logoScreen.dx - box.dx) / 2), logoScreen.Bottom(), box.dx, box.dy};
    pos = ShiftRectToWorkArea(pos, win->hwndCanvas, true);
    host->SetPos(pos, true);
    UpdateAboutLayout(&host->vroot, host->native, {0, 0, box.dx, box.dy}, true);
    host->Invalidate();
}

HomeChromeCtrl::~HomeChromeCtrl() {
    HWND hwnd = GetHwnd();
    if (hwnd) {
        KillTimer(hwnd, kHomeAboutHoverTimerID);
        KillTimer(hwnd, kHomeAboutHoverHideTimerID);
    }
    delete aboutHover;
    aboutHover = nullptr;
}

// created once per window so that hover / pressed state survives the repaints
// that scrolling and filtering cause
static HomeChromeCtrl* EnsureHomeChrome(MainWindow* win) {
    // the canvas root holds either the home page's chrome or the About page's
    // controls, depending on which one is showing
    if (win->homeRoot && IsVirtCtrlOfKind(win->homeRoot->owned, kindHomeChromeCtrl)) {
        return (HomeChromeCtrl*)win->homeRoot->owned;
    }
    HWND hwnd = win->hwndCanvas;
    if (!win->homeRoot) {
        win->homeRoot = new VirtRoot(hwnd);
    }

    auto* chrome = new HomeChromeCtrl();
    chrome->kind = kindHomeChromeCtrl;
    chrome->flags |= vwfNoHitTest;

    // first, so that the rest of the chrome hit-tests and paints on top of the
    // entries. Below everything else: the tip band sits at the bottom of the page
    chrome->tip = new HomeTipCtrl();
    chrome->tip->hwndForCmds = win->hwndFrame;
    chrome->tip->onDoubleClick = MkFunc1(HomeTipBandDoubleClicked, win);
    chrome->AddChild(chrome->tip);

    chrome->searchBorder = new HomeSearchBorderCtrl();
    chrome->AddChild(chrome->searchBorder);

    chrome->entries = new HomeEntriesCtrl();
    chrome->entries->win = win;
    // hit-testable so that moving into the gaps between thumbnails still
    // reaches OnMouseMove() and clears the active entry
    chrome->entries->flags |= vwfClipChildren;
    chrome->AddChild(chrome->entries);
    chrome->transferList = new HomeTransferListCtrl(win);
    // chrome->transferList->visibility = Visibility::Collapse;
    chrome->AddChild(chrome->transferList);

    chrome->thumbView = new HomeViewIconCtrl();
    chrome->thumbView->listView = false;
    chrome->thumbView->SetTooltip(Tr("Show as thumbnails"));
    chrome->thumbView->onClick = MkFunc1(HomeViewModeClicked, win);
    chrome->AddChild(chrome->thumbView);

    chrome->listView = new HomeViewIconCtrl();
    chrome->listView->listView = true;
    chrome->listView->SetTooltip(Tr("Show as list"));
    chrome->listView->onClick = MkFunc1(HomeViewModeClicked, win);
    chrome->AddChild(chrome->listView);

    chrome->hdr = new VirtText(StrL(""));
    chrome->AddChild(chrome->hdr);

    // the brand at the top left. It is hit-testable so hovering it can open
    // the About dropdown.
    chrome->logoRow = new HomeLogoRow();
    chrome->logo = new SumatraLogo();
    chrome->logo->name = StrL("homeLogo");
    chrome->logo->SetFlag(vwfNoHitTest, false);
    chrome->logo->onMouseEnter = MkFunc0(OnHomeLogoEnter, win);
    chrome->logo->onMouseLeave = MkFunc0(OnHomeLogoLeave, win);
    chrome->logoRow->AddItem(chrome->logo);
    chrome->AddChild(chrome->logoRow);

    chrome->openDoc = new HomeOpenDocCtrl();
    chrome->openDoc->text = new VirtText(StrL(""));
    chrome->openDoc->AddChild(chrome->openDoc->text);
    chrome->openDoc->onClick = MkFunc1(HomeOpenDocClicked, win);
    chrome->AddChild(chrome->openDoc);

    win->homeRoot->SetChild(chrome);
    return chrome;
}

void HomePageDestroyChrome(MainWindow* win) {
    ClearHomeLayoutCache(win);
    delete win->homeLayout;
    win->homeLayout = nullptr;
    CancelHomeAboutHoverTimer(win);
    delete win->homeRoot;
    win->homeRoot = nullptr;
}

// gives the home page's virtual controls first shot at the canvas messages.
// Returns true when the event was consumed and the caller should stop
static bool HomeMarqueeMessage(MainWindow* win, UINT msg, WPARAM wp, LPARAM lp) {
    HomeEntriesCtrl* entries = HomeEntries(win);
    if (!entries) {
        return false;
    }
    // 传输列表显示时，rcThumbsArea 归它所有（✕、行控件都在其中）。
    // 否则下面的 BeginDrag 会在按下时 SetCapture 抢走鼠标，
    // ✕ 的 onClick 永远不会触发。
    HomeChromeCtrl* chrome = HomeChrome(win);
    if (chrome && chrome->transferList && chrome->transferList->visibility == Visibility::Visible) {
        return false;
    }
    auto& selection = entries->selection;
    auto& layout = HomeLayout(win);
    Point pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    if (!selection.dragging) {
        if (msg != WM_LBUTTONDOWN || !layout.rcThumbsArea.Contains(pt)) {
            return false;
        }
        ILayout* hit = ElementFromPoint(win->homeRoot, pt, nullptr);
        if (entries->EntryForCtrl(hit ? hit->AsVirtCtrl() : nullptr)) {
            return false;
        }
        selection.BeginDrag(pt, wp & MK_CONTROL ? HomeDragMode::Add : HomeDragMode::Replace);
        HwndSetFocus(win->hwndFrame);
        SetCapture(win->hwndCanvas);
        win->DeleteToolTip();
        return true;
    }
    if (msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE) {
        selection.EndDrag();
        HwndInvalidate(win->hwndCanvas);
        return false;
    }
    if (msg != WM_MOUSEMOVE && msg != WM_LBUTTONUP) {
        return false;
    }
    selection.UpdateDrag(pt, layout.rcThumbsArea);
    for (const auto& t : layout.thumbs) {
        selection.AddDragHit(t.fs->filePath, HomeEntryRect(t));
    }
    if (msg == WM_LBUTTONUP) {
        selection.EndDrag();
        ReleaseCapture();
    }
    HwndInvalidate(win->hwndCanvas);
    return true;
}

bool HomePageOnCanvasMessage(MainWindow* win, UINT msg, WPARAM wp, LPARAM lp, LRESULT& res) {
    VirtRoot* root = win->homeRoot;
    if (!root || !root->owned) {
        return false;
    }
    if (HomeMarqueeMessage(win, msg, wp, lp)) {
        res = 0;
        return true;
    }
    // Hover feedback (highlight, ✕ button, tooltips) must stay quiet while
    // another window is in front. The mouse still moves over the home page when
    // e.g. the command palette or the theme window is up, and putting a tooltip
    // over them steals activation: the palette closes on kill-focus and the
    // theme window ends up behind the main window. Clicks are exempt: clicking
    // a background window is meant to activate it.
    bool isHoverMsg = (msg == WM_MOUSEMOVE) || (msg == WM_SETCURSOR);
    if (isHoverMsg && GetForegroundWindow() != win->hwndFrame) {
        // thumbnail hover / tooltips stay quiet so they don't steal activation
        // from e.g. the command palette. The About dropdown is WS_EX_NOACTIVATE,
        // so hovering the logo still shows it.
        if (msg == WM_MOUSEMOVE) {
            Point pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ILayout* el = ElementFromPoint(root, pt, nullptr);
            VirtCtrl* w = el ? el->AsVirtCtrl() : nullptr;
            if (w && IsVirtCtrlOfKind(w, kindSumatraLogo)) {
                LRESULT ignored = 0;
                root->OnMessage(msg, wp, lp, ignored);
            } else {
                ScheduleHideHomeAboutHover(win);
            }
        }
        return false;
    }
    if (msg != WM_SETCURSOR) {
        bool didHandle = root->OnMessage(msg, wp, lp, res);
        // moving outside the entries band (or off the canvas) drops the active
        // entry, so the ✕ button goes away
        if (msg == WM_MOUSEMOVE && !root->hovered) {
            HomeEntriesCtrl* entries = HomeEntries(win);
            if (entries) {
                entries->SetActiveEntry(-1);
            }
        }
        // not on the title: the popup closes once the cursor has settled off it
        if (msg == WM_MOUSEMOVE && !IsVirtCtrlOfKind(root->hovered, kindSumatraLogo)) {
            ScheduleHideHomeAboutHover(win);
        }
        return didHandle;
    }
    Point pt = HwndGetCursorPos(win->hwndCanvas);
    Point ptLocal{0, 0};
    ILayout* el = ElementFromPoint(root, pt, &ptLocal);
    VirtCtrl* w = el ? el->AsVirtCtrl() : nullptr;
    // logf("SETCURSOR hit=%p name=%s\n", w, w ? Str(w->kind) : StrL("null"));
    if (!w || !w->OnSetCursor(ptLocal)) {
        return false;
    }
    // no tooltip of its own means "leave the tooltip alone", not "hide it": a
    // thumbnail entry's tip is put up by HomePageShowSelectionTooltip() and would
    // otherwise be torn down by the WM_SETCURSOR that follows the hover
    TempStr tip = w->GetTooltipTemp(ptLocal);
    if (tip && *tip.s) {
        Rect r = w->BoundsInWindow();
        win->ShowToolTip(tip, r);
    } else if (HomePageIsListView()) {
        HomeEntriesCtrl* entries = HomeEntries(win);
        if (entries && entries->EntryForCtrl(w)) {
            win->DeleteToolTip();
        }
    }
    res = TRUE;
    return true;
}

// feeds the geometry LayoutHomePage() computed into the persistent chrome tree
static void HomePageSyncChrome(HomePageLayout& l) {
    MainWindow* win = l.win;
    HomeChromeCtrl* chrome = EnsureHomeChrome(win);
    VirtRoot* root = win->homeRoot;
    // the chrome positions its children itself, so don't let the root re-layout
    root->bounds = l.rc;
    root->needsLayout = false;
    chrome->SetBounds(l.rc);

    chrome->tip->Sync(l.rcTip, l.rcTipText);

    chrome->searchBorder->visibility = l.rcSearchBorder.IsEmpty() ? Visibility::Collapse : Visibility::Visible;
    chrome->searchBorder->SetBounds(l.rcSearchBorder);

    // file entries: clipped to the thumbnails band, like the static links were
    HomeEntriesCtrl* entries = chrome->entries;
    entries->SetBounds(l.rcThumbsArea);
    // logf("HomePage: entries bounds set to (%d,%d,%d,%d)\n",
    // l.rcThumbsArea.x, l.rcThumbsArea.y, l.rcThumbsArea.dx, l.rcThumbsArea.dy);
    if (chrome->transferList) {
        // logf("len(fileStates) = %d\n", win->uploadProgress ? len(win->uploadProgress->fileStates) : 0);
        if (win->uploadProgress) { //&& len(win->uploadProgress->fileStates) > 0) {
            chrome->transferList->SetBounds(l.rcThumbsArea);
            // logf("HomePage: entries visibility=%d transferList visibility=%d gShowFakeTransferUI=%d\n",
            // (int)entries->visibility, (int)chrome->transferList->visibility,  1);
            // logf("HomePage: entries bounds set to (%d,%d,%d,%d)\n",
            // l.rcThumbsArea.x, l.rcThumbsArea.y, l.rcThumbsArea.dx, l.rcThumbsArea.dy);
            chrome->transferList->visibility = Visibility::Visible;
            chrome->entries->visibility = Visibility::Collapse;
        } else {
            chrome->transferList->visibility = Visibility::Collapse;
            chrome->entries->visibility = Visibility::Visible;
            // logf("HomePage: entries visibility=%d transferList visibility=%d gShowFakeTransferUI=%d\n",
            // (int)entries->visibility, (int)chrome->transferList->visibility,  0);
        }
    }
    auto& cache = HomeLayout(win);
    entries->filterWords = &cache.filterWords;
    entries->highlighted = &cache.highlighted;
    int nEntries = len(cache.thumbs);
    entries->SetEntryCount(nEntries);
    bool listView = HomePageIsListView();
    for (int i = 0; i < nEntries; i++) {
        ThumbnailLayout& t = cache.thumbs[i];
        HomeEntryCtrl* e = entries->EntryAt(i);
        e->idx = i;
        Str path = t.fs ? t.fs->filePath : Str{};
        if (!str::Eq(e->filePath, path)) {
            str::ReplaceWithCopy(&e->filePath, path);
        }
        Rect rc = HomeEntryRect(t);
        e->visibility = rc.IsEmpty() ? Visibility::Collapse : Visibility::Visible;
        e->SetBounds(rc);
        // a server-only file has no history entry to remove or pin
        e->serverOnly = IsServerOnlyFile(path);
        if (listView) {
            Visibility vis = e->serverOnly ? Visibility::Collapse : Visibility::Visible;
            e->removeBtn->visibility = vis;
            e->removeBtn->SetBounds(t.rcListRemove);
            e->pinBtn->visibility = vis;
            e->pinBtn->SetBounds(t.rcListPin);
        } else {
            e->removeBtn->visibility = Visibility::Collapse;
            e->pinBtn->visibility = Visibility::Collapse;
            // relative to the on-screen part of the entry, so the ✕ stays
            // visible on a thumbnail scrolled half-way out of the band
            e->closeBtn->SetBounds(HomeCloseBtnRectForThumb(rc.Intersect(l.rcThumbsArea)));
        }
    }
    entries->UpdateCloseBtnVisibility();

    Size iconSize = l.rcIconThumbnailView.Size();
    chrome->thumbView->pixmap = GetCachedPixmapForSvg(Str(gIconHomeThumbnails), iconSize.dx, iconSize.dy);
    chrome->thumbView->SetBounds(l.rcIconThumbnailView);
    chrome->listView->pixmap = GetCachedPixmapForSvg(Str(gIconHomeList), iconSize.dx, iconSize.dy);
    chrome->listView->SetBounds(l.rcIconListView);

    // re-apply: the bounds were set before the parent was positioned
    chrome->hdr->SetBounds(l.freqRead->lastBounds);

    // font also set here so the cached-layout path (ApplyHomeLayoutCache)
    // repaints the brand without a full relayout
    chrome->logo->font = HomeBrandFont();
    chrome->logoRow->SetBounds(l.rcLogo);
    if (chrome->aboutHover && chrome->aboutHover->IsVisible()) {
        Size sz = chrome->aboutHover->ScreenRect().Size();
        Rect logoScreen = HomeLogoScreenRect(chrome);
        Rect want{logoScreen.x + ((logoScreen.dx - sz.dx) / 2), logoScreen.Bottom(), sz.dx, sz.dy};
        want = ShiftRectToWorkArea(want, l.win->hwndCanvas, true);
        if (want != chrome->aboutHover->ScreenRect()) {
            chrome->aboutHover->SetPos(want, true);
        }
    }

    // one click target covering the icon and the link text
    Rect rcOpen = l.rcIconOpen.Union(l.openDoc->lastBounds);
    rcOpen.Inflate(10, 10);
    HomeOpenDocCtrl* od = chrome->openDoc;
    od->pixmap = GetCachedPixmapForSvg(Str(gIconFileOpen), l.rcIconOpen.dx, l.rcIconOpen.dy);
    od->SetBounds(rcOpen);
    od->rcIconLocal = {l.rcIconOpen.x - rcOpen.x, l.rcIconOpen.y - rcOpen.y, l.rcIconOpen.dx, l.rcIconOpen.dy};
    od->text->SetColor(kColText, ThemeWindowTextColor());
    // re-apply now that the parent moved: bounds are relative to it
    od->text->SetBounds(l.openDoc->lastBounds);
}

static void DrawHomePageLayout(HomePageLayout& l) {
    Gfx* gfx = l.gfx;
    auto* win = l.win;

    gfx->FillRect(l.rc, ThemeMainWindowBackgroundColor());

    int nThumbs = len(l.thumbnails);
    // keep the keyboard selection inside the (possibly filtered) list
    if (win->homePageSelIdx >= nThumbs) {
        win->homePageSelIdx = nThumbs - 1;
    }

    // the chrome tree paints everything else: search border, file entries
    // (thumbnails / list rows), tip band, header (palette / logo / help),
    // view buttons, and "Open a document..."
    win->homeRoot->Paint(gfx, l.rc);

    // HomeChromeCtrl* vchrome = EnsureHomeChrome(win);
    // bool entriesVisible = vchrome->entries->visibility == Visibility::Visible;
    bool entriesVisible = !win->uploadProgress;

    // thumbnails selection outline: after the entries so it sits on top of the
    // thumbnail, clipped so it cannot paint over the search field or the tip
    // band (issue #5978). A little slack above/below the thumbs band keeps the
    // first row's top curve from being cut off.
    const auto& selection = HomeEntries(win)->selection;
    // entriesVisible: localsend addition, skip the selection outline while
    // the transfer list is showing.
    if (entriesVisible && !HomePageIsListView() && !HomeSearchHasFocus(win)) {
        Rect clip = HomeOutlinePaintClip(l.rcThumbsArea, l.rcSearchBorder, l.rcTip, l.hasTip);
        if (!clip.IsEmpty()) {
            gfx->PushClip(clip);
            for (int i = 0; i < nThumbs; i++) {
                const ThumbnailLayout& t = l.thumbnails[i];
                if (!IsHomeThumbOnScreen(t.rcPage.Union(t.rcText), l.rcThumbsArea)) {
                    continue;
                }
                bool selected =
                    selection.explicitSelection ? selection.Contains(t.fs->filePath) : i == win->homePageSelIdx;
                if (!selected) {
                    continue;
                }
                Color color = selection.explicitSelection ? kHomeSelectionColor : ThemeWindowTextColor();
                DrawHomeRoundedOutline(gfx, HomeSelectionOutlineRect(t), DpiScale(2), color, DpiScale(2));
            }
            gfx->PopClip();
        }
        // the edit HWND is on top of the canvas; this is the canvas-drawn
        // border/fill around it. Repaint so a 1px antialiased leak cannot
        // show through the field.
        HomeChromeCtrl* chrome = HomeChrome(win);
        if (chrome && chrome->searchBorder) {
            chrome->searchBorder->PaintStandalone(gfx);
        }
    }
    if (!selection.marquee.IsEmpty()) {
        gfx->DrawRect(selection.marquee, kHomeSelectionColor);
    }
}

static bool HomePageShouldShow(MainWindow* win) {
    if (!win || !win->IsCurrentTabAbout()) {
        return false;
    }
    if (!HasPermission(Perm::SavePreferences | Perm::DiskAccess)) {
        return false;
    }
    return gSettings && SettingsRememberOpenedFiles() && gSettings->showStartPage;
}

static void UpdateHomeOverlayScrollbar(MainWindow* win) {
    auto& c = HomeLayout(win);
    HomeChromeCtrl* chrome = EnsureHomeChrome(win);
    bool transferShowing = chrome->transferList && chrome->transferList->visibility == Visibility::Visible;

    int contentDy = transferShowing ? chrome->transferList->contentDy : c.totalContentDy;
    int visibleDy = transferShowing ? chrome->transferList->visibleDy : c.thumbsVisibleDy;
    int posY = transferShowing ? chrome->transferList->scrollY : win->homePageScrollY;

    bool show = c.valid && ScrollbarsUseOverlay() && contentDy > visibleDy;
    if (show) {
        if (!win->overlayScrollV) {
            win->overlayScrollV =
                OverlayScrollbarCreate(win->hwndCanvas, OverlayScrollbar::Type::Vert, ScrollbarsOverlayMode());
        }
        SCROLLINFO si{};
        si.cbSize = sizeof(si);
        si.fMask = SIF_ALL;
        si.nMin = 0;
        si.nMax = contentDy - 1;
        si.nPage = visibleDy;
        si.nPos = posY;
        OverlayScrollbarShow(win->overlayScrollV, true);
        OverlayScrollbarSetInfo(win->overlayScrollV, &si, TRUE);
    }
    OverlayScrollbarShow(win->overlayScrollV, show);
}

// the canvas' own scrollbar in windows mode (issue #6367). Can't flip-flop:
// showing it only narrows the page (more rows), hiding it only widens it
static void UpdateHomeWinScrollbar(MainWindow* win) {
    if (ScrollbarsAreHidden() || ScrollbarsUseOverlay()) {
        return;
    }
    auto& c = HomeLayout(win);
    bool show = c.valid && c.totalContentDy > c.thumbsVisibleDy;
    if (show) {
        SCROLLINFO si{};
        si.cbSize = sizeof(si);
        si.fMask = SIF_ALL;
        si.nMin = 0;
        si.nMax = c.totalContentDy - 1;
        si.nPage = c.thumbsVisibleDy;
        si.nPos = win->homePageScrollY;
        SetScrollInfo(win->hwndCanvas, SB_VERT, &si, TRUE);
    }
    // may resize the canvas, which re-lays out the page
    ShowWinScrollBar(win->hwndCanvas, SB_VERT, show);
}

void HomePageRepaintWinScrollbar(MainWindow* win) {
    if (!win || !win->hwndCanvas || !HwndIsVisible(win->hwndCanvas)) {
        return;
    }
    if (ScrollbarsAreHidden() || ScrollbarsUseOverlay()) {
        return;
    }
    auto& c = HomeLayout(win);
    if (!c.valid || c.totalContentDy <= c.thumbsVisibleDy) {
        return;
    }
    // relayout runs before ShowWindow, and again before the scrollbar theme is
    // applied. Those frame paints are dropped. This runs after a visible client
    // paint, which is when a resize would repaint the bar.
    static bool repainting = false;
    if (repainting) {
        return;
    }
    repainting = true;
    SendMessageW(win->hwndCanvas, WM_NCPAINT, 1, 0);
    repainting = false;
}

void HomePageCreate(MainWindow* win) {
    if (!win || !win->hwndCanvas) {
        return;
    }
    EnsureHomeChrome(win);
    EnsureHomeSearchCreated(win);
}

void HomePageRelayout(MainWindow* win) {
    if (!win || !win->hwndCanvas) {
        return;
    }
    if (!HomePageShouldShow(win)) {
        HomePageHideSearch(win);
        return;
    }
    EnsureHomeChrome(win);
    EnsureHomeSearchCreated(win);

    HomePageLayout l;
    l.rc = HwndClientRect(win->hwndCanvas);
    l.win = win;
    if (l.rc.IsEmpty()) {
        HomePageHideSearch(win);
        return;
    }

    TempStr filterText = HomeSearchQueryTemp(win);
    bool usedCache = false;
    if (HomeLayoutCacheMatches(win, l.rc, filterText)) {
        Vec<FileState*> files;
        StrVec filterWords;
        CollectHomePageFiles(HomeSearchQueryTemp(win), files, filterWords);
        AppendServerOnlyFiles(files, filterWords);
        if (HomeLayoutCacheFilesMatch(win, files)) {
            ApplyHomeLayoutCache(l, win->homePageScrollY);
            usedCache = true;
        }
    }
    if (!usedCache) {
        LayoutHomePage(l);
        SaveHomeLayoutCache(l, filterText, win->homePageScrollY);
    }
    HomePageSyncChrome(l);
    PlaceHomeSearchEdit(win, l.rcSearchBorder);
    if (win->homeSearch) {
        win->homeSearch->SetIsVisible(true);
    }
    UpdateHomeSearchCueBanner(win);
    UpdateHomeOverlayScrollbar(win);
    UpdateHomeWinScrollbar(win);
}

void DrawHomePage(MainWindow* win, Gfx* gfx) {
    if (!HomeLayout(win).valid || !win->homeRoot) {
        HomePageRelayout(win);
    }
    if (!HomeLayout(win).valid || !win->homeRoot) {
        return;
    }

    auto& c = HomeLayout(win);
    HomePageLayout l;
    l.win = win;
    l.gfx = gfx;
    l.rc = c.canvasRc;
    l.rcThumbsArea = c.rcThumbsArea;
    l.rcSearchBorder = c.rcSearchBorder;
    l.rcTip = c.rcTip;
    l.hasTip = c.hasTip;
    l.thumbnails = c.thumbs;
    DrawHomePageLayout(l);
}

// --- keyboard navigation of the file list (issue #1136) ---

// Selection works off the layout cache, filled by HomePageRelayout.
static int HomeSelectableCount(MainWindow* win) {
    auto& c = HomeLayout(win);
    return c.valid ? len(c.thumbs) : 0;
}

// bounding box of an entry, in window coordinates for the current scroll
static Rect HomeEntryRect(const ThumbnailLayout& t) {
    if (HomePageIsListView()) {
        return t.rcListRow;
    }
    return t.rcPage.Union(t.rcText);
}

// how many thumbnails fit in a grid row: the run of entries sharing the y of
// the first one
static int HomeGridColumnCount(MainWindow* win) {
    auto& c = HomeLayout(win);
    int n = len(c.thumbs);
    if (n == 0) {
        return 1;
    }
    int y0 = c.thumbs[0].rcCell.y;
    int nCols = 0;
    while (nCols < n && c.thumbs[nCols].rcCell.y == y0) {
        nCols++;
    }
    return nCols > 0 ? nCols : 1;
}

// Select the first-row entry at the column remembered when leaving for search.
static void HomeSelectFromSearchReturnCol(MainWindow* win) {
    int n = HomeSelectableCount(win);
    if (n <= 0) {
        win->homePageSelIdx = 0;
        return;
    }
    if (HomePageIsListView()) {
        win->homePageSelIdx = 0;
        return;
    }
    int nCols = HomeGridColumnCount(win);
    nCols = std::max(nCols, 1);
    int col = win->homePageSearchReturnCol;
    col = std::max(col, 0);
    if (col >= nCols) {
        col = nCols - 1;
    }
    // first row only has min(nCols, n) entries
    int firstRowN = n < nCols ? n : nCols;
    if (col >= firstRowN) {
        col = firstRowN - 1;
    }
    win->homePageSelIdx = col;
}

// Keep layout-cache thumb rects in sync with homePageScrollY (without a full
// paint) so keyboard tooltips can use up-to-date geometry after scroll.
static void HomeSyncLayoutCacheScroll(MainWindow* win) {
    auto& c = HomeLayout(win);
    if (!c.valid || !win) {
        return;
    }
    int scrollY = win->homePageScrollY;
    int maxScrollY = std::max(0, c.totalContentDy - c.thumbsVisibleDy);
    if (scrollY > maxScrollY) {
        scrollY = maxScrollY;
        win->homePageScrollY = scrollY;
    }
    if (scrollY < 0) {
        scrollY = 0;
        win->homePageScrollY = 0;
    }
    int dy = c.scrollY - scrollY;
    OffsetThumbnailLayouts(c.thumbs, dy);
    c.scrollY = scrollY;
}

// scroll so the selected entry is fully visible
static void HomeScrollSelectionIntoView(MainWindow* win) {
    auto& c = HomeLayout(win);
    int idx = win->homePageSelIdx;
    if (!c.valid || idx < 0 || idx >= len(c.thumbs)) {
        return;
    }
    // rects must match current scroll before we measure visibility
    HomeSyncLayoutCacheScroll(win);
    Rect r = HomeEntryRect(c.thumbs[idx]);
    const Rect& area = c.rcThumbsArea;
    if (r.IsEmpty() || area.IsEmpty()) {
        return;
    }
    // scrollY grows as the content moves up
    int dy = 0;
    if (r.y < area.y) {
        dy = r.y - area.y;
    } else if (r.y + r.dy > area.y + area.dy) {
        dy = (r.y + r.dy) - (area.y + area.dy);
    }
    if (dy == 0) {
        return;
    }
    int newScrollY = win->homePageScrollY + dy;
    newScrollY = std::max(newScrollY, 0);
    win->homePageScrollY = newScrollY; // layout clamps against content height
    HomeSyncLayoutCacheScroll(win);
}

// Selection outline rect — must match DrawHomePageLayout / DrawHomeListRow.
static Rect HomeSelectionOutlineRect(const ThumbnailLayout& t) {
    if (HomePageIsListView()) {
        // list: outline is the row, 1px shorter (separator line), with 0.5rem
        // of breathing room on the left and right
        int pad = DpiScale(8);
        return {t.rcListRow.x - pad, t.rcListRow.y, t.rcListRow.dx + (2 * pad), t.rcListRow.dy - 1};
    }
    // thumbnails: a ring just outside the page
    Rect sel = t.rcPage;
    sel.Inflate(kThumbsSelectionGap, kThumbsSelectionGap);
    return sel;
}

// Show/update the infotip for the keyboard-selected home thumbnail. Placed just
// below the blue selection outline, left-aligned with the outline's left edge;
// shifted left if it would extend past the right edge of the last outline in
// that row.
static void HomePageShowSelectionTooltip(MainWindow* win) {
    if (!win || HomePageIsListView() || HomeSearchHasFocus(win)) {
        if (win) {
            win->DeleteToolTip();
        }
        return;
    }
    // never put a tip up from a window that isn't in front: track-mode tips are
    // topmost popups and showing one steals activation, which pulls the frame
    // over the command palette / Change Theme window
    if (GetForegroundWindow() != win->hwndFrame) {
        return;
    }
    auto& c = HomeLayout(win);
    int idx = win->homePageSelIdx;
    if (!c.valid || idx < 0 || idx >= len(c.thumbs)) {
        win->DeleteToolTip();
        return;
    }
    HomeSyncLayoutCacheScroll(win);
    ThumbnailLayout& t = c.thumbs[idx];
    FileState* fs = t.fs;
    if (!fs || len(fs->filePath) == 0) {
        win->DeleteToolTip();
        return;
    }

    // Same text as hover: path + size (size looked up only when shown)
    TempStr tip = str::DupTemp(fs->filePath);
    i64 size = HomeFileSize(t);
    if (size >= 0) {
        tip = fmt("%s  %s", tip, str::FormatSizeShortTemp(size, nullptr));
    }
    TempStr serverNote = ServerNameNoteTemp(fs->filePath);
    if (len(serverNote) > 0) {
        tip = fmt("%s\n%s", tip, serverNote);
    }

    HWND hwnd = win->hwndCanvas;
    Rect outline = HomeSelectionOutlineRect(t);
    // a little below the outline so the tip clears the blue border
    int tipClientX = outline.x;
    int tipClientY = outline.y + outline.dy + DpiScale(4);

    int rightEdgeClient = outline.x + outline.dx;
    if (!HomePageIsListView()) {
        int n = len(c.thumbs);
        int nCols = HomeGridColumnCount(win);
        nCols = std::max(nCols, 1);
        int col = idx % nCols;
        int rowStart = idx - col;
        int lastInRow = rowStart + nCols - 1;
        if (lastInRow >= n) {
            lastInRow = n - 1;
        }
        Rect lastOutline = HomeSelectionOutlineRect(c.thumbs[lastInRow]);
        rightEdgeClient = lastOutline.x + lastOutline.dx;
    }

    POINT tl{tipClientX, tipClientY};
    POINT tr{rightEdgeClient, tipClientY};
    ClientToScreen(hwnd, &tl);
    ClientToScreen(hwnd, &tr);
    win->ShowToolTipAt(tip, outline, Point(tl.x, tl.y), false, tr.x);
}

// select the first entry, e.g. after the filter changed the list
void HomePageSelectFirst(MainWindow* win) {
    HomeEntriesCtrl* entries = HomeEntries(win);
    if (entries) {
        HomePageClearSelection(win);
        entries->selection.Reset();
    }
    win->homePageSelIdx = 0;
    win->homePageSearchReturnCol = 0;
}

// hide keyboard-selection tip on deactivate; restore it when the frame is active
void HomePageOnWindowActivate(MainWindow* win, bool active) {
    if (!win) {
        return;
    }
    if (active && win->IsCurrentTabAbout()) {
        ServerFilesEnsureListed();
    }
    if (!active || IsIconic(win->hwndFrame)) {
        // Also when the frame is iconic: activate can fire while minimized and
        // ClientToScreen then pins the tip at the top-left of the desktop (#5928).
        win->DeleteToolTip();
        // a click in the no-activate About popup can report WA_INACTIVE while
        // the frame is still the foreground window; don't close it then
        HWND fg = GetForegroundWindow();
        HomeChromeCtrl* chrome = HomeChrome(win);
        bool stillUs = fg == win->hwndFrame || (chrome && chrome->aboutHover && fg == chrome->aboutHover->native);
        if (!stillUs) {
            HideHomeAboutHover(win);
        }
        return;
    }
    // only restore the selection tip (positioned at the active entry, not cursor)
    if (win->IsCurrentTabAbout()) {
        HomePageShowSelectionTooltip(win);
    }
}

// the entries wnd of the chrome tree, if the home page is showing
static HomeEntriesCtrl* HomeEntries(MainWindow* win) {
    HomeChromeCtrl* chrome = HomeChrome(win);
    return chrome ? chrome->entries : nullptr;
}

bool HomePageClearSelection(MainWindow* win) {
    HomeEntriesCtrl* entries = HomeEntries(win);
    if (!entries) {
        return false;
    }
    auto& selection = entries->selection;
    if (!selection.dragging && selection.paths.IsEmpty() && selection.explicitSelection) {
        return false;
    }
    bool wasDragging = selection.dragging;
    selection.Clear();
    if (wasDragging && GetCapture() == win->hwndCanvas) {
        ReleaseCapture();
    }
    win->DeleteToolTip();
    HwndInvalidate(win->hwndCanvas);
    return true;
}

void HomePageMenuPaths(MainWindow* win, Str target, StrVec& paths) {
    HomeEntriesCtrl* entries = HomeEntries(win);
    if (!entries) {
        return;
    }
    auto& selection = entries->selection;
    if (len(target) > 0 && selection.explicitSelection && !selection.Contains(target)) {
        HomePageClearSelection(win);
        selection.Toggle(target);
        HwndInvalidate(win->hwndCanvas);
    }
    if (len(target) == 0 && !selection.explicitSelection) {
        target = HomePageSelectedFilePathTemp(win);
    }
    Vec<FileState*> visible;
    for (const auto& t : HomeLayout(win).thumbs) {
        VecAppend(visible, t.fs);
    }
    selection.MenuPaths(target, visible, paths);
}

// mouse left the canvas (or the page scrolled): drop the active entry so the
// close button goes away
void HomePageClearActiveEntry(MainWindow* win) {
    HomeEntriesCtrl* entries = HomeEntries(win);
    if (!entries) {
        return;
    }
    if (win->homeRoot) {
        win->homeRoot->ClearHover();
    }
    entries->SetActiveEntry(-1);
}

// File of the entry at (x,y), empty if there is no entry there. Replaces the
// old "look the click up in win->staticLinks" - entries are VirtCtrls now
Str HomePageFilePathAtTemp(MainWindow* win, int x, int y) {
    HomeEntriesCtrl* entries = HomeEntries(win);
    if (!entries) {
        return {};
    }
    Point ptLocal{0, 0};
    ILayout* el = ElementFromPoint(win->homeRoot, {x, y}, &ptLocal);
    VirtCtrl* w = el ? el->AsVirtCtrl() : nullptr;
    HomeEntryCtrl* e = entries->EntryForCtrl(w);
    if (!e) {
        return {};
    }
    return str::DupTemp(e->filePath);
}

// Mouse over a file entry: update homePageSelIdx and, in thumbnail view, show
// the tip at that entry (not at the cursor).
bool HomePageOnHover(MainWindow* win, int x, int y) {
    HomeEntriesCtrl* entries = HomeEntries(win);
    if (!entries) {
        return false;
    }
    Point ptLocal{0, 0};
    ILayout* el = ElementFromPoint(win->homeRoot, {x, y}, &ptLocal);
    VirtCtrl* w = el ? el->AsVirtCtrl() : nullptr;
    HomeEntryCtrl* e = entries->EntryForCtrl(w);
    if (!e) {
        return false;
    }
    entries->SetActiveEntry(e->idx);
    return true;
}

// file of the keyboard-selected entry, empty if there's no selection
Str HomePageSelectedFilePathTemp(MainWindow* win) {
    auto& c = HomeLayout(win);
    int idx = win->homePageSelIdx;
    if (!c.valid || idx < 0 || idx >= len(c.thumbs)) {
        return {};
    }
    FileState* fs = c.thumbs[idx].fs;
    if (!fs) {
        return {};
    }
    return str::DupTemp(fs->filePath);
}

// keyboard navigation of the file list (issue #1136). dCol/dRow are in grid
// steps; in list view only dRow matters. Moving up past the first row puts
// focus in the search box
void HomePageMoveSelection(MainWindow* win, int dCol, int dRow) {
    HomeEntriesCtrl* entries = HomeEntries(win);
    if (entries && entries->selection.explicitSelection) {
        HomePageClearSelection(win);
        entries->selection.Reset();
        HwndInvalidate(win->hwndCanvas);
    }
    int n = HomeSelectableCount(win);
    if (n == 0) {
        win->DeleteToolTip();
        return;
    }
    int idx = win->homePageSelIdx;
    if (idx < 0 || idx >= n) {
        // nothing selected yet: any arrow key selects the first entry
        win->homePageSelIdx = 0;
        HomeScrollSelectionIntoView(win);
        HwndInvalidate(win->hwndCanvas);
        HomePageShowSelectionTooltip(win);
        return;
    }

    int nCols = HomePageIsListView() ? 1 : HomeGridColumnCount(win);
    int delta;
    if (HomePageIsListView()) {
        // one entry per row; left/right have nothing to move along
        delta = dRow;
    } else {
        delta = dCol + (dRow * nCols);
    }
    if (delta == 0) {
        return;
    }
    int newIdx = idx + delta;
    if (newIdx < 0) {
        // above the first row: hand focus to the search box, remember column
        if (dRow < 0 && win->homeSearch) {
            win->homePageSearchReturnCol = HomePageIsListView() ? 0 : (idx % nCols);
            win->DeleteToolTip();
            EditSetFocus(win->homeSearch);
            HwndInvalidate(win->hwndCanvas); // drop selection outline while typing
            return;
        }
        newIdx = 0;
    }
    if (newIdx >= n) {
        newIdx = n - 1;
    }
    if (newIdx == idx) {
        return;
    }
    win->homePageSelIdx = newIdx;
    HomeScrollSelectionIntoView(win);
    HomePageRelayout(win);
    HwndInvalidate(win->hwndCanvas);
    HomePageShowSelectionTooltip(win);
}

void HomePageOnVScroll(MainWindow* win, WPARAM wp) {
    USHORT msg = LOWORD(wp);
    int lineDy = HomePageIsListView() ? kHomeListRowDy : ThumbnailFrameSize().dy + kThumbsSpaceBetweenY;
    int pageDy = lineDy * 3;

    int newScrollY = win->homePageScrollY;
    switch (msg) {
        case SB_LINEUP:
            newScrollY -= lineDy;
            break;
        case SB_LINEDOWN:
            newScrollY += lineDy;
            break;
        case SB_PAGEUP:
            newScrollY -= pageDy;
            break;
        case SB_PAGEDOWN:
            newScrollY += pageDy;
            break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION: {
            int pos = (int)(short)HIWORD(wp);
            // overlay scrollbar sends full position in HIWORD for THUMBTRACK
            if (win->overlayScrollV && ScrollbarsUseOverlay()) {
                pos = win->overlayScrollV->nTrackPos;
            } else {
                // HIWORD is only 16 bits
                SCROLLINFO si{};
                si.cbSize = sizeof(si);
                si.fMask = SIF_TRACKPOS;
                if (GetScrollInfo(win->hwndCanvas, SB_VERT, &si)) {
                    pos = si.nTrackPos;
                }
            }
            newScrollY = pos;
            break;
        }
        case SB_TOP:
            newScrollY = 0;
            break;
        case SB_BOTTOM:
            newScrollY = INT_MAX; // will be clamped by layout
            break;
    }
    newScrollY = std::max(newScrollY, 0);
    if (newScrollY != win->homePageScrollY) {
        win->homePageScrollY = newScrollY;
        HomePageRelayout(win);
        HwndInvalidate(win->hwndCanvas);
    }
}

void HomePageOnMouseWheel(MainWindow* win, int delta) {
    int thumbsRowDy = HomePageIsListView() ? kHomeListRowDy : ThumbnailFrameSize().dy + kThumbsSpaceBetweenY;

    int scrollBy = thumbsRowDy / 3;
    if (delta > 0) {
        scrollBy = -scrollBy;
    }
    int newScrollY = win->homePageScrollY + scrollBy;
    newScrollY = std::max(newScrollY, 0);
    if (newScrollY != win->homePageScrollY) {
        win->homePageScrollY = newScrollY;
        HomePageRelayout(win);
        HwndInvalidate(win->hwndCanvas);
    }
}

// Dimensions can arrive after layout; rebuild affected windows on the next paint.
void HomePageThumbnailChanged(FileState* fs) {
    for (MainWindow* win : gWindows) {
        if (!win->homeLayout) {
            continue;
        }
        auto& c = *win->homeLayout;
        if (!c.valid) {
            continue;
        }
        for (ThumbnailLayout& t : c.thumbs) {
            if (t.fs != fs) {
                continue;
            }
            c.valid = false;
            if (win->IsCurrentTabAbout()) {
                HwndInvalidate(win->hwndCanvas);
            }
            break;
        }
    }
}

// opens a home page entry; ctrl forces always opening. A server-only file
// is downloaded first.
void HomePageOpenFile(MainWindow* win, Str path) {
    if (IsServerOnlyFile(path)) {
        OpenServerFile(win, path);
        return;
    }
    LoadArgs args(path, win);
    args.activateExisting = !IsCtrlPressed();
    args.activateExistingInWindow = true;
    StartLoadDocument(&args);
}

// --- ServerFiles hooks ------------------------------------------------------

void ServerFilesChanged() {
    HomePageInvalidateLayoutCache();
    MaybeRedrawHomePage();
}

void OpenDownloadedServerFile(MainWindow* win, Str path) {
    LoadArgs args(path, win);
    args.activateExistingInWindow = true;
    StartLoadDocument(&args);
}

void AskServerYesNo(MainWindow* win, Str question, Str caption, Func1<bool> onAnswer) {
    int res = MsgBox(win->hwndFrame, question, caption, MB_YESNO | MB_ICONQUESTION);
    onAnswer.Call(res == IDYES);
}

// Locate File (CmdLocateFile): asks where a moved file is now; its history
// entry (page, zoom, favorites, ...) follows it there and it opens
void HomePageLocateFile(MainWindow* win, Str path) {
    if (len(path) == 0) {
        return;
    }
    TempStr oldPath = str::DupTemp(path);
    StrVec picked;
    if (!TakeTestOpenFileNames(picked)) {
        WCHAR fileName[MAX_PATH + 1]{};
        TempWStr filter = ToWStrTemp(LocateFileFilterTemp(oldPath));
        for (int i = 0; i < len(filter); i++) {
            if (filter.s[i] == 1) {
                filter.s[i] = 0;
            }
        }
        TempWStr dir = ToWStrTemp(path::GetDirTemp(oldPath));
        OPENFILENAME ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = win->hwndFrame;
        ofn.lpstrFile = fileName;
        ofn.nMaxFile = dimof(fileName);
        ofn.lpstrFilter = filter.s;
        ofn.lpstrInitialDir = dir::Exists(path::GetDirTemp(oldPath)) ? dir.s : nullptr;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
        if (!GetOpenFileNameW(&ofn)) {
            return;
        }
        picked.Append(ToUtf8Temp(fileName));
    }
    TempStr newPath = str::DupTemp(picked[0]);
    LocateFileInHistory(oldPath, newPath);
    HomePageOpenFile(win, newPath);
}
