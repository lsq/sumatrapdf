/* Copyright 2026 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

// 基于 IFileOpenDialog 的文件/文件夹选择对话框（见 FileDlg.h 的说明）。
//
// 结构：
//   DlgEvents      IFileDialogEvents 实现 + 子类化，在 IDOK 时用
//                  IFileDialog::GetSelectedItems 取所选项（含文件夹），
//                  然后主动关闭对话框，绕开"只认文件"的默认流程。
//   PickImpl       建对话框、Advise、Show、收集结果。
//   PickOnSta      调用线程是 MTA 时，切到专用 STA 线程跑对话框。
//   FDR_*          C 导出。
//
// 不用 STL、不用异常：失败一律走返回值；容器用 StrVec / Arena。

#include "base/Base.h"
#include "base/File.h"
#include "base/Win.h"

#include "FileDlg.h"

#include "SumatraLog.h"

#include <commctrl.h>
#include <process.h>
#include <shobjidl.h>

// ===================================================================
//  结果对象：所选路径的列表
//
// 必须在匿名命名空间外：FileDlg.h 里已前置声明了同名结构体，
// 放在匿名命名空间里会与它冲突。
// ===================================================================

struct FDR_Result {
    StrVec paths;        // 每项是 UTF-8 路径
    Vec<WStr> widePaths; // paths 的 UTF-16 镜像，惰性构建（FDR_GetPath 返回它）
};

namespace {

template <class T>
class ComPtr {
    T* p = nullptr;

public:
    ComPtr() = default;
    ~ComPtr() { Reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    void Reset() {
        if (p) {
            p->Release();
            p = nullptr;
        }
    }
    T** Put() {
        Reset();
        return &p;
    }
    T* Get() const { return p; }
    T* operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

// CoTaskMemFree 管理的字符串（GetDisplayName 的输出）
struct CoStr {
    PWSTR p = nullptr;
    CoStr() = default;
    ~CoStr() {
        if (p) {
            CoTaskMemFree(p);
        }
    }
    CoStr(const CoStr&) = delete;
    CoStr& operator=(const CoStr&) = delete;
    PWSTR* Put() { return &p; }
};

// ===================================================================
//  结果对象：所选路径的列表，UTF-16
// ===================================================================

FDR_Result* NewResult() {
    return new (std::nothrow) FDR_Result();
}

void DestroyResult(FDR_Result* r) {
    delete r;
}

bool IsDirectory(const wchar_t* path) {
    DWORD a = GetFileAttributesW(path);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

// ===================================================================
//  读取对话框当前选择
//
//  GetSelectedItems 在“文件 + 文件夹”混选时只给出焦点项（实测：选一个
//  文件夹加一个文件时它只返回文件夹），所以同时读取视图控件本身的选择
//  （IFolderView2::GetSelection），两者合并。
// ===================================================================

// 取得对话框内文件列表视图的全部选中项。失败时 out 为空。
void GetViewSelection(IFileOpenDialog* dlg, ComPtr<IShellItemArray>& out) {
    // SID_STopLevelBrowser = {4C96BE40-915C-11CF-99D3-00AA004AE837}
    static const GUID kSidTopLevelBrowser = {
        0x4C96BE40, 0x915C, 0x11CF, {0x99, 0xD3, 0x00, 0xAA, 0x00, 0x4A, 0xE8, 0x37}};

    ComPtr<IServiceProvider> sp;
    if (FAILED(dlg->QueryInterface(IID_PPV_ARGS(sp.Put())))) {
        return;
    }
    ComPtr<IShellBrowser> sb;
    if (FAILED(sp->QueryService(kSidTopLevelBrowser, IID_PPV_ARGS(sb.Put())))) {
        return;
    }
    ComPtr<IShellView> sv;
    if (FAILED(sb->QueryActiveShellView(sv.Put()))) {
        return;
    }
    ComPtr<IFolderView2> fv;
    if (FAILED(sv->QueryInterface(IID_PPV_ARGS(fv.Put())))) {
        return;
    }
    fv->GetSelection(FALSE, out.Put());
}

// 把数组里的文件系统路径加入 paths（自动去重）。返回 false 表示内存不足。
bool AddItems(IShellItemArray* arr, StrVec& paths, bool& hasDir, unsigned& seen) {
    seen = 0;
    DWORD n = 0;
    if (!arr || FAILED(arr->GetCount(&n))) {
        return true;
    }
    for (DWORD i = 0; i < n; i++) {
        ComPtr<IShellItem> it;
        if (FAILED(arr->GetItemAt(i, it.Put()))) {
            continue;
        }
        CoStr s;
        if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, s.Put())) && s.p) {
            seen++;
            if (IsDirectory(s.p)) {
                hasDir = true;
            }
            Str path = ToUtf8Temp(WStr(s.p));
            // 两个来源（视图 / 对话框）会重叠，去重后只留一份。
            if (!paths.Contains(path)) {
                paths.Append(path);
            }
        }
    }
    return true;
}

// ===================================================================
//  对话框事件 + 子类化
// ===================================================================

constexpr UINT_PTR kSubclassId = 0x46445201; // 'FDR\1'

class DlgEvents : public IFileDialogEvents {
    LONG ref = 1;
    HWND hooked = nullptr;

public:
    IFileOpenDialog* dlg = nullptr; // 非拥有
    bool intercepted = false;       // 我们主动关闭了对话框（选中了文件夹）
    StrVec picked;                  // 拦截到的所选项

    // IUnknown
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == IID_IUnknown || riid == IID_IFileDialogEvents) {
            *ppv = static_cast<IFileDialogEvents*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
    IFACEMETHODIMP_(ULONG) Release() override {
        ULONG r = InterlockedDecrement(&ref);
        if (!r) {
            delete this;
        }
        return r;
    }

    // IFileDialogEvents：只在需要时挂子类化，其余事件不关心
    IFACEMETHODIMP OnFolderChange(IFileDialog* d) override {
        Hook(d);
        return S_OK;
    }
    IFACEMETHODIMP OnSelectionChange(IFileDialog* d) override {
        Hook(d);
        return S_OK;
    }
    IFACEMETHODIMP OnFileOk(IFileDialog*) override { return S_OK; }
    IFACEMETHODIMP OnFolderChanging(IFileDialog*, IShellItem*) override { return S_OK; }
    IFACEMETHODIMP OnShareViolation(IFileDialog*, IShellItem*, FDE_SHAREVIOLATION_RESPONSE*) override {
        return S_OK;
    }
    IFACEMETHODIMP OnTypeChange(IFileDialog*) override { return S_OK; }
    IFACEMETHODIMP OnOverwrite(IFileDialog*, IShellItem*, FDE_OVERWRITE_RESPONSE*) override { return S_OK; }

    void Hook(IFileDialog* d) {
        if (hooked) {
            return;
        }
        ComPtr<IOleWindow> ow;
        HWND h = nullptr;
        if (SUCCEEDED(d->QueryInterface(IID_PPV_ARGS(ow.Put()))) && SUCCEEDED(ow->GetWindow(&h)) && h) {
            if (SetWindowSubclass(h, SubProc, kSubclassId, reinterpret_cast<DWORD_PTR>(this))) {
                hooked = h;
            }
        }
    }

    // 对话框关闭后、本对象销毁前调用，防止子类化回调持有悬空指针
    void Unhook() {
        if (hooked && IsWindow(hooked)) {
            RemoveWindowSubclass(hooked, SubProc, kSubclassId);
        }
        hooked = nullptr;
    }

    static LRESULT CALLBACK SubProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR ref) {
        DlgEvents* self = reinterpret_cast<DlgEvents*>(ref);
        if (msg == WM_COMMAND && LOWORD(wp) == IDOK) {
            if (self->OnOpenClicked()) {
                return 0;
            }
        } else if (msg == WM_NCDESTROY) {
            self->hooked = nullptr;
            RemoveWindowSubclass(h, SubProc, id);
        }
        return DefSubclassProc(h, msg, wp, lp);
    }

    // 选区里有文件夹时接管：IFileOpenDialog 默认只认文件，直接点"打开"会
    // 在选文件夹时报错。取出所选项后主动关闭，对话框不再走它自己的校验。
    bool OnOpenClicked() {
        if (!dlg) {
            return false;
        }

        ComPtr<IShellItemArray> viewSel, dlgSel;
        GetViewSelection(dlg, viewSel);      // 视图里高亮的全部项
        dlg->GetSelectedItems(dlgSel.Put()); // 对话框报告的选择（作为补充）

        StrVec paths;
        bool hasDir = false;
        unsigned nView = 0, nDlg = 0;
        if (!AddItems(viewSel.Get(), paths, hasDir, nView)) {
            return false;
        }
        if (!AddItems(dlgSel.Get(), paths, hasDir, nDlg)) {
            return false;
        }
        logf("FDR: selection: view=%u dialog=%u merged=%d hasDir=%d\n", nView, nDlg, len(paths),
             hasDir ? 1 : 0);

        if (!hasDir) {
            return false; // 纯文件：走系统默认流程
        }

        picked = paths;
        intercepted = true;

        HRESULT hr = dlg->Close(S_OK);
        logf("FDR: intercepted %d item(s), Close hr=0x%08X\n", len(picked), (unsigned)hr);

        // Close() 在对话框处理 IDOK 期间可能不生效，再投递一条 IDCANCEL 保证关闭。
        // 已置 intercepted，PickImpl 会把"取消"视为成功。
        if (hooked) {
            PostMessageW(hooked, WM_COMMAND, MAKEWPARAM(IDCANCEL, BN_CLICKED), 0);
        }
        return true;
    }
};

// ===================================================================
//  弹出对话框
// ===================================================================

HRESULT PickImpl(HWND owner, const FDR_Options* opt, FDR_Result** out) {
    ComPtr<IFileOpenDialog> dlg;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.Put()));
    if (FAILED(hr)) {
        return hr;
    }

    DWORD o = 0;
    dlg->GetOptions(&o);
    dlg->SetOptions(o | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);

    if (opt) {
        if (opt->title && *opt->title) {
            dlg->SetTitle(opt->title);
        }
        if (opt->initialDir && *opt->initialDir) {
            ComPtr<IShellItem> folder;
            if (SUCCEEDED(
                    SHCreateItemFromParsingName(opt->initialDir, nullptr, IID_PPV_ARGS(folder.Put())))) {
                dlg->SetFolder(folder.Get());
            }
        }
    }

    DlgEvents* ev = new (std::nothrow) DlgEvents();
    if (!ev) {
        return E_OUTOFMEMORY;
    }
    ev->dlg = dlg.Get();
    DWORD cookie = 0;
    dlg->Advise(ev, &cookie);

    hr = dlg->Show(owner); // 模态
    if (ev->intercepted) {
        hr = S_OK; // 我们主动关闭的，不是用户取消
    }
    ev->Unhook();
    dlg->Unadvise(cookie);

    if (SUCCEEDED(hr)) {
        FDR_Result* r = NewResult();
        if (!r) {
            ev->Release();
            return E_OUTOFMEMORY;
        }
        if (ev->intercepted) {
            r->paths = ev->picked;
        } else {
            ComPtr<IShellItemArray> arr;
            if (SUCCEEDED(dlg->GetResults(arr.Put())) && arr) {
                DWORD n = 0;
                arr->GetCount(&n);
                for (DWORD i = 0; i < n; i++) {
                    ComPtr<IShellItem> it;
                    if (FAILED(arr->GetItemAt(i, it.Put()))) {
                        continue;
                    }
                    CoStr s;
                    if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, s.Put())) && s.p) {
                        r->paths.Append(ToUtf8Temp(WStr(s.p)));
                    }
                }
            }
        }
        *out = r;
        hr = S_OK;
    }
    ev->Release();
    return hr;
}

// 调用线程是 MTA 时：在专用 STA 线程上跑对话框，调用线程等待
struct StaJob {
    HWND owner;
    const FDR_Options* opt;
    FDR_Result** out;
    HRESULT hr;
};

unsigned __stdcall StaThreadProc(void* arg) {
    StaJob* j = static_cast<StaJob*>(arg);
    HRESULT hi = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (SUCCEEDED(hi)) {
        j->hr = PickImpl(j->owner, j->opt, j->out); // COM 指针都在 PickImpl 内释放
        CoUninitialize();
    } else {
        j->hr = hi;
    }
    return 0;
}

HRESULT PickOnDedicatedSta(HWND owner, const FDR_Options* opt, FDR_Result** out) {
    StaJob job = {owner, opt, out, E_FAIL};
    uintptr_t th = _beginthreadex(nullptr, 0, StaThreadProc, &job, 0, nullptr);
    if (!th) {
        return E_FAIL;
    }
    WaitForSingleObject(reinterpret_cast<HANDLE>(th), INFINITE);
    CloseHandle(reinterpret_cast<HANDLE>(th));
    return job.hr;
}

} // namespace

// ===================================================================
//  导出的 C 接口
// ===================================================================

extern "C" {

HRESULT __cdecl FDR_PickFiles(HWND owner, const FDR_Options* opt, FDR_Result** out) {
    if (!out) {
        return E_POINTER;
    }
    *out = nullptr;
    if (opt && opt->cbSize < sizeof(FDR_Options)) {
        return E_INVALIDARG;
    }

    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (hrInit == RPC_E_CHANGED_MODE) { // 调用线程已是 MTA
        return PickOnDedicatedSta(owner, opt, out);
    }
    if (FAILED(hrInit)) {
        return hrInit;
    }

    HRESULT hr = PickImpl(owner, opt, out); // S_OK 与 S_FALSE 都要配对 Uninitialize
    CoUninitialize();
    return hr;
}

size_t __cdecl FDR_GetCount(const FDR_Result* r) {
    return r ? (size_t)len(r->paths) : 0;
}

const wchar_t* __cdecl FDR_GetPath(const FDR_Result* r, size_t index) {
    if (!r || index >= (size_t)len(r->paths)) {
        return nullptr;
    }
    // 结果按 C 接口约定返回 UTF-16，且要活到 FDR_Free：缓存在结果对象上。
    FDR_Result* mut = const_cast<FDR_Result*>(r);
    if (mut->widePaths.len != len(r->paths)) {
        VecReset(mut->widePaths);
        for (int i = 0; i < len(r->paths); i++) {
            VecAppend(mut->widePaths, wstr::Dup(ToWStrTemp(r->paths.At(i))));
        }
    }
    return mut->widePaths.els[index].s;
}

void __cdecl FDR_Free(FDR_Result* r) {
    DestroyResult(r);
}

unsigned int __cdecl FDR_GetVersion(void) {
    return (1u << 16) | 0u;
}

} // extern "C"
