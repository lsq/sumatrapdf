/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

#include <atomic>

#include "base/Base.h"
#include "base/File.h"
#include "base/Win.h"
#include "base/UITask.h"

// #include "SumatraPDF.h" // MessageBoxWarning / Tr（如在别处，换对应头）
#include "Translations.h"
#include "DashbeamSend.h"

#include "SumatraLog.h"

// --- dll 的 FFI 签名（与 dashbeam.h 一致）---------------------------------

// 与 dashbeam.h 的 DASHBEAM_ABI_VERSION / DASHBEAM_ERR_* 保持一致。
// 本文件不 include dashbeam.h（dll 是动态加载的），所以在此重复定义。
#define DASHBEAM_ABI_VERSION 1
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
typedef const char* (*Sig_last_error)(void);

static HMODULE gDashbeamDll = nullptr;
static Sig_send_start DynSendStart = nullptr;
static Sig_send_stop DynSendStop = nullptr;
static Sig_send_stop_ex DynSendStopEx = nullptr; // 新 dll 才有；缺失时回退 DynSendStop
static Sig_completed_peers DynCompletedPeers = nullptr;
static Sig_ffi_version DynFfiVersion = nullptr;
static Sig_shutdown DynShutdown = nullptr;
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
    if (!DynSendStart || !DynSendStop || !DynLastError) {
        FreeLibrary(h);
        DynSendStart = nullptr;
        DynSendStop = nullptr;
        DynSendStopEx = nullptr;
        DynCompletedPeers = nullptr;
        DynFfiVersion = nullptr;
        DynShutdown = nullptr;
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
            DynLastError = nullptr;
            MsgBox(hwndParent, Tr("dashbeam_ffi.dll ABI version mismatch"), Str(kDashbeamDllName),
                   MB_OK | MB_ICONERROR);
            return false;
        }
        logf("(SendMe)DashbeamEnsureLoaded: ABI v%d, stop_ex=%s\n", (int)dllAbi,
             DynSendStopEx ? "yes" : "no");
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

i64 DashbeamSendStart(const StrVec& paths, Str stripSuffix) {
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

    // options：公共 relay + RelayAndAddresses ticket + 可选 strip_suffix
    str::Builder ob(GetTempArena());
    ob.Append(StrL("{\"ticket_type\":\"RelayAndAddresses\""));
    if (len(stripSuffix) > 0) {
        ob.Append(StrL(",\"strip_suffix\":\""));
        ob.Append(JsonEscape(stripSuffix));
        ob.Append(StrL("\""));
    }
    ob.Append(StrL("}"));
    TempStr opts = ToStrTemp(ob);

    i64 h = DynSendStart(cPaths, (size_t)n, opts.s, DashbeamOnEvent, nullptr);
    if (h < 0) {
        const char* err = DynLastError ? DynLastError() : nullptr;
        // 新 ABI 区分状态码：-1 参数错误 / -2 句柄无效 / -3 内部错误
        logf("(SendMe)DashbeamSendStart failed: rc=%d (%s) %s\n", (int)h,
             h == DASHBEAM_ERR_INVALID_ARG      ? "invalid-arg"
             : h == DASHBEAM_ERR_UNKNOWN_HANDLE ? "unknown-handle"
             : h == DASHBEAM_ERR_INTERNAL       ? "internal"
                                                : "unknown",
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
