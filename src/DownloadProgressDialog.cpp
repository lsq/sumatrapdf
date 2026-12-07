/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

// Ctrl+U opens a modeless download progress window. Data arrives via
// OnProgressData(struct {bytes,total,speed}); the simulation below pumps an
// array of 10 samples over ~10s from a background thread.
#pragma comment(lib, "dwmapi.lib")

#include <windows.h>
#include "base/Base.h"
#include <dwmapi.h>
#include "base/Win.h"
#include "base/UITask.h"
#include "shared/SvgIcons.h"
#include "base/Pixmap.h"
#include "base/File.h"
#include "gui/Dpi.h"

#include "gui/UIModels.h"
#include "gui/Layout.h"
#include "gui/win/WinGui.h"
#include "gui/PlatformFont.h"
#include "gui/Gfx.h"
#include "gui/VirtCtrl.h"
#include "shared/Version.h"

#include "Settings.h"
#include "AppSettings.h"
#include "MainWindow.h"
#include "Theme.h"
#include "SumatraConfig.h"
#include "SumatraPDF.h"
#include "Translations.h"
#include "DarkMode.h"
#include "SumatraDialogs.h"
#include "shared/PdfToolsCommon.h"
#include "AppHelpersCommon.h"
#include "DashBeamSend.h"
#include "base/TempRenameGuard.h"

#include <atomic>
#include <cmath>

constexpr int kDlDlgDx = 400;
// 传输指示圆的逻辑直径，对齐桌面版 PulseAnimation 的 size={140}。
constexpr int kDlCirclePx = 140;
// 动画定时器：约 30fps，对齐 pulse.json 的 fr=30。
static const UINT_PTR kAnimTimerId = 1002;
constexpr UINT kAnimTickMs = 33;
// 二维码显示边长（逻辑像素）。按显示尺寸反推模块像素，使二维码大小不随
// ticket 长度变化。220 留出四周静区后在 400 宽的对话框里不显挤。
constexpr int kDlQrDisplayPx = 220;
static const UINT_PTR kCopyDoneTimerId = 1001;
static const UINT kCopyDoneMs = 3000;
// Color colWinBg = MkRgb(0xED, 0xED, 0xED);
static const Color colWinBg = MkRgb(0xE0, 0xE0, 0xE0);

// ---------------------------------------------------------------------------
// data

// what a real download source reports: cumulative bytes, total, current speed
struct DownloadProgressData {
    i64 bytes = 0; // downloaded so far
    i64 total = 0; // total size
    i64 speed = 0; // bytes/sec; percent = bytes/total, eta = (total-bytes)/speed
};

// the simulated "real" source: 10 samples over ~10s, 100 MB total, varying speed
// static const DownloadProgressData gDlSamples[] = {
//     {8ll * 1024 * 1024, 100ll * 1024 * 1024, 8ll * 1024 * 1024},
//     {19ll * 1024 * 1024, 100ll * 1024 * 1024, 11ll * 1024 * 1024},
//     {28ll * 1024 * 1024, 100ll * 1024 * 1024, 9ll * 1024 * 1024},
//     {40ll * 1024 * 1024, 100ll * 1024 * 1024, 12ll * 1024 * 1024},
//     {50ll * 1024 * 1024, 100ll * 1024 * 1024, 10ll * 1024 * 1024},
//     {59ll * 1024 * 1024, 100ll * 1024 * 1024, 9ll * 1024 * 1024},
//     {70ll * 1024 * 1024, 100ll * 1024 * 1024, 11ll * 1024 * 1024},
//     {82ll * 1024 * 1024, 100ll * 1024 * 1024, 12ll * 1024 * 1024},
//     {91ll * 1024 * 1024, 100ll * 1024 * 1024, 9ll * 1024 * 1024},
//     {100ll * 1024 * 1024, 100ll * 1024 * 1024, 9ll * 1024 * 1024},
// };

// ---------------------------------------------------------------------------
// 传输指示：向外扩散的同心波纹，对齐桌面版 assets/pulse.json 的 Lottie 动画。
//
// 基准规格（pulse.json，30fps，1000x1000 画布）：
//   8 个实心椭圆，每隔 1 秒错开起步；
//   每个椭圆在 3 秒内 scale 1% -> 100%，同时 opacity 100 -> 0；
//   缓动 ease-in-out。
// 空闲与传输用同一套波纹，只换颜色（绿 / 灰）。

// 波纹参数：取自 pulse.json 的关键帧（8 层 / 错开 30 帧 @30fps / 单层 90 帧）。
constexpr int kRingCount = 8;
constexpr double kRingPeriodSec = 3.0;  // 单个圆从 1% 扩到 100% 的时长
constexpr double kRingStaggerSec = 1.0; // 相邻圆的起步间隔

enum class DlCircleState {
    Idle,
    Transferring,
    Done
};

// 动画时间源。用于波纹相位，单位秒。
// 用时间而非帧计数：定时器间隔会抖动，累加帧数会让动画忽快忽慢。
struct CircleCtrl : VirtCtrl {
    Color accent = kColorUnset;     // 传输中：绿
    Color accentIdle = kColorUnset; // 空闲：灰
    Color bg = kColorUnset;
    DlCircleState state = DlCircleState::Idle;
    double t = 0.0; // 动画时间（秒），由 OnAnimTick 累加

    Size GetIdealSize() override {
        int d = DpiScale(kDlCirclePx);
        return {d, d};
    }

    // void Paint(VirtPaintCtx& ctx) override {
    //     Rect r = ctx.bounds;
    //     int d = std::min(r.dx, r.dy);
    //     r = {r.x + (r.dx - d) / 2, r.y + (r.dy - d) / 2, d, d};
    //
    //     int dMid = d * 2 / 3;
    //     int dIn = d / 3;
    //
    //     // a base fill so the alpha blends against the window background
    //     ctx.gfx->FillEllipse(r, bg);
    //     // outer -> inner: 90 -> 170 -> 255 alpha (inside darkest)
    //     ctx.gfx->FillEllipse(r, accent, 90);
    //     Rect mid{r.x + (d - dMid) / 2, r.y + (d - dMid) / 2, dMid, dMid};
    //     ctx.gfx->FillEllipse(mid, accent, 170);
    //     Rect in{r.x + (d - dIn) / 2, r.y + (d - dIn) / 2, dIn, dIn};
    //     ctx.gfx->FillEllipse(in, accent, 255);
    // }
    // 8 个圆从圆心向外扩散：每个在 kRingPeriodSec 内 scale 1% -> 100%，
    // 同时 opacity 100 -> 0，相邻圆错开 kRingStaggerSec。
    void Paint(VirtPaintCtx& ctx) override {
        Rect r = ctx.bounds;
        int d = std::min(r.dx, r.dy);
        if (d <= 0) {
            return;
        }
        r = {r.x + (r.dx - d) / 2, r.y + (r.dy - d) / 2, d, d};

        ctx.gfx->FillEllipse(r, bg); // 底色，保证 alpha 混合基准一致

        if (state == DlCircleState::Done) {
            // 完成：收敛成一个实心圆
            int dd = d / 2;
            ctx.gfx->FillEllipse({r.x + (d - dd) / 2, r.y + (d - dd) / 2, dd, dd}, accent);
            return;
        }

        // 空闲与传输共用同一套波纹，只换颜色（与桌面版一致）。
        Color col = (state == DlCircleState::Transferring) ? accent : accentIdle;

        for (int i = 0; i < kRingCount; i++) {
            double local = t - (double)i * kRingStaggerSec;
            // fmod 对负数会得到负余数，这里规整到 [0, period)。
            local = local - floor(local / kRingPeriodSec) * kRingPeriodSec;
            double p = local / kRingPeriodSec; // 0..1
            // smoothstep 近似 Lottie 的 ease-in-out (i.x=0.833 / o.x=0.167)
            double ease = p * p * (3.0 - 2.0 * p);

            double scale = 0.01 + 0.99 * ease;
            double alphaF = 255.0 * (1.0 - ease);
            int dd = (int)(d * scale);
            if (dd < 1 || alphaF < 1.0) {
                continue;
            }
            // clamp 到 u8，避免 (u8) 截断时回绕。
            u8 alpha = (u8)(alphaF > 255.0 ? 255.0 : alphaF);
            ctx.gfx->FillEllipse({r.x + (d - dd) / 2, r.y + (d - dd) / 2, dd, dd}, col, alpha);
        }
    }
};

// ---------------------------------------------------------------------------
// window

// 传输状态指示：实心绿色小圆
struct StatusDotCtrl : VirtCtrl {
    Color col = kColorUnset;
    Size GetIdealSize() override {
        int d = DpiScale(10);
        return {d, d};
    }
    void Paint(VirtPaintCtx& ctx) override {
        Rect r = ctx.bounds;
        int d = std::min(r.dx, r.dy);
        ctx.gfx->FillEllipse({r.x + (r.dx - d) / 2, r.y + (r.dy - d) / 2, d, d}, col);
    }
};

// 简单的 stop 图标：圆角方块
// static const char* gDlStopSvg = R"(
//     <svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 16 16">
//     <rect x="3" y="3" width="10" height="10" rx="2" fill="red"/></svg>
//     )";

