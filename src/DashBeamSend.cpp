/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

#include "base/Base.h"
#include "base/File.h"
#include "base/Win.h"
#include "base/UITask.h"
#include "base/Pixmap.h"

// #include "SumatraPDF.h" // MessageBoxWarning / Tr（如在别处，换对应头）
#include "Translations.h"
#include "DashbeamSend.h"

#include "SumatraLog.h"
#include <atomic>

// --- dll 的 FFI 签名（与 dashbeam.h 一致）---------------------------------

// 与 dashbeam.h 的 DASHBEAM_ABI_VERSION / DASHBEAM_ERR_* 保持一致。
// 本文件不 include dashbeam.h（dll 是动态加载的），所以在此重复定义。
#define DASHBEAM_ABI_VERSION 3
#define DASHBEAM_OK 0
#define DASHBEAM_ERR_INVALID_ARG (-1)
#define DASHBEAM_ERR_UNKNOWN_HANDLE (-2)
#define DASHBEAM_ERR_INTERNAL (-3)

typedef void (*dashbeam_event_cb)(const char* event, const char* payload, void* user_data);
typedef i64 (*Sig_send_start)(const char* const* paths, size_t path_count, const char* options_json,
                              dashbeam_event_cb cb, void* user_data);
typedef i32 (*Sig_send_stop)(i64 handle);
typedef i32 (*Sig_send_stop_ex)(i64 handle, i64* out_completed_peers);
typedef i64 (*Sig_completed_peers)(i64 handle);
typedef i32 (*Sig_ffi_version)(void);
typedef i32 (*Sig_shutdown)(void);
typedef i32 (*Sig_ticket_qr_bgra)(const char* ticket, const char* base_url, u32 min_module_px, u32* out,
                                  u32* out_width, u32* out_height);
typedef const char* (*Sig_last_error)(void);

static HMODULE gDashbeamDll = nullptr;
static Sig_send_start DynSendStart = nullptr;
static Sig_send_stop DynSendStop = nullptr;
static Sig_send_stop_ex DynSendStopEx = nullptr; // 新 dll 才有；缺失时回退 DynSendStop
static Sig_completed_peers DynCompletedPeers = nullptr;
static Sig_ffi_version DynFfiVersion = nullptr;
static Sig_shutdown DynShutdown = nullptr;
static Sig_ticket_qr_bgra DynTicketQrBgra = nullptr; // ABI v2 才有；缺失时不显示二维码
static Sig_last_error DynLastError = nullptr;

// 原子：后台轮询线程（DlPollPeersAsync，回退到旧 dll 时启用）会读，
// UI 线程的 DashbeamSendStop 会写。
static std::atomic<i64> gDashbeamHandle{-1};

constexpr const char* kDashbeamDllName = "dashbeam_ffi.dll";

// --- 加载 ------------------------------------------------------------------

