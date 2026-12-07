/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

// 基于 IFileOpenDialog 的文件/文件夹选择对话框。
//
// 与旧的 GetOpenFileNameW + OFN_ENABLEHOOK 方案相比：
//   - 用 Vista+ 新式对话框（旧方案因为用了 OFN_ENABLEHOOK 实际拿不到它）；
//   - 支持选中“文件夹”本身（旧方案用 OFN_FILEMUSTEXIST，做不到）。
//
// 只负责“弹对话框 + 返回所选项”，不做递归展开 —— 展开沿用现有的
// ExpandFilesAndFolders（DirIter，跟随 junction），行为与旧流程一致。
//
// 线程：FdrPickFiles 在调用线程上弹模态对话框。调用线程是 STA（UI 线程）
// 时直接运行；是 MTA 时自动切到专用 STA 线程运行，调用线程阻塞等待。
//
// 无异常：所有失败都通过 HRESULT 返回。

#pragma once

#include <windows.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// 选项标志
#define FDR_FLAG_NO_EXPAND 0x00000001 // 不展开文件夹：原样返回所选路径

typedef struct FDR_Options {
    unsigned int cbSize;      // 必须填 sizeof(FDR_Options)
    const wchar_t* title;     // 对话框标题，可为 NULL
    const wchar_t* initialDir; // 初始目录，可为 NULL
    unsigned int flags;       // FDR_FLAG_*
} FDR_Options;

typedef struct FDR_Result FDR_Result; // 不透明句柄

// 弹出对话框（模态，必须在 UI 线程调用，内部会自行初始化 COM）。
//   owner : 父窗口，可为 NULL
//   opt   : 可为 NULL（使用默认值）
//   out   : 返回结果句柄，用完必须 FDR_Free
// 返回值：
//   S_OK                                 成功，out 非 NULL
//   HRESULT_FROM_WIN32(ERROR_CANCELLED)  用户取消，out 为 NULL
//   其他                                  失败，out 为 NULL
HRESULT __cdecl FDR_PickFiles(HWND owner, const FDR_Options* opt, FDR_Result** out);

size_t __cdecl FDR_GetCount(const FDR_Result* r);
// 返回的指针在 FDR_Free 之前有效；index 越界返回 NULL
const wchar_t* __cdecl FDR_GetPath(const FDR_Result* r, size_t index);
// 释放结果句柄
void __cdecl FDR_Free(FDR_Result* r);

// 版本号：高 16 位主版本，低 16 位次版本
unsigned int __cdecl FDR_GetVersion(void);

#ifdef __cplusplus
}
#endif
