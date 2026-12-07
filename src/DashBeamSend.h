/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

// 动态加载 dashbeam_ffi.dll 并封装文件分享（发送）。dll 必须和
// SumatraPDF.exe 在同一目录，否则 DashbeamEnsureLoaded 弹框并返回 false。
//
// ABI 版本：dashbeam.h 的 DASHBEAM_ABI_VERSION == 3。
// 加载时会调用 dashbeam_ffi_version() 校验，不匹配则拒绝加载。

// 确保 dll 已加载并解析到所有导出函数。失败时弹 MessageBox（父窗口 hwndParent）。
bool DashbeamEnsureLoaded(HWND hwndParent);

// 开始分享 paths（UTF-8 路径）。stripSuffix 可为空。
// 返回 >0 的句柄，失败返回 -1（错误已记录到日志）。
// 进度/生命周期通过 DownloadProgressNotifyEvent(event,payload) 回到 UI 线程。
//
// displayNames 可为 nullptr。给定时 display_names[i] 是 paths[i] 在接收端
// 显示的名字，可带目录层级（如 "a/sub/y"），接收端按层级还原目录结构。
// 传了 displayNames 后 stripSuffix 不再生效（dashbeam 侧 display_name 优先），
// 所以 displayNames 必须已经是不含后缀的名字。
i64 DashbeamSendStart(const StrVec& paths, Str stripSuffix, const StrVec* displayNames = nullptr);

// 停止当前分享会话（幂等，可重复调用）。返回 DASHBEAM_OK / DASHBEAM_ERR_*。
//
// completedPeers 可为 nullptr。非空时写入停止前最后一次的已完成对端数：
// 新 dll 走 dashbeam_send_stop_ex，摘除会话与读计数在同一把锁内完成，
// 返回的是终值（无竞态）；句柄无效时写 -1。
//
// 注意：会阻塞至多约 2 秒（router shutdown 超时）。不要在 UI 线程调用，
// UI 线程请用 DashbeamSendStopAsync。
i32 DashbeamSendStop(i64* completedPeers = nullptr);

// stop 完成后的回调，在 UI 线程上被调用。
// rc: DASHBEAM_OK / DASHBEAM_ERR_*；peers: 停止前最终完成对端数（无会话时 -1）。
typedef void (*DashbeamStopDoneFn)(i32 rc, i64 peers);

// 异步停止当前分享会话（幂等）。立即返回，onDone 在 UI 线程上被调用。
//
// 适用场景：UI 线程的关闭/销毁路径。stop 可能阻塞至多 ~2 秒
// （router shutdown 超时），放在 UI 线程会卡住消息泵。
//
// 重要：dll 侧以零拷贝方式引用磁盘上的原文件（ImportMode::TryReference），
// 因此 onDone 被调用之前，调用方不得还原文件名/删除窗口，
// 否则正在进行的传输会因文件消失而中断。
void DashbeamSendStopAsync(DashbeamStopDoneFn onDone);

// 进程退出前调用，停掉所有会话（不销毁 dll 内的全局 tokio runtime）。
// 同步阻塞，仅用于非 UI 线程或进程退出路径。
void DashbeamSendShutdown();

// dll 的 ABI 版本号；旧 dll 无此导出时返回 -1。
i32 DashbeamFfiVersion();

// 会话已在 dll 侧失效（如收到 share-error）时，清理本地句柄状态。
void DashbeamSendForgetHandle();

// 由 DownloadProgressDialog.cpp 实现：在 UI 线程被调用，用事件更新界面。
void DownloadProgressNotifyEvent(Str event, Str payload);

// 返回当前分享会话已完成传输的对端数；无会话/句柄无效返回 -1
i64 DashbeamSendCompletedPeers();

// dll 是否支持二维码渲染（需要 ABI v2）。旧 dll 缺失该导出，调用方应隐藏二维码入口。
bool DashbeamHasQrSupport();

// 渲染 ticket 的接收链接二维码，返回 BGRA8 Pixmap（调用方用 FreePixmap 释放）。
//
// modulePx 是单个二维码模块的像素边长；图片边长 = (模块数 + 8) * modulePx。
// 像素缓冲由本侧分配、dll 只写入，所以没有跨 ABI 的内存所有权问题。
// ticket 为空、dll 不支持、或渲染失败时返回 nullptr。
Pixmap* DashbeamTicketQrPixmap(Str ticket, i32 modulePx);