// 停止按钮：外圈细线圆 + 内部红色圆角方块。
//
// 比例参考桌面版：那里按钮是 size-10（40px）的 rounded-full + 1px border，
// 里面是 w-4 h-4 的 lucide Square（24 画布上 18x18），实际渲染 12px，
// 约占外圆直径的 30%。这里把两者合进一张 SVG（24 画布）：
//   外圆 r=11.5 / stroke-width 0.75 —— 比原来更细、更大；
//   方块 11x11、rx=2.5，约占外圆直径 48%。
//
// 方块尺寸受"角点不能压到圆环"约束：描边居中在 r 上，所以圆内缘半径是
// r - strokeWidth/2 = 11.125。圆角矩形上离中心最远的点是圆角弧中点，
// 距离 = hypot(h-rx, h-rx) + rx。16px 时该点为 10.49，间隙只剩 0.64，
// 四角贴着圆环；11px 时为 7.36，间隙 3.76，四周留出明显空隙。
//
// 外圈是灰色半透明，不是黑色：主题文字色在深色主题下接近纯黑，
// 描在按钮上比边框应有的分量重得多。#808080 + stroke-opacity 0.55
// 在深浅两种主题下都是一层不抢眼的中性边框。
// mupdf 支持 stroke-opacity（ext/mupdf/source/svg/svg-run.c:1260）。
// 方块仍用红色（destructive），不透明。
static const char* gDlStopSvg = R"(
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24">
  <circle cx="12" cy="12" r="11.5" fill="none" stroke="#808080" stroke-opacity="0.55" stroke-width="0.75"/>
  <rect x="6.5" y="6.5" width="11" height="11" rx="2.5" fill="#e03131"/>
</svg>
)";

static const char* gDlgCopy = R"(
<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#000040" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" class="icon icon-tabler icons-tabler-outline icon-tabler-copy">
	<path stroke="none" d="M0 0h24v24H0z" fill="none" />
	<path d="M7 9.667a2.667 2.667 0 0 1 2.667 -2.667h8.666a2.667 2.667 0 0 1 2.667 2.667v8.666a2.667 2.667 0 0 1 -2.667 2.667h-8.666a2.667 2.667 0 0 1 -2.667 -2.667l0 -8.666" />
	<path d="M4.012 16.737a2.005 2.005 0 0 1 -1.012 -1.737v-10c0 -1.1 .9 -2 2 -2h10c.75 0 1.158 .385 1.5 1" />
</svg>
)";

static const char* gCopyCheck = R"(
<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#00ff00" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" class="icon icon-tabler icons-tabler-outline icon-tabler-checks">
	<path stroke="none" d="M0 0h24v24H0z" fill="none" />
	<path d="M7 12l5 5l10 -10" />
	<path d="M2 12l5 5m5 -5l5 -5" />
</svg>
)";

// 二维码图标（tabler qrcode）；stroke 用 currentColor 跟随主题文字色。
static const char* gDlgQr = R"(
<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="#000040" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" class="icon icon-tabler icons-tabler-outline icon-tabler-qrcode">
	<path stroke="none" d="M0 0h24v24H0z" fill="none" />
	<path d="M4 4m0 1a1 1 0 0 1 1 -1h4a1 1 0 0 1 1 1v4a1 1 0 0 1 -1 1h-4a1 1 0 0 1 -1 -1z" />
	<path d="M7 17l0 .01" />
	<path d="M14 4m0 1a1 1 0 0 1 1 -1h4a1 1 0 0 1 1 1v4a1 1 0 0 1 -1 1h-4a1 1 0 0 1 -1 -1z" />
	<path d="M7 7l0 .01" />
	<path d="M4 14m0 1a1 1 0 0 1 1 -1h4a1 1 0 0 1 1 1v4a1 1 0 0 1 -1 1h-4a1 1 0 0 1 -1 -1z" />
	<path d="M17 7l0 .01" />
	<path d="M14 14l3 0" />
	<path d="M20 14l0 .01" />
	<path d="M14 14l0 3" />
	<path d="M14 20l3 0" />
	<path d="M17 17l3 0" />
	<path d="M20 17l0 3" />
</svg>
)";
// static const char* gDlStopSvg = R"(
// <svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" fill="none" stroke="none"
// stroke-width="2" stroke-linecap="round" stroke-linejoin="round" class="icon icon-tabler icons-tabler-outline
// icon-tabler-circle-stop"> 	<path stroke="none" d="M0 0h24v24H0z" fill="none" /> 	<path d="M3 12a9 9 0 1 0 18 0a9
// 9 0 1 0 -18 0" stroke="currentColor"/> 	<path d="M9 10a1 1 0 0 1 1 -1h4a1 1 0 0 1 1 1v4a1 1 0 0 1 -1 1h-4a1 1 0
// 0 1 -1 -1v-4" fill="red"/>
// </svg>)";

struct PanelBgCtrl : VirtCtrl {
    Color fill = kColorUnset;
    int radius = 8;
    Size GetIdealSize() override { return {0, 0}; } // 不参与撑大小，由内容决定
    void Paint(VirtPaintCtx& ctx) override { ctx.gfx->FillRoundedRect(ctx.bounds, DpiScale(radius), fill); }
};

// SVG 图标按钮：点中即触发 onClick（VirtCtrl::OnMouseUp 已支持 onClick）
struct IconButtonCtrl : VirtCtrl {
    Pixmap* pix = nullptr; // 不持有，GetCachedPixmapForSvg 缓存所有
    bool enabled = true;
    int baseSize = 24;
    Size GetIdealSize() override {
        int d = DpiScale(baseSize);
        return {d, d};
    }
    void Paint(VirtPaintCtx& ctx) override {
        if (!pix) {
            return;
        }
        // 注意：请对照 src/gui/Gfx.h 确认画 Pixmap 的方法名，
        // 可能是 DrawPixmap / DrawImage / BlitPixmap 之类
        ctx.gfx->DrawPixmap(pix, ctx.bounds);
    }
    bool HitTest(Point) override { return enabled; }
};

// 二维码：持有自己的 Pixmap（与 IconButtonCtrl 不同，QR 是一次性生成的）。
// 像素是 dll 渲染的 BGRA8、不透明，所以直接 SRCCOPY blit 即可。
struct QrCodeCtrl : VirtCtrl {
    Pixmap* pix = nullptr; // 持有，SetQr / 析构时释放
    int side = 0;          // 设备像素边长（= pix->width），不再做 DPI 换算

    ~QrCodeCtrl() override {
        SetQr(nullptr);
    }

    void SetQr(Pixmap* p) {
        FreePixmap(pix);
        pix = p;
        side = p ? p->width : 0;
    }

    // 布局尺寸直接取 Pixmap 的设备像素边长：DrawPixmap 会拉伸到 ctx.bounds，
    // 尺寸一致才能 1:1 画出不留白。
    Size GetIdealSize() override { return {side, side}; }

    void Paint(VirtPaintCtx& ctx) override {
        if (!pix) {
            return;
        }
        // VBox 给了整行宽度，二维码在其中水平居中、垂直贴顶，
        // 画在自己的正方形里，bounds 之外不涂任何东西（也就没有多余留白）。
        Rect b = ctx.bounds;
        int x = b.x + (b.dx - side) / 2;
        if (x < b.x) {
            x = b.x;
        }
        int w = side < b.dx ? side : b.dx;
        ctx.gfx->DrawPixmap(pix, Rect{x, b.y, w, side});
    }
    bool HitTest(Point) override { return false; } // 纯展示，不拦鼠标
};

struct ProgressBarCtrl : VirtCtrl {
    float frac = 0.f;          // 0..1
    Color c1 = kColorUnset;    // 渐变起点
    Color c2 = kColorUnset;    // 渐变终点
    Color track = kColorUnset; // 未完成轨道色
    Color border = kColorUnset;

    Size GetIdealSize() override { return {DpiScale(kDlDlgDx - 2 * kToolDlgPadDx), DpiScale(12)}; }

    // 注意：通道拆分按项目实际的 Color 帮助函数改写
    static Color Blend(Color a, Color b, float t) {
        auto lerp = [t](int x, int y) { return x + (int)((y - x) * t); };
        auto chan = [](Color c, int shift) { return (int)((u32)c >> shift & 0xff); };
        u8 r = (u8)lerp(chan(a, 0), chan(b, 0));
        u8 g = (u8)lerp(chan(a, 8), chan(b, 8));
        u8 bl = (u8)lerp(chan(a, 16), chan(b, 16));
        u8 al = (u8)lerp(chan(a, 24), chan(b, 24));
        return (Color)((u32)al << 24 | (u32)bl << 16 | (u32)g << 8 | r);
    }