bool DashbeamEnsureLoaded(HWND hwndParent) {
    if (gDashbeamDll) {
        return true;
    }
    // dll 必须和 exe 同目录
    TempStr dllPath = GetPathInExeDirTemp(Str(kDashbeamDllName));
    if (!file::Exists(dllPath)) {
        Str msg = Tr("dashbeam_ffi.dll not found next to SumatraPDF.exe");
        MsgBox(hwndParent, msg, Str(kDashbeamDllName), MB_OK | MB_ICONERROR);
        logf("(SendMe)DashbeamEnsureLoaded: missing %s\n", dllPath);
        return false;
    }
    WCHAR* dllPathW = CWStrTemp(dllPath);
    HMODULE h = LoadLibraryW(dllPathW);
    if (!h) {
        MsgBox(hwndParent, Tr("Failed to load dashbeam_ffi.dll"), Str(kDashbeamDllName), MB_OK | MB_ICONERROR);
        logf("(SendMe)DashbeamEnsureLoaded: LoadLibraryW failed for %s\n", dllPath);
        return false;
    }
    DynSendStart = (Sig_send_start)GetProcAddress(h, "dashbeam_send_start");
    DynSendStop = (Sig_send_stop)GetProcAddress(h, "dashbeam_send_stop");
    DynCompletedPeers = (Sig_completed_peers)GetProcAddress(h, "dashbeam_send_completed_peers");
    DynLastError = (Sig_last_error)GetProcAddress(h, "dashbeam_last_error");
    // 新增导出（dashbeam_ffi ABI v1）。缺失说明是旧 dll，功能上可回退，故不作为硬性要求。
    DynSendStopEx = (Sig_send_stop_ex)GetProcAddress(h, "dashbeam_send_stop_ex");
    DynFfiVersion = (Sig_ffi_version)GetProcAddress(h, "dashbeam_ffi_version");
    DynShutdown = (Sig_shutdown)GetProcAddress(h, "dashbeam_shutdown");
    DynTicketQrBgra = (Sig_ticket_qr_bgra)GetProcAddress(h, "dashbeam_ticket_qr_bgra");
    if (!DynSendStart || !DynSendStop || !DynLastError) {
        FreeLibrary(h);
        DynSendStart = nullptr;
        DynSendStop = nullptr;
        DynSendStopEx = nullptr;
        DynCompletedPeers = nullptr;
        DynFfiVersion = nullptr;
        DynShutdown = nullptr;
        DynTicketQrBgra = nullptr;
        DynLastError = nullptr;
        MsgBox(hwndParent, Tr("dashbeam_ffi.dll is missing required exports"), Str(kDashbeamDllName),
               MB_OK | MB_ICONERROR);
        return false;
    }
    // ABI 版本校验：签名/状态码变更后，旧 exe + 新 dll（或反之）必须显式拒绝，
    // 否则会在回调/停止路径上产生难以定位的崩溃。
    if (DynFfiVersion) {
        i32 dllAbi = DynFfiVersion();
        if (dllAbi != DASHBEAM_ABI_VERSION) {
            logf("(SendMe)DashbeamEnsureLoaded: ABI mismatch, dll=%d header=%d\n", (int)dllAbi,
                 DASHBEAM_ABI_VERSION);
            FreeLibrary(h);
            DynSendStart = nullptr;
            DynSendStop = nullptr;
            DynSendStopEx = nullptr;
            DynCompletedPeers = nullptr;
            DynFfiVersion = nullptr;
            DynShutdown = nullptr;
            DynTicketQrBgra = nullptr;
            DynLastError = nullptr;
            MsgBox(hwndParent, Tr("dashbeam_ffi.dll ABI version mismatch"), Str(kDashbeamDllName),
                   MB_OK | MB_ICONERROR);
            return false;
        }
        logf("(SendMe)DashbeamEnsureLoaded: ABI v%d, stop_ex=%s, qr=%s\n", (int)dllAbi,
             DynSendStopEx ? StrL("yes") : StrL("no"), DynTicketQrBgra ? StrL("yes") : StrL("no"));
    } else {
        logf("(SendMe)DashbeamEnsureLoaded: legacy dll (no dashbeam_ffi_version)\n");
    }
    gDashbeamDll = h;
    return true;
}

// --- 事件 marshal 到 UI 线程 ----------------------------------------------

struct DlEventMsg {
    Str event;   // 堆拷贝
    Str payload; // 堆拷贝
};

static void DlDeliverEvent(DlEventMsg* msg) {
    // UI 线程：交给对话框更新
    DownloadProgressNotifyEvent(msg->event, msg->payload);
    str::Free(msg->event);
    str::Free(msg->payload);
    delete msg;
}

// 注意：此回调在 dll 的 tokio worker 线程上触发，event/payload 仅在回调期间有效，
// 必须复制后再投回 UI 线程。
static void DashbeamOnEvent(const char* event, const char* payload, void* /*user_data*/) {
    auto* msg = new DlEventMsg;
    msg->event = str::Dup(Str(event ? event : ""));
    msg->payload = str::Dup(Str(payload ? payload : ""));
    auto fn = MkFunc0<DlEventMsg>(DlDeliverEvent, msg);
    uitask::Post(fn, nullptr);
}

// --- json 转义（strip_suffix 等字符串字段）--------------------------------