    // void Paint(VirtPaintCtx& ctx) override {
    //     Rect r = ctx.bounds;
    //     int radius = r.dy / 2;
    //
    //     // 轨道：圆角矩形（未填充部分不画填充，只画轨道底色+边）
    //     ctx.gfx->FillRoundedRect(r, radius, track, border);
    //
    //     int w = (int)((float)r.dx * frac);
    //     if (w <= 0) {
    //         return;
    //     }
    //     if (w >= r.dx) {
    //         // 满格：整条圆角 + 整体渐变
    //         w = r.dx;
    //     }
    //     // 左端圆帽：一个直径=高度的圆，颜色取渐变最左端
    //     ctx.gfx->FillEllipse({r.x, r.y, r.dy, r.dy}, c1);
    //     // 填充主体：逐列切片，颜色按"整轨位置"取样 → 渐变是从整体截取的
    //     int x0 = r.x + radius;
    //     int x1 = r.x + w;
    //     for (int x = x0; x < x1; x++) {
    //         float t = (float)(x - r.x) / (float)r.dx; // 关键：除以整轨宽，不是 w
    //         ctx.gfx->FillRect({x, r.y, 1, r.dy}, Blend(c1, c2, t));
    //     }
    //     // 右端直角已由 FillRect 保证；若 w < radius 极小值时圆帽即可
    // }
    void Paint(VirtPaintCtx& ctx) override {
        Rect r = ctx.bounds;
        int h = DpiScale(12);
        r = {r.x, r.y + (r.dy - h) / 2, r.dx, h}; // 锁定高度并垂直居中
        int radius = r.dy / 2;

        // 轨道：圆角矩形
        ctx.gfx->FillRoundedRect(r, radius, track, border);

        int w = (int)((float)r.dx * frac + 0.5f);
        if (w <= 0) {
            return;
        }
        bool full = (w >= r.dx);
        if (full) {
            w = r.dx;
        }

        // 裁剪到填充区域，切片/圆帽画出去的部分自动丢掉
        ctx.gfx->PushClip({r.x, r.y, w, r.dy});

        // 左端圆帽（颜色取渐变起点）
        ctx.gfx->FillEllipse({r.x, r.y, r.dy, r.dy}, c1);

        // 右端：满格时补圆帽（终点色），未满时靠 clip 在 w 处切成直角
        if (full) {
            ctx.gfx->FillEllipse({r.x + r.dx - r.dy, r.y, r.dy, r.dy}, Blend(c1, c2, 1.f));
        }

        // 主体：逐列切片；t 除以整轨宽 → 渐变从整体截取
        int x0 = r.x + radius;
        int x1 = r.x + w - (full ? radius : 0);
        for (int x = x0; x < x1; x++) {
            float t = (float)(x - r.x) / (float)r.dx;
            ctx.gfx->FillRect({x, r.y, 1, r.dy}, Blend(c1, c2, t));
        }

        ctx.gfx->PopClip();

        // 描边压一遍，盖住可能溢出的像素
        ctx.gfx->FillRoundedRect(r, radius, kColorTransparent, border);
    }
};

// 把颜色向白色混合 t 份（0 = 原色，1 = 纯白）
static Color BlendLighter(Color c, float t) {
    auto up = [t](int v) { return (u8)(v + (int)((255 - v) * t)); };
    return MkRgb(up(GetRed(c)), up(GetGreen(c)), up(GetBlue(c)));
}

// 外层圆角矩形背景（文本框的容器）
struct RoundedBoxCtrl : VirtCtrl {
    Color fill = kColorUnset;
    Color border = kColorUnset;
    int radius = 0; // 未缩放
    int minDy = 0;  // 未缩放，保证最小高度

    Size GetIdealSize() override { return {DpiScale(kDlDlgDx - 2 * kToolDlgPadDx), DpiScale(minDy)}; }

    void Paint(VirtPaintCtx& ctx) override { ctx.gfx->FillRoundedRect(ctx.bounds, DpiScale(radius), fill, border); }
};

static const char* kDlLinkText = "blobadv4vhjx6nlnwktynp7lmog4u5v3u4py3onpxdomfz6uhli4pojuwajdnb";

struct DownloadProgressWnd : WindowBase {
    ~DownloadProgressWnd() override {
        // ticket 是 str::Dup 出来的裸指针视图，必须显式释放。
        str::Free(ticket);
    }

    MainWindow* win = nullptr;
    IconButtonCtrl* btnStopIcon = nullptr;
    IconButtonCtrl* copyIcon = nullptr;
    ProgressBarCtrl* bar = nullptr;
    CircleCtrl* circle = nullptr;
    Edit* linkEdit = nullptr;
    RoundedBoxCtrl* box = nullptr;
    QrCodeCtrl* qrCtrl = nullptr;
    IconButtonCtrl* qrBtn = nullptr;
    Str ticket = {}; // share-ready 给的原始 ticket，生成二维码用
    VirtCloseButton* capCloseBtn = nullptr;
    HBox* captionRow = nullptr;
    VirtText* capTitle = nullptr;
    VirtText* titleLabel = nullptr;
    VirtText* subtitleLabel = nullptr;
    VirtText* percLabel = nullptr;
    VirtText* speedLabel = nullptr;
    VirtText* sizeLabel = nullptr;
    VirtText* etaLabel = nullptr;

    DownloadProgressData data{}; // last value delivered by the source
    double animLastTime = 0.0;  // 上次 OnAnimTick 的时间戳（秒）
    int fileBoxLastDy = 0; // 上次算出的高度，避免反复重排
    int connectedPeers = 0;
    int activeConns = 0;
    std::atomic<bool> stopped{false};

    bool Create(MainWindow* win);
    void OnStopClicked(VirtMouseEvent* ev = nullptr);
    void OnCopyTicket(VirtMouseEvent*);
    void OnCopyClicked(VirtMouseEvent*);
    void OnQrClicked(VirtMouseEvent*);
    void ShowQr();
    void HideQr();
    void ResizeToContent();
    // entry point for real download data: the source calls this per chunk.
    // Must run on the ui thread (callers from other threads post via uitask)
    void OnProgressData(const DownloadProgressData& d);
    void RefreshLabels();
    void OnAnimTick();
    void OnGetMinMaxInfo(WindowBase::GetMinMaxInfoEvent* ev);
    void UpdateFileBoxHeight();
    void OnSize(WindowBase::SizeEvent* ev);
    void RefreshSubtitle();
    void Relayout();
    void OnTimer(WindowBase::TimerEvent* ev);

    void OnNcHitTest(WindowBase::NcHitTestEvent* ev);
    void OnWndProc(WindowBase::WndProcEvent* ev);
};

static DownloadProgressWnd* gDownloadWnd = nullptr;
static std::atomic<bool> gDlPolling{false}; // 轮询线程存活标志
                                               //
// template <typename T>
// static void PostToDlWnd(DownloadProgressWnd* wnd, T payload, void(*fn)(DownloadProgressWnd*, const T&)) {
//     struct Msg {
//         DownloadProgressWnd* wnd;
//         T payload;
//         void (*fn)(DownloadProgressWnd*, const T&);
//     };
//     auto *m = new Msg{wnd, std::move(payload), fn};
//     auto f = MkFunc0<Msg>(
//         [](Msg* m) {
//             if (gDownloadWnd && gDownloadWnd == m->wnd) {
//                 m->fn(m->wnd, m->payload);
//             }
//             delete m;
//         }, m
//             );
//     uitask::Post(f, "DlPost");
// }

// [已停用] 轮询方案：dashbeam_ffi ABI v1 新增 dashbeam_send_stop_ex(handle, int64_t*)，
// 在同一把锁内摘除会话并读取完成数，返回的是终值，不再需要后台轮询线程。
// 保留代码以便回退到旧 dll（无 stop_ex 导出时仍可启用本路径）。
//
// runs on the ui thread: 写入最新已完成数并刷新副标题
// struct DlPeersMsg {
//     DownloadProgressWnd* wnd = nullptr;
//     i64 completed = 0;
// };
//
// static void DlDeliverPeers(DlPeersMsg* msg) {
//     DownloadProgressWnd* wnd = msg->wnd;
//     // 窗口已销毁/已换 → 丢弃（和 DlDeliverSample 同一套防护）
//     if (gDownloadWnd == wnd && !wnd->stopped.load() && msg->completed >= 0) {
//         if (wnd->connectedPeers != (int)msg->completed) {
//             wnd->connectedPeers = (int)msg->completed; // 权威完成数覆盖显示
//             wnd->RefreshSubtitle();
//         }
//     }
//     delete msg;
// }

// 重命名守卫独立于窗口存活：stop 是异步的，回调时窗口可能已销毁
// （ClearDownloadWnd 已置空 gDownloadWnd），但文件名仍必须还原。
static TempRenameGuard* gRenameGuard = nullptr;

static void ReversFileName() {
    if (gRenameGuard) {
        delete gRenameGuard; // ~TempRenameGuard() 在这里还原
        gRenameGuard = nullptr;
    }
}

static void ClearDownloadWnd() {
    gDlPolling = false; // 让轮询线程在下一拍退出
    // 注意：这里不能直接 ReversFileName()。dll 侧以零拷贝方式引用磁盘原文件
    // （ImportMode::TryReference），而 stop 是异步的 —— 若此时还原文件名，
    // 正在传输的对端会读不到文件。还原统一交给 DlOnStopDone。
    gDownloadWnd = nullptr;
}

// --- 异步停止 -------------------------------------------------------------
//
// 为什么必须异步：dashbeam_send_stop 会阻塞至多 ~2 秒（router shutdown 超时），
// 在 UI 线程上调用会卡住消息泵。
//
// 为什么回调里才能还原文件名：dll 侧以零拷贝方式引用磁盘原文件
// （ImportMode::TryReference），stop 完成前把 x.pdf 改回 x 会让正在传输的
// 对端读不到文件而中断。
static void DlOnStopDone(i32 rc, i64 peers) {
    if (rc != 0) {
        logf("(SendMe)DlOnStopDone: stop failed rc=%d\n", (int)rc);
    }
    // 此刻 stop 已完成，dll 不再访问磁盘文件，可以安全还原。
    // gDownloadWnd 可能已被 ClearDownloadWnd 置空（窗口先一步销毁），需判空。
    ReversFileName();
    DownloadProgressWnd* wnd = gDownloadWnd;
    if (!wnd) {
        return;
    }
    if (peers >= 0 && wnd->connectedPeers != (int)peers) {
        wnd->connectedPeers = (int)peers;
    }
    wnd->RefreshSubtitle();
    wnd->ScheduleDelete(); // 幂等：已排程则忽略
}

// 在 UI 线程发起异步停止；完成后（UI 线程）还原文件名并销毁窗口。
static void DlStopAndCloseAsync() {
    DownloadProgressWnd* wnd = gDownloadWnd;
    if (!wnd) {
        return;
    }
    gDlPolling = false;
    wnd->stopped = true; // 停掉动画/进度刷新，避免与销毁竞争
    // 停止后波纹收敛为静态圆，定时器不再需要（窗口若随后销毁，OnDestroy 也会再 Kill 一次）。
    if (wnd->hwnd) {
        KillTimer(wnd->hwnd, kAnimTimerId);
    }
    DashbeamSendStopAsync(DlOnStopDone);
}

// “停止”按钮的回调：还原文件名，但保留窗口（不销毁）。
static void DlOnStopKeepWnd(i32 rc, i64 peers) {
    if (rc != 0) {
        logf("(SendMe)DlOnStopKeepWnd: stop failed rc=%d\n", (int)rc);
    }
    ReversFileName(); // stop 已完成，dll 不再访问磁盘文件
    // 窗口可能已先销毁（OnDestroy 路径），需判空。
    DownloadProgressWnd* wnd = gDownloadWnd;
    if (!wnd) {
        return;
    }
    if (peers >= 0 && wnd->connectedPeers != (int)peers) {
        wnd->connectedPeers = (int)peers; // 权威终值覆盖显示
        wnd->RefreshSubtitle();           // 副标题不由 RefreshLabels() 更新
    }
}

constexpr int kDlDlgMinDy = 340; // 最小高度，保证各区块不被压没

void DownloadProgressWnd::OnCopyTicket(VirtMouseEvent*) {
    if (!linkEdit) {
        return;
    }
    TempStr s = HwndGetTextTemp(linkEdit->hwnd); // 读原生 Edit 的当前文本
    if (str::IsEmptyOrWhiteSpace(s)) {
        return;
    }
    CopyTextToClipboard(s);
}

// 二维码按需生成：ticket 较长（RelayAndAddresses 可能几百字节）时渲染有成本，
// 所以只在用户点开时做一次，并缓存到关闭为止。
void DownloadProgressWnd::ShowQr() {
    if (!qrCtrl) {
        return;
    }
    if (qrCtrl->pix) {
        return; // 已生成，直接展开
    }
    if (str::IsEmptyOrWhiteSpace(ticket)) {
        logf("(SendMe)ShowQr: no ticket yet\n");
        return;
    }
    // 按固定显示边长渲染，而不是固定模块像素：ticket 越长模块越多，
    // 固定模块像素会让二维码随 ticket 变长而变大（250 字节的 ticket 在 4px/模块
    // 下就有 276px，几乎占满 400 宽的对话框）。
    // 这里先渲染一次拿到模块数，再按目标边长反推模块像素重渲染。
    int wantDevice = DpiScale(kDlQrDisplayPx);
    Pixmap* probe = DashbeamTicketQrPixmap(ticket, 1);
    if (!probe) {
        logf("(SendMe)ShowQr: render failed\n");
        return;
    }
    // probe 边长 = 模块数 + 8（4 模块静区 × 2），每个模块 1px。
    int totalModules = probe->width;
    FreePixmap(probe);

    i32 modulePx = wantDevice / totalModules;
    if (modulePx < 1) {
        modulePx = 1; // ticket 很长时保证至少 1px/模块，可扫性优先于尺寸
    }
    Pixmap* px = DashbeamTicketQrPixmap(ticket, modulePx);
    if (!px) {
        logf("(SendMe)ShowQr: render failed\n");
        return;
    }
    qrCtrl->SetQr(px);
    ResizeToContent();
}

// 让窗口高度跟随内容变化（二维码展开/收起、文件框行数变化）。
//
// Relayout() 把当前客户区高度当作下限传回去，所以内容变高时窗口不会长高。
// 这里传 0，让布局按内容算出所需高度，再由窗口自己 resize。
void DownloadProgressWnd::ResizeToContent() {
    if (!hwnd || !layout) {
        return;
    }
    Rect rc = HwndClientRect(hwnd);
    UpdateFileBoxHeight();
    LayoutAndSizeToContent(layout, rc.dx, 0, hwnd);
    DoLayout(HwndClientRect(hwnd).Size());
    HwndInvalidate(hwnd);
}

void DownloadProgressWnd::HideQr() {
    if (!qrCtrl || !qrCtrl->pix) {
        return;
    }
    qrCtrl->SetQr(nullptr);
    ResizeToContent();
}

void DownloadProgressWnd::OnQrClicked(VirtMouseEvent*) {
    if (!qrCtrl) {
        return;
    }
    if (qrCtrl->pix) {
        HideQr();
    } else {
        ShowQr();
    }
}

void DownloadProgressWnd::OnCopyClicked(VirtMouseEvent*) {
    bool ok = CopyTextToClipboard(linkEdit->GetTextTemp()); // 或你保存的完整 ticket
    if (!ok || !copyIcon) {
        return;
    }
    int iconSz = DpiScale(20);
    Color colTxt = ThemeWindowTextColor();
    copyIcon->pix = GetCachedPixmapForSvg(Str(gCopyCheck), iconSz, iconSz, colTxt, kColorTransparent);
    copyIcon->Invalidate(); // 或 HwndInvalidate(hwnd);
    // 重置计时：先 Kill 再 Set，连点也只保留最后一次
    KillTimer(hwnd, kCopyDoneTimerId);
    SetTimer(hwnd, kCopyDoneTimerId, kCopyDoneMs, nullptr);
}

void DownloadProgressWnd::OnTimer(WindowBase::TimerEvent* ev) {
    if (ev->timerId == kAnimTimerId) {
        OnAnimTick();
        return;
    }
    if (ev->timerId != kCopyDoneTimerId) {
        return;
    }
    KillTimer(hwnd, kCopyDoneTimerId); // 一次性
    if (!copyIcon) {
        return;
    }
    int iconSz = DpiScale(20);
    Color colTxt = ThemeWindowTextColor();
    copyIcon->pix = GetCachedPixmapForSvg(Str(gDlgCopy), iconSz, iconSz, colTxt, kColorTransparent);
    copyIcon->Invalidate();
}

void DownloadProgressWnd::OnSize(WindowBase::SizeEvent* ev) {
    // autoLayout 的 DoLayout 已经跑完，这里只需按新宽度修正框高。
    // UpdateFileBoxHeight 自身不再重排（调用方负责），所以这里补一次。
    int before = fileBoxLastDy;
    UpdateFileBoxHeight();
    if (fileBoxLastDy != before) {
        DoLayout(HwndClientRect(hwnd).Size());
    }
}