static TempStr JsonEscape(Str s) {
    str::Builder b(GetTempArena());
    for (int i = 0; i < s.len; i++) {
        char c = s.s[i];
        if (c == '"' || c == '\\') {
            b.AppendChar('\\');
            b.AppendChar(c);
        } else if (c == '\n') {
            b.Append(StrL("\\n"));
        } else if (c == '\r') {
            b.Append(StrL("\\r"));
        } else if (c == '\t') {
            b.Append(StrL("\\t"));
        } else {
            b.AppendChar(c);
        }
    }
    return ToStrTemp(b);
}

// --- 开始 / 停止 -----------------------------------------------------------

// displayNames 可为空（nullptr / 空 StrVec）：此时接收端看到的名字由
// strip_suffix 从磁盘文件名剥出来。
//
// displayNames 非空时，display_names[i] 是 paths[i] 在接收端显示的名字，
// 可以带目录层级（如 "a/sub/y"），接收端会按层级还原目录结构。
// 注意：传了 display_names 后 strip_suffix 不再生效 —— dashbeam 侧
// display_name 优先，不会再剥后缀，所以 displayNames 必须已经是不含后缀的。
i64 DashbeamSendStart(const StrVec& paths, Str stripSuffix, const StrVec* displayNames) {
    if (!DynSendStart) {
        return -1;
    }
    // paths 转成 const char*[]（dll 要求 UTF-8 路径）
    int n = len(paths);
    if (n <= 0) {
        return -1;
    }
    const char** cPaths = AllocArrayTemp<const char*>(n);
    for (int i = 0; i < n; i++) {
        cPaths[i] = paths.At(i).s; // Str 内部是以 \0 结尾的 utf8
        logf("(SendMe)正在提取文件：%s\n", paths.At(i));
    }

    // options：公共 relay + RelayAndAddresses ticket + 可选 strip_suffix / display_names
    str::Builder ob(GetTempArena());
    ob.Append(StrL("{\"ticket_type\":\"RelayAndAddresses\""));
    if (len(stripSuffix) > 0) {
        ob.Append(StrL(",\"strip_suffix\":\""));
        ob.Append(JsonEscape(stripSuffix));
        ob.Append(StrL("\""));
    }
    // 与 paths 平行；数组可以短于 paths，缺失项回退到 strip_suffix / 磁盘文件名。
    if (displayNames && len(*displayNames) > 0) {
        ob.Append(StrL(",\"display_names\":["));
        int dn = len(*displayNames);
        for (int i = 0; i < dn; i++) {
            if (i > 0) {
                ob.AppendChar(',');
            }
            Str dnStr = displayNames->At(i);
            if (str::IsEmptyOrWhiteSpace(dnStr)) {
                ob.Append(StrL("null"));
            } else {
                ob.AppendChar('"');
                ob.Append(JsonEscape(dnStr));
                ob.AppendChar('"');
            }
        }
        ob.AppendChar(']');
    }
    ob.Append(StrL("}"));
    TempStr opts = ToStrTemp(ob);

    i64 h = DynSendStart(cPaths, (size_t)n, opts.s, DashbeamOnEvent, nullptr);
    if (h < 0) {
        const char* err = DynLastError ? DynLastError() : nullptr;
        // 新 ABI 区分状态码：-1 参数错误 / -2 句柄无效 / -3 内部错误
        logf("(SendMe)DashbeamSendStart failed: rc=%d (%s) %s\n", (int)h,
             h == DASHBEAM_ERR_INVALID_ARG      ? StrL("invalid-arg")
             : h == DASHBEAM_ERR_UNKNOWN_HANDLE ? StrL("unknown-handle")
             : h == DASHBEAM_ERR_INTERNAL       ? StrL("internal")
                                                : StrL("unknown"),
             err ? Str(err) : StrL("unknown"));
        return -1;
    }
    gDashbeamHandle.store(h);
    return h;
}