void DownloadProgressWnd::OnWndProc(WindowBase::WndProcEvent* ev) {
    if (ev->msg != WM_NCCALCSIZE || ev->wparam == FALSE) {
        return; // 其他消息 / wparam==FALSE 时交回框架默认处理
    }
    // wparam==TRUE: lparam 指向 NCCALCSIZE_PARAMS，rgrc[0] 是建议的新客户区
    auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(ev->lparam);
    RECT& client = p->rgrc[0];

    // 左右下三边保留系统 resize 边框（用系统边框宽度收缩），
    // 顶边不下移 -> 客户区吃掉顶部那条非客户区，灰底画到窗口最顶，消除白缝
    int cx = GetSystemMetrics(SM_CXFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
    int cy = GetSystemMetrics(SM_CYFRAME) + GetSystemMetrics(SM_CXPADDEDBORDER);
    client.left += cx;
    client.right -= cx;
    client.bottom -= cy;
    // client.top 不动：顶部 0 像素非客户区

    ev->result = 0;       // 返回 0：只用 rgrc[0]（不做源/目标矩形复制对齐）
    ev->didHandle = true; // 告诉框架用我们的 result，不再走默认
}

// void DownloadProgressWnd::OnNcHitTest(WindowBase::NcHitTestEvent* ev) {
//     Point pt = HwndScreenToClient(hwnd, ev->screenPos);
//     Rect client = HwndClientRect(hwnd);
//     if (!client.Contains(pt)) {
//         return; // 不在客户区（即在 THICKFRAME 边框上）→ 不处理，系统做 resize
//     }
//     // 关闭按钮区域让给按钮本身
//     if (capCloseBtn && capCloseBtn->lastBounds.Contains(pt)) {
//         ev->result = HTCLIENT;
//         ev->didHandle = true;
//         return;
//     }
//     // caption 行内的空白 → 整窗拖动；其它客户区按你需要也可返回 HTCLIENT
//     int capBar_bottom_y = captionRow ? captionRow->lastBounds.Bottom() : 0;
//     if (pt.y <= capBar_bottom_y) { // 只在标题行高度内当拖动区
//         ev->result = HTCAPTION;
//     } else {
//         ev->result = HTCLIENT;
//     }
//     ev->didHandle = true;
//     // 否则不设 didHandle，保持 HTCLIENT（进度条/文件框等正常交互）
// }

void DownloadProgressWnd::OnNcHitTest(WindowBase::NcHitTestEvent* ev) {
    Point pt = HwndScreenToClient(hwnd, ev->screenPos);
    Rect c = HwndClientRect(hwnd);
    if (!c.Contains(pt)) {
        return; // 交给系统默认
    }
    int b = DpiScale(6); // 边缘热区宽度
    bool left = pt.x < b, right = pt.x >= c.dx - b;
    bool top = pt.y < b, bottom = pt.y >= c.dy - b;

    int capBar_bottom_y = captionRow ? captionRow->lastBounds.Bottom() : 0;
    int ht = HTCLIENT;
    if (top && left)
        ht = HTTOPLEFT;
    else if (top && right)
        ht = HTTOPRIGHT;
    else if (bottom && left)
        ht = HTBOTTOMLEFT;
    else if (bottom && right)
        ht = HTBOTTOMRIGHT;
    else if (left)
        ht = HTLEFT;
    else if (right)
        ht = HTRIGHT;
    else if (top)
        ht = HTTOP;
    else if (bottom)
        ht = HTBOTTOM;
    else if (capCloseBtn && capCloseBtn->lastBounds.Contains(pt))
        ht = HTCLIENT; // X 可点
    else if (btnStopIcon && btnStopIcon->lastBounds.Contains(pt))
        ht = HTCLIENT; // ▩ 可点
    else if (pt.y < capBar_bottom_y)
        ht = HTCAPTION; // 顶部条拖动
    else
        ht = HTCLIENT;

    ev->result = ht;
    ev->didHandle = true;
}

void DownloadProgressWnd::Relayout() {
    if (!hwnd || !layout) {
        return;
    }
    // 高度传 0：让布局按内容算出所需高度，窗口随之长高或收缩。
    // 传当前高度会把窗口锁在现有高度，内容变高时无法撑开
    // （ticket 变长、文件框行数增加都受影响）。
    ResizeToContent();
}

void DownloadProgressWnd::UpdateFileBoxHeight() {
    if (!linkEdit || !linkEdit->hwnd || !box) {
        return;
    }
    int lines = (int)SendMessageW(linkEdit->hwnd, EM_GETLINECOUNT, 0, 0);
    if (lines <= 0) {
        return;
    }
    // 行高：字体行高；若 PlatformFontLineHeight 不存在，用
    // GetTextMetrics/GetTextExtentPoint32 量出固定值
    int lineDy = PlatformFontLineHeight(linkEdit->GetFont()); // 字段名以 Edit 实际为准
    int inset = DpiScale(6) * 2 + 8 * 2;                      // Padding(6,10) 的上下 + textPadding 上下
    int wantDy = lines * lineDy + inset;
    if (wantDy == fileBoxLastDy) {
        return;
    }
    fileBoxLastDy = wantDy;
    box->minDy = wantDy;
    // 不在这里 DoLayout：调用方（ResizeToContent / Create）会做完整的
    // 测量 + resize + 重排，在这里先排一次只会做无用功。
}

void DownloadProgressWnd::OnGetMinMaxInfo(WindowBase::GetMinMaxInfoEvent* ev) {
    MINMAXINFO* mmi = ev->mmi; // ← 若字段不叫 mmi，改成 WinGui.h 里的实际名字
    mmi->ptMinTrackSize.x = DpiScale(kDlDlgDx);
    mmi->ptMinTrackSize.y = DpiScale(kDlDlgMinDy);
}

void DownloadProgressWnd::OnAnimTick() {
    if (stopped.load() || !circle) {
        return;
    }
    // 按实际流逝的时间推进，而不是每次 tick 加一个固定值：
    // 定时器间隔会抖动（消息泵繁忙时更明显），固定步长会让波纹忽快忽慢。
    double now = (double)GetTickCount64() / 1000.0;
    double dt = now - animLastTime;
    animLastTime = now;
    if (dt < 0.0 || dt > 1.0) {
        dt = (double)kAnimTickMs / 1000.0; // 首帧或长时间挂起后，用标称步长
    }
    circle->t += dt;
    // 只重绘圆本身，避免每秒 30 次整窗重绘带来的闪烁与 CPU 开销。
    circle->Invalidate();
}

void DownloadProgressWnd::OnStopClicked(VirtMouseEvent*) {
    if (stopped.load()) {
        return;
    }
    stopped = true;
    gDlPolling = false; // 让轮询线程在下一拍退出（轮询路径已停用，保留标志）
    // 波纹已收敛成静态圆，不再需要定时器。
    KillTimer(hwnd, kAnimTimerId);
    // 立刻给出“已停止”反馈（UI 不等 stop）。
    if (circle) {
        circle->state = DlCircleState::Done;
        circle->Invalidate();
    }
    btnStopIcon->enabled = false;
    if (titleLabel) {
        titleLabel->SetText(Tr("已停止"));
    }
    RefreshLabels();
    HwndInvalidate(hwnd);

    // 异步 stop（最多 ~2s）：不能阻塞 UI 线程，也不能在 stop 完成前还原文件名
    // （dll 零拷贝引用原文件）。回调里拿终值 + 还原文件名，窗口保留。
    DashbeamSendStopAsync(DlOnStopKeepWnd);
}

void DownloadProgressWnd::OnProgressData(const DownloadProgressData& d) {
    if (stopped.load()) {
        return;
    }
    if (d.total <=0) return;
    data = d;
    bool done = (d.total > 0 && d.bytes >= d.total);
    if (circle) {
        // 状态切换后立即重绘，否则新状态要等下一次动画 tick 才显现。
        DlCircleState next = done ? DlCircleState::Done : DlCircleState::Transferring;
        if (circle->state != next) {
            circle->state = next;
            circle->Invalidate();
        }
        if (done) {
            // 已收敛成静态圆，不再需要定时器。
            KillTimer(hwnd, kAnimTimerId);
        }
    }
    if (done && titleLabel) {
        titleLabel->SetText(Tr("完成"));
        // HwndSetText(hwnd, Tr("完成"));
    }
    RefreshLabels();
    HwndInvalidate(hwnd);
}

void DownloadProgressWnd::RefreshLabels() {
    i64 perc = data.total > 0 ? data.bytes * 100 / data.total : 0;
    // progress->SetCurrent((int)perc);
    bar->frac = (float)perc / 100.f;
    percLabel->SetText(fmt("%d%%", (int)perc));

    float kbps = (float)data.speed / 1024.f;
    float mbps = (float)data.speed / (1024.f * 1024.f);
    speedLabel->SetText(fmt("%.1f %sB/s", (double)mbps > 1.0 ? mbps : kbps, mbps > 1.0 ? StrL("M") : StrL("K")));

    float doneMb = (float)data.bytes / (1024.f * 1024.f);
    float totalMb = (float)data.total / (1024.f * 1024.f);
    sizeLabel->SetText(fmt("%.1f MB / %.1f MB", (double)doneMb, (double)totalMb));

    bool done = data.total > 0 && data.bytes >= data.total;
    if (stopped.load() || done || data.speed <= 0) {
        etaLabel->SetText(StrL("--"));
    } else {
        i64 secs = (i64)((data.total - data.bytes) / data.speed);
        etaLabel->SetText(fmt(Tr("约 %d 秒").s, secs));
    }
    // DoLayout(HwndClientRect(hwnd).Size());
    HwndInvalidate(hwnd);
}

void DownloadProgressWnd::RefreshSubtitle() {
    if (!subtitleLabel) {
        return;
    }
    // 例：已连接 2 个 · 已完成 1 个
    TempStr s = str::FormatTemp("已连接 %d 个 · 已完成 %d 个", activeConns, connectedPeers);
    subtitleLabel->SetText(Str(s)); // 运行时变量用 Str(...)，不要 StrL
    // DoLayout(HwndClientRect(hwnd).Size());
    HwndInvalidate(hwnd);
}

static void OnCloseClicked(VirtMouseEvent*);

bool DownloadProgressWnd::Create(MainWindow* mainWin) {
    win = mainWin;
    Color colTxt = ThemeWindowTextColor();
    Color colBg = ThemeWindowControlBackgroundColor();
    Color colMuted = ThemeWindowTextDisabledColor();
    PlatformFont* fontText = DlgUiFont(kToolDlgTextFontPx);
    PlatformFont* fontMeta = DlgUiFont(kToolDlgMetaFontPx);
    SetFont(fontText);
    bool isRtl = IsUIRtl();
    {
        CreateCustomArgs args;
        args.owner = win ? win->hwndFrame : nullptr;
        args.title = Tr("正在分享中");
        args.visible = false;
        // args.style = WS_POPUPWINDOW | WS_CAPTION | WS_THICKFRAME;
        // 方案 B 的 WM_NCCALCSIZE ：只有三边
        // args.style = WS_POPUP | WS_THICKFRAME;
        // onWndProc = MkMethod1<DownloadProgressWnd, WindowBase::WndProcEvent*, &DownloadProgressWnd::OnWndProc>(this);

        // 完全无四边框
        args.style = WS_POPUP;
        args.font = fontText;
        args.isRtl = isRtl;
        args.bgColor = colWinBg;
        args.icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(GetAppIconID()));
        CreateCustom(args);
    }
    if (!hwnd) {
        return false;
    }
    SetColors(colTxt, colWinBg);

    // 标题栏底色（COLORREF，0x00BBGGRR）。Color 本仓库就是 COLORREF 布局
    COLORREF capBg = (COLORREF)colWinBg;
    DwmSetWindowAttribute(hwnd, DWMWA_CAPTION_COLOR, &capBg, sizeof(capBg));
    // 可选：标题文字色
    COLORREF capTxt = (COLORREF)colTxt;
    DwmSetWindowAttribute(hwnd, DWMWA_TEXT_COLOR, &capTxt, sizeof(capTxt));

    onGetMinMaxInfo =
        MkMethod1<DownloadProgressWnd, WindowBase::GetMinMaxInfoEvent*, &DownloadProgressWnd::OnGetMinMaxInfo>(this);
    onSize = MkMethod1<DownloadProgressWnd, WindowBase::SizeEvent*, &DownloadProgressWnd::OnSize>(this);

    auto* vbox = new VBox();
    vbox->alignCross = CrossAxisAlign::Stretch;

    HBox* capBar = new HBox();
    capBar->alignCross = CrossAxisAlign::CrossCenter;
    capBar->minDy = DpiScale(16);
    capTitle = NewVirtText({.s = Tr("正在分享中"), .font = fontText, .textColor = colTxt});
    capBar->AddChild(capTitle, 1); // flex=1 占满中间，空白处可拖动
    capCloseBtn = new VirtCloseButton();
    ApplyCloseButtonDpi(capCloseBtn, DpiGet()); // 现成的 DPI 尺寸设置
    capCloseBtn->onClick = MkFunc1Void<VirtMouseEvent*>(OnCloseClicked);
    // 或直接关：MkFunc1Void<VirtMouseEvent*>([](VirtMouseEvent*){ if (gDownloadWnd) gDownloadWnd->ScheduleDelete(); })
    capBar->AddChild(capCloseBtn);
    vbox->AddChild(new Padding(capBar, DpiScaledInsets(8, kToolDlgPadDx)));

    auto* panelBox = new VBox();
    panelBox->alignCross = CrossAxisAlign::Stretch;
    // top row: title left, "停止" right

    HBox* head = NewDlgRow();
    head->rtl = isRtl;
    head->alignCross = CrossAxisAlign::CrossCenter; // 圆点与文字基线对齐
    auto* dot = new StatusDotCtrl();
    // #00BC7D
    // #43D979
    // MkRgb(0x22, 0xC5, 0x5E); // 绿色；用项目实际的 MkColor/ColorFromRGB
    Color deepGreen = MkRgb(0x00, 0xbc, 0x7D);
    Color green = MkRgb(0x43, 0xD9, 0x79);
    dot->col = deepGreen;
    head->AddChild(dot);
    head->AddChild(new Spacer(DpiScale(6), 0)); // 点和文字之间留点间距
    // head->AddChild(new Padding(dot, DpiScaledInsets(0, 0, 0, 6)));
    titleLabel = NewDlgCaption(Tr("正在上传"), fontText, deepGreen);
    titleLabel->padding = {};
    head->AddChild(titleLabel);
    head->AddChild(new Spacer(DpiScale(6), 0)); // 点和文字之间留点间距
    subtitleLabel = NewVirtText({.s = StrL(""), .font = fontMeta, .textColor = green, .isRtl = isRtl});
    // head->AddChild(subtitleLabel);
    head->AddChild(new Spacer(0, 0), 1);

    auto* btnIcon = new IconButtonCtrl();
    int iconSz = DpiScale(20);
    // 停止按钮比其它图标大一号：桌面版是 size-10（40px）的圆形按钮，
    // 20px 在标题栏里既不好点，也显不出外圈细线。
    int stopSz = DpiScale(28);
    btnIcon->baseSize = 28;
    // fg 传文字色，svg 里 stroke="currentColor" 会跟随主题（方块是硬编码红）
    btnIcon->pix = GetCachedPixmapForSvg(Str(gDlStopSvg), stopSz, stopSz, colTxt, kColorTransparent);
    btnIcon->onClick = MkMethod1<DownloadProgressWnd, VirtMouseEvent*, &DownloadProgressWnd::OnStopClicked>(this);
    btnStopIcon = btnIcon; // struct 里 btnStop 换成 IconButtonCtrl* btnStopIcon
    head->AddChild(btnIcon);
    captionRow = head;
    panelBox->AddChild(new Padding(head, DpiScaledInsets(8, kToolDlgPadDx)));
    panelBox->AddChild(new Padding(subtitleLabel, DpiScaledInsets(0, kToolDlgPadDx)));

    // concentric circles, centered
    circle = new CircleCtrl();
    circle->accent = green;
    // 空闲波纹用灰，对齐桌面版 PulseAnimation 的 [183,183,183]。
    circle->accentIdle = MkRgb(0xB7, 0xB7, 0xB7);
    circle->bg = colBg;
    auto* circleRow = new Align(circle);
    circleRow->HAlign = AlignCenter;
    panelBox->AddChild(new Padding(circleRow, DpiScaledInsets(10, kToolDlgPadDx, 4, kToolDlgPadDx)));

    // "keep the app open" hint
    auto* hint = NewDlgLabel(Tr("在分享文件时请保持应用打开"), fontText, colMuted, kToolDlgLineDy);
    auto* hintRow = new Align(hint);
    hintRow->HAlign = AlignCenter;
    panelBox->AddChild(new Padding(hintRow, DpiScaledInsets(0, kToolDlgPadDx)));

    auto* hintTicket = NewDlgLabel(Tr("一次性分享票据"), fontText, colMuted, kToolDlgLineDy);
    auto* hintRowTicket = new Align(hintTicket);
    // hintRow->HAlign = AlignCenter;
    panelBox->AddChild(new Padding(hintRowTicket, DpiScaledInsets(0, kToolDlgPadDx)));

    // 内层：无边框 => 直角；只读但可选中；多行自动换行
    Color editBg = AccentColor(colBg, 8); // 与外层区分的背景色
    Edit::CreateArgs eargs;
    eargs.parent = hwnd;
    eargs.font = fontMeta;
    eargs.text = Str(kDlLinkText);
    eargs.isMultiLine = true;
    eargs.withBorder = false; // 直角
    eargs.noScrollBars = true;
    // eargs.idealSizeLines = 5;
    eargs.idealWidthChars = 40;
    eargs.maxWidthChars = 60;
    eargs.isRtl = isRtl;
    eargs.textPadding = 8; // 文本与边缘留白
    linkEdit = new Edit();
    linkEdit->SetColors(colTxt, editBg); // 内层文本框背景
    linkEdit->Create(eargs);
    SendMessageW(linkEdit->hwnd, EM_SETREADONLY, TRUE, 0);

    // 外层圆角容器
    box = new RoundedBoxCtrl();
    box->fill = AccentColor(colBg, 16); // 外层圆角背景（更深/更浅以区分）
    box->border = ThemeWindowTextDisabledColor();
    box->radius = 8;
    box->minDy = 5 * (PlatformFontLineHeight(fontMeta) / DpiScale(1)) / 1 + 20; // 见下方说明

    // 叠放：圆角框铺满，文本框内缩露出圆角
    auto* overlay = new Overlay();
    overlay->AddChild(box, CrossAxisAlign::Stretch, CrossAxisAlign::Stretch);
    overlay->AddChild(new Padding(linkEdit, DpiScaledInsets(6, 10)), CrossAxisAlign::Stretch, CrossAxisAlign::Stretch);

    // panelBox->AddChild(new Padding(overlay, DpiScaledInsets(kToolDlgFilesPadDy, kToolDlgPadDx)));
    panelBox->AddChild(new Padding(overlay, DpiScaledInsets(0, kToolDlgPadDx)));

    HBox* hintBox = new HBox();

    copyIcon = new IconButtonCtrl();
    // fg 传文字色，svg 里 fill="currentColor" 会跟随主题
    copyIcon->baseSize = 24;
    copyIcon->pix = GetCachedPixmapForSvg(Str(gDlgCopy), iconSz, iconSz, colTxt, kColorTransparent);
    copyIcon->onClick = MkMethod1<DownloadProgressWnd, VirtMouseEvent*, &DownloadProgressWnd::OnCopyClicked>(this);
    onTimer = MkMethod1<DownloadProgressWnd, WindowBase::TimerEvent*, &DownloadProgressWnd::OnTimer>(this);
    hintBox->AddChild(copyIcon);
    hintBox->AddChild(new Spacer(DpiScale(6), 0)); // 点和文字之间留点间距

    auto* hintCopy = NewVirtText(
        {.s = Tr("将此票据发送给想要接收您文件的人"), .font = fontMeta, .textColor = colMuted, .isRtl = isRtl});
    // auto* hintRow = new Align(hint);
    // hintRow->HAlign = AlignCenter;
    hintBox->AddChild(hintCopy);
    hintBox->AddChild(new Spacer(0, 0), 1); // 把二维码按钮推到右侧

    // 二维码入口：旧 dll（无 dashbeam_ticket_qr_bgra）不显示，避免点了没反应。
    if (DashbeamHasQrSupport()) {
        qrBtn = new IconButtonCtrl();
        qrBtn->baseSize = 24;
        qrBtn->pix = GetCachedPixmapForSvg(Str(gDlgQr), iconSz, iconSz, colTxt, kColorTransparent);
        qrBtn->onClick = MkMethod1<DownloadProgressWnd, VirtMouseEvent*, &DownloadProgressWnd::OnQrClicked>(this);
        hintBox->AddChild(qrBtn);
    }
    panelBox->AddChild(new Padding(hintBox, DpiScaledInsets(2, kToolDlgPadDx)));

    // 二维码本体：默认空（GetIdealSize 0），点击后才生成并撑开。
    // 不用 Align 包一层：Align 的 VAlign 默认贴顶，而 VBox 分给它的高度可能
    // 大于二维码本身，上下就会留白。直接放进 VBox，尺寸与 GetIdealSize 一致。
    qrCtrl = new QrCodeCtrl();
    panelBox->AddChild(new Padding(qrCtrl, DpiScaledInsets(0, kToolDlgPadDx)));

    // "传输进度" left, percent right
    HBox* progHead = NewDlgRow();
    progHead->rtl = isRtl;
    progHead->AddChild(NewDlgLabel(Tr("传输进度"), fontMeta, colMuted, kToolDlgLineDy));
    progHead->AddChild(new Spacer(0, 0), 1);
    percLabel = NewVirtText({.s = StrL("0%"), .font = fontMeta, .textColor = colMuted, .isRtl = isRtl});
    progHead->AddChild(percLabel);
    panelBox->AddChild(new Padding(progHead, DpiScaledInsets(10, kToolDlgPadDx, 0, kToolDlgPadDx)));

    // native progress bar
    // progress = new Progress();
    // progress->idealDx = DpiScale(kDlDlgDx - 2 * kToolDlgPadDx);
    // progress->idealDy = DpiScale(6);
    // Progress::CreateArgs pargs;
    // pargs.parent = hwnd;
    // pargs.initialMax = 100;
    // pargs.isRtl = isRtl;
    // progress->Create(pargs);
    // progress->SetColors(colTxt, colBg);
    // vbox->AddChild(new Padding(progress, DpiScaledInsets(0, kToolDlgPadDx)));
    bar = new ProgressBarCtrl();
    Color lightBlueB = MkRgb(0x3B, 0x82, 0xF6);
    Color lightBlue = BlendLighter(lightBlueB, 0.35f); // 或用第二个主题色；按喜好定
    Color lightGreen = MkRgb(0x34, 0xD2, 0x9A);
    bar->c1 = lightBlue;
    bar->c2 = lightGreen;
    bar->track = ThemeWindowControlBackgroundColor();
    bar->border = ThemeWindowTextDisabledColor();
    panelBox->AddChild(new Padding(bar, DpiScaledInsets(0, kToolDlgPadDx)));
    // struct 里 progress 字段改为 ProgressBarCtrl* bar;

    // speed left, "x/y" size right (under the percent)
    HBox* statsRow = NewDlgRow();
    statsRow->rtl = isRtl;
    speedLabel = NewVirtText({.s = StrL(""), .font = fontMeta, .textColor = colMuted, .isRtl = isRtl});
    sizeLabel = NewVirtText(
        {.s = StrL(""), .font = fontMeta, .textColor = colMuted, .align = VirtTextAlign::Right, .isRtl = isRtl});
    statsRow->AddChild(speedLabel);
    statsRow->AddChild(new Spacer(0, 0), 1);
    statsRow->AddChild(sizeLabel);
    panelBox->AddChild(new Padding(statsRow, DpiScaledInsets(0, kToolDlgPadDx)));

    // eta
    etaLabel = NewVirtText({.s = StrL(""), .font = fontMeta, .textColor = colMuted, .isRtl = isRtl});
    panelBox->AddChild(new Padding(etaLabel, DpiScaledInsets(0, kToolDlgPadDx)));

    // 灰色圆角背景垫在内容后面
    auto* panelBg = new PanelBgCtrl();
    panelBg->fill = MkRgb(0xff, 0xff, 0xff);
    // MkGray(0xd2); // 比窗口灰(0xe6)略深，才看得出面板
    panelBg->radius = 10;

    auto* panel = new Overlay();
    panel->AddChild(panelBg, CrossAxisAlign::Stretch, CrossAxisAlign::Stretch);
    panel->AddChild(panelBox, CrossAxisAlign::Stretch, CrossAxisAlign::Stretch);

    // 面板整体再留点外边距，让圆角和窗口边有间隙
    // vbox->AddChild(new Padding(panel, DpiScaledInsets(kToolDlgPadDx, kToolDlgPadDx)));
    // 四参数版，top 单独设成你想要的间距（顺序以项目 DpiScaledInsets 定义为准，top 在首位）
    int gapTop = DpiScale(0); // 想更近就调小，想更远就调大
    vbox->AddChild(new Padding(panel, DpiScaledInsets(gapTop, kToolDlgPadDx, kToolDlgPadDx, kToolDlgPadDx)));

    layout = vbox;

    // 首次按最小宽度排布；文件框高度依赖 Edit 的实际行数，
    // 所以紧接着再量一次并 resize（ResizeToContent 内部会做完整重排）。
    LayoutAndSizeToContent(layout, DpiScale(kDlDlgDx), 0, hwnd);
    ResizeToContent();
    HwndCenterDialog(hwnd, win ? win->hwndFrame : nullptr);
    // UpdateTheme();
    SetIsVisible(true);
    RefreshLabels();
    RefreshSubtitle();

    // 启动波纹动画。约 30fps 对齐 pulse.json 的 fr=30。
    // 用户在系统里关闭了动画效果时不启动，退化为静态圆。
    BOOL animEnabled = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animEnabled, 0) && !animEnabled) {
        animLastTime = 0.0;
    } else {
        animLastTime = (double)GetTickCount64() / 1000.0;
        SetTimer(hwnd, kAnimTimerId, kAnimTickMs, nullptr);
    }
    return true;
}

// ---------------------------------------------------------------------------
// simulated source: a for loop on a worker thread, samples posted to the ui
// thread. A real source calls OnProgressData the same way.

// struct DlSampleMsg {
//     DownloadProgressWnd* wnd = nullptr;
//     DownloadProgressData data{};
//     bool isSample = false; // false = 纯动画帧
// };

// runs on the ui thread: deliver one sample
// static void DlDeliverSample(DlSampleMsg* msg) {
//     DownloadProgressWnd* wnd = msg->wnd;
//     if (gDownloadWnd == wnd && !wnd->stopped.load()) {
//         if (msg->isSample) {
//             wnd->OnProgressData(msg->data);
//         } else {
//             wnd->OnAnimTick();
//         }
//     }
//     delete msg;
// }

// runs on a background thread via RunAsync
// static void DlSimulateAsync(DownloadProgressWnd* wnd) {
//     const int framesPerSample = 30; // 30 * 33ms = 1s
//     int n = dimof(gDlSamples);
//     for (int i = 0; i < n; i++) {
//         for (int f = 0; f < framesPerSample; f++) {
//             if (wnd->stopped.load()) {
//                 return;
//             }
//             ::Sleep(33); // one chunk per second
//             bool last = (f == framesPerSample - 1);
//             auto* msg = new DlSampleMsg{wnd, gDlSamples[i], last};
//             auto fn = MkFunc0<DlSampleMsg>(DlDeliverSample, msg);
//             uitask::Post(fn, nullptr);
//         }
//     }
// }