i32 DashbeamSendStop(i64* completedPeers) {
    // completedPeers 语义：写入停止前最后一次的已完成对端数；
    // 无会话/句柄无效时写 -1。
    if (completedPeers) {
        *completedPeers = -1;
    }
    // 先原子取走再清零：DashbeamSendStop 可能被重入（OnStopClicked / OnClose / OnDestroy），
    // 且后台线程可能同时在调 DashbeamSendCompletedPeers。
    // 只有取到非负句柄的那一次才真正 stop，保证幂等。
    i64 h = gDashbeamHandle.exchange(-1);
    if (h < 0 || !DynSendStop) {
        return DASHBEAM_OK; // 幂等：无会话也算成功
    }
    // 优先用 stop_ex：在同一把锁内摘除会话并读取计数，
    // 因此返回的是终值，不会因 stop 与最后一次完成之间的时间窗而丢数。
    i32 rc = DynSendStopEx ? DynSendStopEx(h, completedPeers) : DynSendStop(h);
    if (rc != DASHBEAM_OK) {
        const char* err = DynLastError ? DynLastError() : nullptr;
        logf("(SendMe)DashbeamSendStop rc=%d: %s\n", (int)rc, err ? Str(err) : StrL("unknown"));
    } else if (completedPeers) {
        logf("(SendMe)DashbeamSendStop ok, completedPeers=%d\n", (int)*completedPeers);
    }
    return rc;
}

// 进程退出前调用：停掉所有会话。不销毁 dll 内的全局 tokio runtime。
void DashbeamSendShutdown() {
    if (DynShutdown) {
        i32 n = DynShutdown();
        logf("(SendMe)DashbeamSendShutdown stopped %d session(s)\n", (int)n);
    }
    gDashbeamHandle.store(-1);
}

// --- 异步 stop 的后台上下文 -------------------------------------------------

struct DashbeamStopAsyncCtx {
    i64 handle;
    DashbeamStopDoneFn onDone;
};

struct DashbeamStopResult {
    DashbeamStopDoneFn fn;
    i32 rc;
    i64 peers;
};

// UI 线程：把结果交给调用方。
static void DashbeamDeliverStopResult(DashbeamStopResult* r) {
    if (r->fn) {
        r->fn(r->rc, r->peers);
    }
    delete r;
}

// 后台线程：执行可能阻塞 ~2s 的 stop，然后投递回 UI 线程。
static void DashbeamStopWorker(DashbeamStopAsyncCtx* c) {
    i64 peers = -1;
    i32 rc = DynSendStopEx ? DynSendStopEx(c->handle, &peers) : DynSendStop(c->handle);
    if (rc != DASHBEAM_OK) {
        const char* err = DynLastError ? DynLastError() : nullptr;
        logf("(SendMe)DashbeamSendStopAsync rc=%d: %s\n", (int)rc, err ? Str(err) : StrL("unknown"));
    } else {
        logf("(SendMe)DashbeamSendStopAsync ok, completedPeers=%d\n", (int)peers);
    }
    // 回到 UI 线程再回调：调用方要在回调里还原文件名/销毁窗口，
    // 且 stop 完成前文件必须保持重命名状态（dll 侧是零拷贝引用原文件）。
    auto* res = new DashbeamStopResult{c->onDone, rc, peers};
    uitask::Post(MkFunc0<DashbeamStopResult>(DashbeamDeliverStopResult, res), nullptr);
    delete c;
}

// UI 线程：无会话时直接回调，保持调用方控制流一致（不必特判）。
static void DashbeamDeliverNoSession(DashbeamStopDoneFn* fn) {
    (*fn)(DASHBEAM_OK, -1);
    delete fn;
}

void DashbeamSendStopAsync(DashbeamStopDoneFn onDone) {
    // 先在调用线程上原子取走句柄：保证幂等，且后续不再有并发 stop。
    i64 h = gDashbeamHandle.exchange(-1);
    if (h < 0 || !DynSendStop) {
        if (onDone) {
            auto* fn = new DashbeamStopDoneFn(onDone);
            uitask::Post(MkFunc0<DashbeamStopDoneFn>(DashbeamDeliverNoSession, fn), nullptr);
        }
        return;
    }
    // 后台线程：stop 可能阻塞至多 ~2 秒（router shutdown 超时），
    // 绝不能放在 UI 线程（窗口销毁/关闭路径上会卡住消息泵）。
    auto* ctx = new DashbeamStopAsyncCtx{h, onDone};
    RunAsync(MkFunc0<DashbeamStopAsyncCtx>(DashbeamStopWorker, ctx), StrL("DashbeamSendStopAsync"));
}