// ---------------------------------------------------------------------------
// open / close

// 从 {"handle","ticket","hash",...} 里取 "ticket":"..." 的值；没有返回 {}
static TempStr ExtractTicket(Str payload) {
    static const Str kKey = StrL("\"ticket\":\"");
    int keyPos = str::IndexOf(payload, kKey);
    if (keyPos < 0) {
        return {};
    }
    int pos = keyPos + (int)len(kKey);
    int end = str::IndexOfChar(Str(payload.s + pos, payload.len - pos), '\"');
    if (end < 0) {
        return {};
    }
    logf("(SendMe)ExtractTicket: %s\n", Str(payload.s + pos, end));
    return str::DupTemp(Str(payload.s + pos, end));
}

static void CleanUI(bool failed = false) {
    if (!gDownloadWnd) return;
    if (gDownloadWnd->titleLabel) {
        gDownloadWnd->titleLabel->SetText(failed ? Tr("") : Tr("失败"));
    }
    if (gDownloadWnd->circle) {
        gDownloadWnd->circle->state = DlCircleState::Done;
        gDownloadWnd->circle->Invalidate();
    }
    // 传输已结束（失败），波纹不再需要。
    if (gDownloadWnd->hwnd) {
        KillTimer(gDownloadWnd->hwnd, kAnimTimerId);
    }
    gDownloadWnd->data = {};
    gDownloadWnd->RefreshLabels();
    HwndInvalidate(gDownloadWnd->hwnd);
    return;
}

// [已停用] 轮询方案：改用 dashbeam_send_stop_ex 的原子终值（见 DlPeersMsg 处说明）。
// 保留代码以便回退到旧 dll。
//
// runs on a background thread via RunAsync
// static void DlPollPeersAsync(DownloadProgressWnd* wnd) {
//     while (gDlPolling.load()) {
//         // if (wnd->stopped.load()) {
//         //     break;
//         // }
//         i64 completed = DashbeamSendCompletedPeers(); // DashbeamSend.cpp 的薄封装
//         auto* msg = new DlPeersMsg{wnd, completed};
//         uitask::Post(MkFunc0<DlPeersMsg>(DlDeliverPeers, msg), nullptr);
//         ::Sleep(500); // 轮询间隔，观感/开销折中
//     }
// }

// called on the UI thread by DashbeamSend.cpp for every dll event
void DownloadProgressNotifyEvent(Str event, Str payload) {
    if (!gDownloadWnd) {
        return;
    }
    const char* p = payload.s ? payload.s : "";
    if (str::Eq(event, StrL("share-ready"))) {
        // payload: {"handle","ticket","hash","size","entry_type"}
        TempStr ticket = ExtractTicket(payload);
        if (len(ticket) > 0) {
            // 以下 4 行对应原版 printf，用 logf 复刻
            logf("(SendMe)\n=== 分享已就绪 ===\n");
            logf("(SendMe)ticket: %s\n", ticket);
            logf("(SendMe)(完整回执: %s)\n\n", Str(p));
            logf("(SendMe)等待接收端连接...\n");

            // 把 ticket 写入文件框（linkEdit 必须是成员，不能是 Create 里的局部变量）
            if (gDownloadWnd && gDownloadWnd->linkEdit) {
                gDownloadWnd->linkEdit->SetText(ticket);
                // gDownloadWnd->DoLayout(HwndClientRect(gDownloadWnd->hwnd).Size());
                // HwndInvalidate(gDownloadWnd->hwnd);
                gDownloadWnd->Relayout();
            }
            // 留一份原始 ticket：二维码按需渲染，linkEdit 的文本可能被用户改动。
            if (gDownloadWnd) {
                str::Free(gDownloadWnd->ticket);
                gDownloadWnd->ticket = str::Dup(ticket);
            }
        } else {
            logf("(SendMe)[share-ready] %s\n", Str(p));
        }
    } else if (str::Eq(event, StrL("share-error"))) {
        logf("(SendMe)[share-error] 启动分享失败: %s\n", Str(p));
        // 新 ABI：share-error 时 dll 侧已摘除句柄，本地句柄同步失效，
        // 否则后续 DashbeamSendStop 会拿到 DASHBEAM_ERR_UNKNOWN_HANDLE。
        DashbeamSendForgetHandle();
    } else if (str::Eq(event, StrL("share-peer-connected"))) {
        // ++gDownloadWnd->connectedPeers;
        logf("(SendMe)[peer] 新对端连接 (累计 %d): %s\n", gDownloadWnd->connectedPeers, Str(p));
    } else if (str::Eq(event, StrL("transfer-started"))) {
        logf("(SendMe)[transfer] 传输开始\n");
    } else if (str::Eq(event, StrL("transfer-progress"))) {
        // payload = "bytes:total:speed*1000"
        logf("(SendMe)[transfer] 传输进度: %s\n", Str(p));
        // 解析并驱动进度界面（见第 3 节）
        // i64 bytes = 0, total = 0, speedX1000 = 0;
        // int a = str::Find(payload, StrL(":"));
        // int b = a >= 0 ? str::Find(payload, StrL(":"), a + 1) : -1;
        // if (a > 0 && b > a) {
        //     bytes = atoll(Str(payload.s, a).s);
        //     total = atoll(Str(payload.s + a + 1, b - a - 1).s);
        //     speedX1000 = atoll(Str(payload.s + b + 1, payload.len - b - 1).s);
        //     if (gDownloadWnd) {
        //         gDownloadWnd->OnProgressData({bytes, total, speedX1000 / 1000});
        //     }
        // }
        // "bytes:total:speed*1000"
        StrVec parts;
        Split(&parts, payload, StrL(":"));
        if (len(parts) >= 3) {
            DownloadProgressData d;
            d.bytes = (i64)ParseInt64(parts.At(0));
            d.total = (i64)ParseInt64(parts.At(1));
            d.speed = (i64)ParseInt64(parts.At(2)) / 1000; // payload 里是 speed*1000
            if (gDownloadWnd) {
                gDownloadWnd->OnProgressData(d);
            }
        }
    } else if (str::Eq(event, StrL("transfer-completed"))) {
        // payload: {"durationMs","bytes","totalBytes"}
        logf("(SendMe)[transfer] 传输完成: %s\n", Str(p));
    } else if (str::Eq(event, StrL("transfer-failed"))) {
        logf("(SendMe)[transfer] 传输失败: %s\n", Str(p));
        CleanUI();
    } else if (str::Eq(event, StrL("active-connection-count"))) {
        logf("(SendMe)[transfer] 活动连接数: %s\n", Str(p));
        gDownloadWnd->activeConns = (int)ParseInt(Str(p));
        gDownloadWnd->RefreshSubtitle();
    } else if (str::Eq(event, StrL("completed-peer"))) {
        // dll 在对端拉完整包时推送累计完成数；不需要定时器轮询。
        int n = (int)ParseInt(Str(p));
        if (gDownloadWnd->connectedPeers != n) {
            gDownloadWnd->connectedPeers = n;
            gDownloadWnd->RefreshSubtitle();
        }
    }
}

static void OnCloseClicked(VirtMouseEvent*) {
    // 异步 stop：避免 UI 线程卡 ~2s；回调里还原文件名并销毁窗口。
    DlStopAndCloseAsync();
}

static void OnClose(WindowBase::CloseEvent* /*ev*/) {
    // 异步 stop：避免 UI 线程卡 ~2s；回调里还原文件名并销毁窗口。
    DlStopAndCloseAsync();
}

static void OnDestroy(WindowBase::DestroyEvent* /*ev*/) {
    if (gDownloadWnd) {
        gDlPolling = false;
        KillTimer(gDownloadWnd->hwnd, kCopyDoneTimerId);
        KillTimer(gDownloadWnd->hwnd, kAnimTimerId);
        // 窗口已在销毁流程中：不能阻塞，也不能在 stop 完成前还原文件名
        // （dll 零拷贝引用原文件）。只发起异步 stop，文件还原交给
        // ClearDownloadWnd（onBeforeDelete）之后的 DlOnStopDone。
        gDownloadWnd->stopped = true;
        DashbeamSendStopAsync(DlOnStopDone);
    }
}

bool IsDownloadProgressDialogVisible() {
    return gDownloadWnd != nullptr;
}

void CloseDownloadProgressDialog() {
    // 同样走异步 stop：直接 ReversFileName() 会在 stop 完成前还原文件名，
    // 中断 dll 侧的零拷贝传输。
    DlStopAndCloseAsync();
}

static void OnDlWndProc(WindowBase::WndProcEvent* ev) {
    if (ev->msg == WM_NCLBUTTONDBLCLK) {
        ev->result = 0;
        ev->didHandle = true;
    }
}

void ShowDownloadProgressDialog(MainWindow* win, StrVec& paths) {
    if (gDownloadWnd) {
        HwndSetFocus(gDownloadWnd->hwnd);
        return;
    }
    if (len(paths) == 0) {
        MsgBox(win ? win->hwndFrame : nullptr, Tr("No open document to share"), Str(kAppName),
               MB_OK | MB_ICONINFORMATION);
        return;
    }
    auto* wnd = new DownloadProgressWnd();
    wnd->closeOnEsc = true;
    wnd->onBeforeDelete = MkFunc0Void(ClearDownloadWnd);
    wnd->onClose = MkFunc1Void<WindowBase::CloseEvent*>(OnClose);
    wnd->onDestroy = MkFunc1Void<WindowBase::DestroyEvent*>(OnDestroy);
    wnd->onNcHitTest =
        MkMethod1<DownloadProgressWnd, WindowBase::NcHitTestEvent*, &DownloadProgressWnd::OnNcHitTest>(wnd);
    wnd->onWndProc = MkFunc1Void<WindowBase::WndProcEvent*>(OnDlWndProc); // 吞双击，见下
    wnd->SetFont(GetAppFont());
    if (!wnd->Create(win)) {
        delete wnd;
        return;
    }

    StrVec fileList;
    SliceFirst(paths, fileList);
    // paths 是已展开的文件列表（调用方 SliceFirst 过），所以 paths.At(0) 是
    // 第一个文件而不是目录。TempRenameGuard 用它算相对路径（GetRelativeTemp
    // 靠前缀匹配），拿文件当 basePath 会让相对路径全部算成空，接收端就丢了
    // 目录层级。取它的父目录作为 basePath。
    Str basePath = path::GetDirTemp(paths.At(0));
    auto* guard = new TempRenameGuard(paths, basePath);
    if (!guard->Enter()) { // 改名失败就别往下走
        delete guard;
        // 可弹框提示
        return;
    }
    gRenameGuard = guard; // 独立于窗口，见 gRenameGuard 处说明
    const StrVec& pdfPaths = guard->GetPdfAbsPaths();
    // 接收端看到的名字：相对 basePath 的路径，不含 .pdf。
    // 传了它之后 strip_suffix 不再生效（dashbeam 侧 display_name 优先），
    // 但它带目录层级，接收端能还原出 a/sub/y 这样的结构。
    const StrVec& relPaths = guard->GetRelativePaths();

    gDownloadWnd = wnd;
    // 真实分享：dll 在自己线程回调，经 DownloadProgressNotifyEvent 更新界面
    if (DashbeamSendStart(pdfPaths, StrL(".pdf"), &relPaths) <= 0) {
        // 启动失败：dll 侧无会话，但文件名已改，必须立即还原
        // （无异步 stop，无需等回调）。
        ReversFileName();
        wnd->ScheduleDelete();
        return;
    }
    // [已停用] 完成数轮询：改用 dashbeam_send_stop_ex 的原子终值，不再需要后台线程。
    // 回退到旧 dll 时取消下面两行注释（并恢复 DlPollPeersAsync / DlPeersMsg / DlDeliverPeers）。
    // gDlPolling = true;
    // RunAsync(MkFunc0<DownloadProgressWnd>(DlPollPeersAsync, wnd), StrL("DlPollPeersAsync"));
    // modeless: no RunModalWindow, the main window stays enabled
    // auto fn = MkFunc0<DownloadProgressWnd>(DlSimulateAsync, wnd);
    // RunAsync(fn, StrL("DlSimulateAsync"));
}