// 返回当前分享会话已完成传输的对端数；无会话/句柄无效/未加载返回 -1
i64 DashbeamSendCompletedPeers() {
    i64 h = gDashbeamHandle.load();
    if (!DynCompletedPeers || h < 0) {
        return -1;
    }
    return DynCompletedPeers(h);
}

// dll 的 ABI 版本号；旧 dll 无此导出时返回 -1。
i32 DashbeamFfiVersion() {
    return DynFfiVersion ? DynFfiVersion() : -1;
}

// 会话已失效（收到 share-error 后 dll 侧已摘除句柄），调用方据此清理本地状态。
void DashbeamSendForgetHandle() {
    gDashbeamHandle.store(-1);
}

// --- 二维码 ---------------------------------------------------------------

Pixmap* DashbeamTicketQrPixmap(Str ticket, i32 modulePx) {
    if (!DynTicketQrBgra || str::IsEmptyOrWhiteSpace(ticket)) {
        return nullptr;
    }
    // dll 渲染的是完整接收链接（"<base>?ticket=<ticket>"），扫码后直接打开接收页。
    // 像素为 0xAARRGGBB，与 PixmapFormat::BGRA8 内存布局一致，可直接 blit。
    //
    // 缓冲由调用方提供，dll 只写入不分配 —— 因此没有需要 free 的跨 ABI 内存。
    // 边长 = (模块数 + 8) * modulePx（含 4 模块静区），由 dll 回报实际尺寸，
    // 所以这里先给一个宽裕的上限再按回报值截断。
    constexpr u32 kMaxSide = 4096;
    TempStr ticketC = str::DupTemp(ticket); // dll 需要以 \0 结尾的 utf8
    u32 side = kMaxSide;
    // 48bpp 的整幅缓冲对 4096² 太大，先按常见规模分配，不够再放大重试。
    static const u32 kGuess[] = {512, 1024, 2048, kMaxSide};
    for (u32 guess : kGuess) {
        side = guess;
        Pixmap* px = AllocPixmap((int)side, (int)side, PixmapFormat::BGRA8, false);
        if (!px) {
            return nullptr;
        }
        u32 w = side;
        u32 h = side;
        // 把整个 Pixmap 像素区交给 dll（32bpp，stride == width*4）。dll 把二维码
        // 写在左上角，并在 w/h 里回报实际边长（= (模块数+8) * modulePx）。
        i32 rc = DynTicketQrBgra(ticketC.s, nullptr, (u32)modulePx, (u32*)px->data, &w, &h);
        if (rc == DASHBEAM_OK) {
            if (w == side && h == side) {
                return px;
            }
            // dll 回报的实际尺寸比缓冲小：按行裁出紧凑的 Pixmap。
            // 源缓冲每行是 side 个像素（不是 w 个），所以要按 px->stride 步进。
            Pixmap* tight = AllocPixmap((int)w, (int)h, PixmapFormat::BGRA8, false);
            if (!tight) {
                FreePixmap(px);
                return nullptr;
            }
            for (u32 y = 0; y < h; y++) {
                memcpy(tight->data + (size_t)y * tight->stride, px->data + (size_t)y * px->stride,
                       (size_t)w * 4);
            }
            FreePixmap(px);
            return tight;
        }
        FreePixmap(px);
        if (rc != DASHBEAM_ERR_INVALID_ARG) {
            const char* err = DynLastError ? DynLastError() : nullptr;
            logf("(SendMe)DashbeamTicketQrPixmap rc=%d: %s\n", (int)rc, err ? Str(err) : StrL("unknown"));
            return nullptr;
        }
        // INVALID_ARG：可能是缓冲过小，继续用更大的尺寸重试。
        const char* err = DynLastError ? DynLastError() : nullptr;
        logf("(SendMe)DashbeamTicketQrPixmap: %s (retrying larger)\n", err ? Str(err) : StrL("unknown"));
    }
    return nullptr;
}

// dll 是否支持二维码渲染（ABI v2）。旧 dll 缺失该导出，调用方应隐藏二维码入口。
bool DashbeamHasQrSupport() {
    return DynTicketQrBgra != nullptr;
}
