#include "fence_window.h"
#include "settings_panel.h"
#include "context_menu.h"
#include "menu_icons.h"
#include "config.h"
#include "explorer_sort.h"
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>     // IShellFolder, PIDL helpers (shell context menu)
#include <shobjidl.h>   // IContextMenu
#include <shlwapi.h>
#include <ole2.h>       // DoDragDrop, IDropSource
#include <commctrl.h>   // TrackMouseEvent (hover leave tracking)
#include <cmath>
#include <iterator>
#include <set>

HWND FenceWindow::s_owner = nullptr;

// Thread whose input queue we are attached to, if any. All fences live on
// one UI thread, so the attachment is thread-wide rather than per window.
static DWORD s_focusAttachedThread = 0;

// Inset between the fence border and the icon grid (also the free-drag clamp)
static const float kGridPad = 4.0f;

// Every live fence (the app runs one UI thread), so a selection can be
// exclusive app-wide: selecting in one fence clears the others.
static std::vector<FenceWindow*> s_liveFences;

static LONG s_nestedOperations = 0;
struct NestedOperationGuard {
    NestedOperationGuard() { FenceWindow::BeginNestedOperation(); }
    ~NestedOperationGuard() { FenceWindow::EndNestedOperation(); }
};

bool FenceWindow::IsNestedOperationActive() {
    return InterlockedCompareExchange(&s_nestedOperations, 0, 0) > 0;
}
void FenceWindow::BeginNestedOperation() { InterlockedIncrement(&s_nestedOperations); }
void FenceWindow::EndNestedOperation() { InterlockedDecrement(&s_nestedOperations); }

// Process is DPI-aware (see main.cpp), so this returns the real scale factor
static float DpiScale() {
    HDC h = GetDC(nullptr);
    int d = h ? GetDeviceCaps(h, LOGPIXELSX) : 0;
    if (h) ReleaseDC(nullptr, h);
    return d > 0 ? d / 96.0f : 1.0f;
}

// Alignment grid step in physical pixels (0 = snapping off). The size is a
// user preference in 96-DPI design pixels, shared by fence moves and resizes.
static int SnapStepPx() {
    int design = Config::SnapGrid();
    if (design <= 0) return 0;
    int px = (int)(design * DpiScale() + 0.5f);
    return px > 1 ? px : 0;
}

static int SnapToGrid(int v, int step) {
    return step > 0 ? (int)lroundf((float)v / step) * step : v;
}

// The desktop parent runs on explorer's DPI awareness (Per-Monitor v2 on
// modern Windows, matching our manifest). On the off chance the host context
// differs from ours, Windows refuses to create the child — so for the
// creation call we adopt the host's context and restore ours right after.
#ifndef DPI_AWARENESS_CONTEXT_UNAWARE
DECLARE_HANDLE(DPI_AWARENESS_CONTEXT);
#endif
typedef DPI_AWARENESS_CONTEXT (WINAPI *GetWinDpiCtxT)(HWND);
typedef DPI_AWARENESS_CONTEXT (WINAPI *SetThreadDpiCtxT)(DPI_AWARENESS_CONTEXT);

static DPI_AWARENESS_CONTEXT AdoptHostAwareness(HWND host) {
    if (!host) return nullptr;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32) return nullptr;
    auto getCtx = (GetWinDpiCtxT)(void*)GetProcAddress(u32, "GetWindowDpiAwarenessContext");
    auto setCtx = (SetThreadDpiCtxT)(void*)GetProcAddress(u32, "SetThreadDpiAwarenessContext");
    if (!getCtx || !setCtx) return nullptr;
    DPI_AWARENESS_CONTEXT hostCtx = getCtx(host);
    return hostCtx ? setCtx(hostCtx) : nullptr;  // nullptr = nothing to restore
}

static void RestoreAwareness(DPI_AWARENESS_CONTEXT prev) {
    if (!prev) return;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (!u32) return;
    auto setCtx = (SetThreadDpiCtxT)(void*)GetProcAddress(u32, "SetThreadDpiAwarenessContext");
    if (setCtx) setCtx(prev);
}

HWND FenceWindow::DesktopHost() {
    // On Windows 11 the desktop is one layered surface owned by
    // SHELLDLL_DefView (it paints the wallpaper *and* composites the icon
    // list). Arbitrary children of Progman/WorkerW are never painted into
    // that surface and therefore never appear on screen. The one window
    // whose normal child painting the shell does composite is the desktop
    // icon list (SysListView32), so fences parent themselves to it — they
    // render, and they become part of the desktop tree (immune to Win+D).
    auto listViewOf = [](HWND shell) -> HWND {
        if (!shell) return nullptr;
        for (HWND dv = FindWindowExW(shell, nullptr, L"SHELLDLL_DefView", nullptr); dv;
             dv = FindWindowExW(shell, dv, L"SHELLDLL_DefView", nullptr)) {
            HWND lv = FindWindowExW(dv, nullptr, L"SysListView32", nullptr);
            if (lv) return lv;
        }
        return nullptr;
    };
    HWND progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return nullptr;
    if (HWND lv = listViewOf(progman)) return lv;
    // Wallpaper/slideshow layouts: Progman → WorkerW → SHELLDLL_DefView
    for (HWND ww = FindWindowExW(progman, nullptr, L"WorkerW", nullptr); ww;
         ww = FindWindowExW(progman, ww, L"WorkerW", nullptr))
        if (HWND lv = listViewOf(ww)) return lv;
    // Rare shell states put the WorkerW at the top level
    for (HWND ww = FindWindowExW(nullptr, nullptr, L"WorkerW", nullptr); ww;
         ww = FindWindowExW(nullptr, ww, L"WorkerW", nullptr))
        if (HWND lv = listViewOf(ww)) return lv;
    return progman;   // no icon list (icons disabled?) — best effort
}

// ── OLE Drop Target ──
// DragAcceptFiles only surfaces CF_HDROP (filesystem paths). System icons
// (Ce PC, Corbeille) are shell namespace objects carried as CFSTR_SHELLIDLIST
// PIDLs. RegisterDragDrop + IDropTarget receives both, and
// SHCreateShellItemArrayFromDataObject resolves them uniformly into IShellItem
// objects from which we extract display names and parse paths.

static UINT s_cfShellIdList = 0;

// Fence that accepted the most recent drop. The drag source reads it right
// after DoDragDrop returns to tell a move to another fence (remove from the
// source) apart from a drop back onto itself (the icon stays).
static HWND s_lastDropHwnd = nullptr;
// Chemins réellement acceptés par la dernière cible : la source ne retire
// jamais un élément dont le drop a échoué.
static std::vector<std::wstring> s_lastDropAcceptedPaths;

// App-wide icon clipboard: Ctrl+C/X fill it from the selection, Ctrl+V pastes
// it into the focused fence. Entries are snapshots - a cut keeps the source
// list untouched until the paste actually succeeds.
struct ClipboardEntry {
    std::wstring name, path, ext;
    ULONGLONG size = 0;
    FILETIME lastWrite = {};
    bool isDir = false;
};
static struct {
    std::vector<ClipboardEntry> entries;
    bool cut = false;
    HWND source = nullptr;
} s_iconClipboard;

// ── Undo / redo ──
// Icon-list edits are undoable app-wide: a snapshot of the touched fences is
// taken just before an action and committed only if the lists really changed.
// Mapped fences are skipped - their content is the folder listing, and real
// file operations (move/delete) are not undoable.
struct IconSnapshot {
    HWND hwnd = nullptr;
    std::vector<IconEntry> icons;
};
struct UndoRecord {
    std::wstring label;
    std::vector<IconSnapshot> before, after;
};
static std::vector<UndoRecord> s_undoStack, s_redoStack;
static std::vector<IconSnapshot> s_pendingDragUndo;   // in-fence drag start state
static const size_t kUndoLimit = 50;

static FenceWindow* FenceFromHwnd(HWND h) {
    if (!h || !IsWindow(h)) return nullptr;
    return (FenceWindow*)GetWindowLongPtr(h, GWLP_USERDATA);
}

static std::vector<IconSnapshot> CaptureUndo(const std::vector<HWND>& hwnds) {
    std::vector<IconSnapshot> snaps;
    snaps.reserve(hwnds.size());
    for (HWND h : hwnds) {
        FenceWindow* f = FenceFromHwnd(h);
        if (!f || f->IsMapped()) continue;
        snaps.push_back({ h, f->Icons() });
    }
    return snaps;
}

static bool SameIconList(const std::vector<IconEntry>& a,
                         const std::vector<IconEntry>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].path != b[i].path || a[i].name != b[i].name ||
            a[i].x != b[i].x || a[i].y != b[i].y)
            return false;
    return true;
}

static void CommitUndo(const std::wstring& label, std::vector<IconSnapshot> before) {
    UndoRecord rec;
    rec.label = label;
    for (auto& s : before) {
        FenceWindow* f = FenceFromHwnd(s.hwnd);
        if (!f || SameIconList(s.icons, f->Icons())) continue;
        rec.after.push_back({ s.hwnd, f->Icons() });
        rec.before.push_back(std::move(s));
    }
    if (rec.before.empty()) return;
    s_undoStack.push_back(std::move(rec));
    if (s_undoStack.size() > kUndoLimit) s_undoStack.erase(s_undoStack.begin());
    s_redoStack.clear();
}

static void ApplySnapshots(const std::vector<IconSnapshot>& snaps) {
    for (const auto& s : snaps) {
        FenceWindow* f = FenceFromHwnd(s.hwnd);
        if (!f || f->IsMapped()) continue;
        f->SetIcons(s.icons);
        f->RelayoutIcons();
    }
}

static void Undo() {
    // Un instantané remplace les vecteurs d'icônes : il ne doit jamais le faire
    // pendant qu'un geste conserve des index dans ces vecteurs.
    for (const FenceWindow* f : s_liveFences)
        if (f->HasActiveGesture()) return;
    if (s_undoStack.empty()) return;
    UndoRecord rec = std::move(s_undoStack.back());
    s_undoStack.pop_back();
    ApplySnapshots(rec.before);
    s_redoStack.push_back(std::move(rec));
    Config::MarkDirty();
}

static void Redo() {
    for (const FenceWindow* f : s_liveFences)
        if (f->HasActiveGesture()) return;
    if (s_redoStack.empty()) return;
    UndoRecord rec = std::move(s_redoStack.back());
    s_redoStack.pop_back();
    ApplySnapshots(rec.after);
    s_undoStack.push_back(std::move(rec));
    Config::MarkDirty();
}

static void InvalidateUndoHistory() {
    // Les instantanés ne représentent plus l'état réel des fichiers.
    s_undoStack.clear();
    s_redoStack.clear();
    s_pendingDragUndo.clear();
}

void FenceWindow::ClearTransientState() {
    InvalidateUndoHistory();
    s_iconClipboard.entries.clear();
    s_iconClipboard.cut = false;
    s_iconClipboard.source = nullptr;
}

enum class FolderMove { Rejected, Moved, SourceUnverified };

static FolderMove MoveIntoFolder(const std::wstring& src, const std::wstring& folder) {
    if (src.empty() || folder.empty()) return FolderMove::Rejected;
    size_t slash = src.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash + 1 >= src.size()) return FolderMove::Rejected;
    std::wstring dst = folder;
    if (dst.back() != L'\\') dst += L'\\';
    dst += src.substr(slash + 1);
    if (_wcsicmp(dst.c_str(), src.c_str()) == 0) return FolderMove::Rejected;
    if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES)
        return FolderMove::Rejected;
    if (!MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_COPY_ALLOWED))
        return FolderMove::Rejected;
    // Entre deux volumes, Windows peut réussir la copie sans supprimer la source.
    if (GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) {
        DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            return FolderMove::Moved;
    }
    return FolderMove::SourceUnverified;
}

// Copy `src` into `folder` without ever overwriting: on a name clash the copy
// becomes "name - copie.ext", then "name - copie (2).ext", etc. (Explorer's
// wording). Directories are left alone - a recursive copy is out of scope.
static bool CopyIntoFolder(const std::wstring& src, const std::wstring& folder) {
    if (src.empty() || folder.empty()) return false;
    DWORD attrs = GetFileAttributesW(src.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY))
        return false;
    size_t slash = src.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash + 1 >= src.size()) return false;
    std::wstring name = src.substr(slash + 1);
    std::wstring base = name, ext;
    size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        base = name.substr(0, dot);
        ext = name.substr(dot);
    }
    std::wstring dst;
    for (int i = 0; i < 100; i++) {
        std::wstring suffix = i == 0 ? L""
            : (i == 1 ? L" - copie" : L" - copie (" + std::to_wstring(i) + L")");
        dst = folder;
        if (dst.back() != L'\\') dst += L'\\';
        dst += base + suffix + ext;
        if (GetFileAttributesW(dst.c_str()) == INVALID_FILE_ATTRIBUTES) break;
        dst.clear();
    }
    if (dst.empty()) return false;
    return CopyFileW(src.c_str(), dst.c_str(), TRUE) != FALSE;
}

// Label shown under a dropped icon: the file name, extension stripped for
// files (folders may legitimately contain dots such as "v1.2").
static std::wstring DisplayLabelForPath(const std::wstring& path) {
    std::wstring display = PathFindFileNameW(path.c_str());
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        const wchar_t* extension = PathFindExtensionW(display.c_str());
        display.resize(static_cast<size_t>(extension - display.c_str()));
    }
    return display;
}

static std::wstring ReadDropPath(HDROP drop, UINT index) {
    const UINT length = DragQueryFileW(drop, index, nullptr, 0);
    if (!length) return {};
    std::wstring path(static_cast<size_t>(length) + 1, L'\0');
    if (DragQueryFileW(drop, index, path.data(), length + 1) != length) return {};
    path.resize(length);
    return path;
}

static bool HasShellDropFormat(IDataObject* pDataObj) {
    FORMATETC fmt = {};
    fmt.dwAspect = DVASPECT_CONTENT;
    fmt.lindex = -1;
    fmt.tymed = TYMED_HGLOBAL;
    fmt.cfFormat = CF_HDROP;
    if (pDataObj->QueryGetData(&fmt) == S_OK) return true;
    if (s_cfShellIdList) {
        fmt.cfFormat = (CLIPFORMAT)s_cfShellIdList;
        if (pDataObj->QueryGetData(&fmt) == S_OK) return true;
    }
    return false;
}

class FenceDropTarget : public IDropTarget {
    LONG m_ref = 1;
    HWND m_hwnd = nullptr;
    bool m_over = false;
public:
    explicit FenceDropTarget(HWND hwnd) : m_hwnd(hwnd) {}

    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) {
        if (riid == IID_IUnknown || riid == IID_IDropTarget) {
            *ppv = static_cast<IDropTarget*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)()  { return InterlockedIncrement(&m_ref); }
    STDMETHOD_(ULONG, Release)() {
        LONG c = InterlockedDecrement(&m_ref);
        if (c == 0) delete this;
        return c;
    }

    STDMETHOD(DragEnter)(IDataObject* pDataObj, DWORD, POINTL, DWORD* pdwEffect) {
        m_over = HasShellDropFormat(pDataObj);
        auto* self = (FenceWindow*)GetWindowLongPtr(m_hwnd, GWLP_USERDATA);
        // Une zone normale ne déplace aucun fichier : COPY évite que l'Explorateur
        // supprime la source. Une zone mappée effectue, elle, un vrai MOVE.
        DWORD effect = self && self->IsMapped() ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        DWORD allowed = *pdwEffect;
        DWORD negotiated = m_over ? (allowed & effect) : DROPEFFECT_NONE;
        *pdwEffect = negotiated;
        m_over = negotiated != DROPEFFECT_NONE;
        if (self) self->SetDragOver(m_over);
        return S_OK;
    }
    STDMETHOD(DragOver)(DWORD, POINTL, DWORD* pdwEffect) {
        auto* self = (FenceWindow*)GetWindowLongPtr(m_hwnd, GWLP_USERDATA);
        DWORD effect = self && self->IsMapped() ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        DWORD allowed = *pdwEffect;
        DWORD negotiated = m_over ? (allowed & effect) : DROPEFFECT_NONE;
        *pdwEffect = negotiated;
        if (negotiated == DROPEFFECT_NONE) {
            m_over = false;
            if (self) self->SetDragOver(false);
        }
        return S_OK;
    }
    STDMETHOD(DragLeave)() {
        m_over = false;
        auto* self = (FenceWindow*)GetWindowLongPtr(m_hwnd, GWLP_USERDATA);
        if (self) self->SetDragOver(false);
        return S_OK;
    }
    STDMETHOD(Drop)(IDataObject* pDataObj, DWORD, POINTL pt, DWORD* pdwEffect) {
        m_over = false;
        s_lastDropHwnd = m_hwnd;
        s_lastDropAcceptedPaths.clear();
        auto* self = (FenceWindow*)GetWindowLongPtr(m_hwnd, GWLP_USERDATA);
        if (!self) { *pdwEffect = DROPEFFECT_NONE; return S_OK; }
        self->SetDragOver(false);
        const DWORD negotiated = *pdwEffect;
        const DWORD desiredEffect = self->IsMapped() ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        if ((negotiated & desiredEffect) == 0) {
            *pdwEffect = DROPEFFECT_NONE;
            return S_OK;
        }

        POINT dropPt = { pt.x, pt.y };
        ScreenToClient(m_hwnd, &dropPt);
        float dx = (float)dropPt.x, dy = (float)dropPt.y;

        std::wstring destFolder = self->SourceFolder();
        bool folderChanged = false;
        int attempted = 0;
        bool handled = false;
        auto movePath = [&](const std::wstring& path) {
            FolderMove result = MoveIntoFolder(path, destFolder);
            if (result != FolderMove::Rejected) folderChanged = true;
            if (result == FolderMove::Moved) s_lastDropAcceptedPaths.push_back(path);
        };

        // CF_HDROP first: Explorer and our own fences both hand over plain
        // filesystem paths. SHCreateShellItemArrayFromDataObject rejects a
        // CF_HDROP-only data object (DV_E_FORMATETC), so the PIDL path below
        // must not be the only one.
        STGMEDIUM med = {};
        FORMATETC fmt = { (CLIPFORMAT)CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL };
        if (SUCCEEDED(pDataObj->GetData(&fmt, &med))) {
            HDROP hdrop = (HDROP)med.hGlobal;
            UINT count = DragQueryFileW(hdrop, 0xFFFFFFFF, nullptr, 0);
            attempted = (int)count;
            for (UINT i = 0; i < count; i++) {
                std::wstring path = ReadDropPath(hdrop, i);
                if (path.empty()) continue;
                handled = true;
                if (!destFolder.empty()) {
                    movePath(path);
                    continue;
                }
                self->AddIcon(DisplayLabelForPath(path), path, dx, dy);
                s_lastDropAcceptedPaths.push_back(path);
            }
            ReleaseStgMedium(&med);
        }

        if (!handled) {
            attempted = 0;
            s_lastDropAcceptedPaths.clear();
            // Shell namespace objects (Ce PC, Corbeille) travel as PIDLs only.
            CComPtr<IShellItemArray> items;
            if (FAILED(SHCreateShellItemArrayFromDataObject(pDataObj, IID_PPV_ARGS(&items))) || !items) {
                *pdwEffect = DROPEFFECT_NONE;
                return S_OK;
            }

            DWORD count = 0;
            items->GetCount(&count);
            attempted = (int)count;
            for (DWORD i = 0; i < count; i++) {
                CComPtr<IShellItem> item;
                if (FAILED(items->GetItemAt(i, &item)) || !item) continue;

                LPWSTR pwszPath = nullptr;
                if (FAILED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &pwszPath)) || !pwszPath)
                    continue;
                std::wstring parsePath(pwszPath);
                CoTaskMemFree(pwszPath);

                LPWSTR pwszName = nullptr;
                std::wstring displayName;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &pwszName)) && pwszName) {
                    displayName = pwszName;
                    CoTaskMemFree(pwszName);
                }
                if (displayName.empty()) displayName = parsePath;

                if (!destFolder.empty()) {
                    movePath(parsePath);
                    continue;
                }
                self->AddIcon(displayName, parsePath, dx, dy);
                s_lastDropAcceptedPaths.push_back(parsePath);
            }
        }
        if (folderChanged) {
            self->RefreshFromSource();
            InvalidateUndoHistory();
        }

        // Un drop partiel est signalé NONE aux sources externes pour qu'elles
        // ne suppriment pas les originaux restants. Notre propre source utilise
        // la liste acceptée ci-dessus et retire uniquement les succès.
        bool complete = attempted == (int)s_lastDropAcceptedPaths.size();
        *pdwEffect = !s_lastDropAcceptedPaths.empty() && complete
                   ? desiredEffect : DROPEFFECT_NONE;
        return S_OK;
    }
};

// Minimal drop source: the shell owns the drag loop, we only decide when it
// ends (Escape cancels, left-button release drops).
class FenceDropSource : public IDropSource {
    LONG m_ref = 1;
public:
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) {
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *ppv = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)() { return InterlockedIncrement(&m_ref); }
    STDMETHOD_(ULONG, Release)() {
        LONG c = InterlockedDecrement(&m_ref);
        if (c == 0) delete this;
        return c;
    }
    STDMETHOD(QueryContinueDrag)(BOOL escape, DWORD keys) {
        if (escape) return DRAGDROP_S_CANCEL;
        if (!(keys & MK_LBUTTON)) return DRAGDROP_S_DROP;
        return S_OK;
    }
    STDMETHOD(GiveFeedback)(DWORD) { return DRAGDROP_S_USEDEFAULTCURSORS; }
};

// CF_HDROP data object for the dragged paths: our own drop target and the
// shell (Explorer / desktop) both accept that format.
class FenceDataObject : public IDataObject {
    LONG m_ref = 1;
    HGLOBAL m_hdrop = nullptr;
    FORMATETC m_fmt = {};
public:
    explicit FenceDataObject(const std::vector<std::wstring>& paths) {
        size_t bytes = sizeof(DROPFILES);
        for (const auto& p : paths) bytes += (p.size() + 2) * sizeof(wchar_t);
        m_hdrop = GlobalAlloc(GHND, bytes);
        if (!m_hdrop) return;
        auto* df = (DROPFILES*)GlobalLock(m_hdrop);
        if (!df) { GlobalFree(m_hdrop); m_hdrop = nullptr; return; }
        df->pFiles = sizeof(DROPFILES);
        df->fWide = TRUE;
        wchar_t* out = (wchar_t*)((BYTE*)df + sizeof(DROPFILES));
        for (const auto& p : paths) {
            memcpy(out, p.c_str(), p.size() * sizeof(wchar_t));
            out += p.size();
            *out++ = L'\0';
        }
        *out = L'\0';
        GlobalUnlock(m_hdrop);
        m_fmt.cfFormat = CF_HDROP;
        m_fmt.dwAspect = DVASPECT_CONTENT;
        m_fmt.lindex = -1;
        m_fmt.tymed = TYMED_HGLOBAL;
    }
    ~FenceDataObject() { if (m_hdrop) GlobalFree(m_hdrop); }

    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) {
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *ppv = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHOD_(ULONG, AddRef)() { return InterlockedIncrement(&m_ref); }
    STDMETHOD_(ULONG, Release)() {
        LONG c = InterlockedDecrement(&m_ref);
        if (c == 0) delete this;
        return c;
    }
    STDMETHOD(GetData)(FORMATETC* fmt, STGMEDIUM* med) {
        if (!fmt || !med) return E_INVALIDARG;
        if (!m_hdrop || fmt->cfFormat != CF_HDROP || !(fmt->tymed & TYMED_HGLOBAL))
            return DV_E_FORMATETC;
        SIZE_T size = GlobalSize(m_hdrop);
        HGLOBAL copy = GlobalAlloc(GMEM_MOVEABLE, size);
        if (!copy) return E_OUTOFMEMORY;
        void* src = GlobalLock(m_hdrop);
        void* dst = GlobalLock(copy);
        if (!src || !dst) {
            if (dst) GlobalUnlock(copy);
            if (src) GlobalUnlock(m_hdrop);
            GlobalFree(copy);
            return E_OUTOFMEMORY;
        }
        memcpy(dst, src, size);
        GlobalUnlock(dst);
        GlobalUnlock(src);
        med->tymed = TYMED_HGLOBAL;
        med->hGlobal = copy;
        med->pUnkForRelease = nullptr;
        return S_OK;
    }
    STDMETHOD(GetDataHere)(FORMATETC*, STGMEDIUM*) { return E_NOTIMPL; }
    STDMETHOD(QueryGetData)(FORMATETC* fmt) {
        if (!fmt) return E_INVALIDARG;
        if (!m_hdrop || fmt->cfFormat != CF_HDROP ||
            fmt->dwAspect != DVASPECT_CONTENT || !(fmt->tymed & TYMED_HGLOBAL))
            return DV_E_FORMATETC;
        return S_OK;
    }
    STDMETHOD(GetCanonicalFormatEtc)(FORMATETC*, FORMATETC* out) {
        if (out) out->ptd = nullptr;
        return E_NOTIMPL;
    }
    STDMETHOD(SetData)(FORMATETC*, STGMEDIUM*, BOOL) { return E_NOTIMPL; }
    STDMETHOD(EnumFormatEtc)(DWORD dir, IEnumFORMATETC** out) {
        if (!out) return E_INVALIDARG;
        *out = nullptr;
        if (dir != DATADIR_GET) return E_NOTIMPL;
        return SHCreateStdEnumFmtEtc(1, &m_fmt, out);
    }
    STDMETHOD(DAdvise)(FORMATETC*, DWORD, IAdviseSink*, DWORD*) { return OLE_E_ADVISENOTSUPPORTED; }
    STDMETHOD(DUnadvise)(DWORD) { return OLE_E_ADVISENOTSUPPORTED; }
    STDMETHOD(EnumDAdvise)(IEnumSTATDATA**) { return OLE_E_ADVISENOTSUPPORTED; }
};

FenceWindow::FenceWindow(const FenceData& data)
    : m_title(data.title), m_id(data.id), m_x(data.x), m_y(data.y),
      m_autoSort(data.autoSort), m_autoHeight(data.autoHeight)
{
    s_liveFences.push_back(this);
    m_render = std::make_unique<RenderContext>(data.w, data.h);

    // Fences live *inside* the desktop window tree (see DesktopHost). That
    // is what makes Win+D leave them alone: the shell's "show desktop" sweep
    // only minimizes foreign top-level windows, never the desktop's own
    // children. If the desktop is not up yet (no explorer), fall back to a
    // plain popup; the owner window re-creates us when explorer (re)starts.
    HWND host = DesktopHost();
    POINT pos{ data.x, data.y };
    if (host) ScreenToClient(host, &pos);   // child coords are parent-relative

    DPI_AWARENESS_CONTEXT prevCtx = AdoptHostAwareness(host);
    m_hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOOLWINDOW,
        ClassName(), data.title.c_str(), host ? WS_CHILD : WS_POPUP,
        pos.x, pos.y, data.w, data.h,
        host, nullptr, GetModuleHandle(nullptr), this);
    RestoreAwareness(prevCtx);

    if (!m_hwnd) return;   // no usable desktop / unexpected failure
    SetWindowLongPtr(m_hwnd, GWLP_USERDATA, (LONG_PTR)this);
    if (host)
        SetWindowPos(m_hwnd, HWND_TOP, 0, 0, 0, 0,   // above the desktop icons
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (!s_cfShellIdList)
        s_cfShellIdList = (UINT)RegisterClipboardFormatW(CFSTR_SHELLIDLIST);
    auto* dt = new FenceDropTarget(m_hwnd);
    if (SUCCEEDED(RegisterDragDrop(m_hwnd, dt)))
        dt->Release();
    else {
        delete dt;
        DragAcceptFiles(m_hwnd, TRUE);   // fallback: filesystem paths only
    }
    ShowWindow(m_hwnd, SW_SHOW);
    Redraw();
    CaptureBackdrop();   // initial frosted-glass snapshot
}

FenceWindow::~FenceWindow() {
    auto self = std::find(s_liveFences.begin(), s_liveFences.end(), this);
    if (self != s_liveFences.end()) s_liveFences.erase(self);
    // If the settings panel is open for this fence, tear it down first so it
    // never keeps referencing a fence that is going away.
    SettingsPanel::CloseActiveFor(this);
    StopSourceWatch();
    // When explorer restarts, the desktop tree takes our child window down
    // with it — by the time we run, the HWND is already dead.
    if (!m_hwnd || !IsWindow(m_hwnd)) return;
    // Un HWND recyclé peut appartenir à une nouvelle zone : ne jamais détruire
    // la fenêtre d'un autre objet lors de la destruction d'un ancien état.
    if (GetWindowLongPtr(m_hwnd, GWLP_USERDATA) != (LONG_PTR)this) return;
    if (m_cursorTimer) KillTimer(m_hwnd, 1);
    RevokeDragDrop(m_hwnd);       // no-op if RegisterDragDrop failed
    DragAcceptFiles(m_hwnd, FALSE); // no-op if DragAcceptFiles was never called
    DestroyWindow(m_hwnd);
}

void FenceWindow::Show() { m_appHidden = false; ShowWindow(m_hwnd, SW_SHOW); Redraw(); }
void FenceWindow::Hide() { m_appHidden = true;  ShowWindow(m_hwnd, SW_HIDE); }

void FenceWindow::Redraw() {
    ClampListScroll();
    std::wstring displayTitle = m_renaming ? m_renameBuf : m_title;
    // The marquee band only exists once the gesture passes the click
    // threshold — a plain click must not flash it.
    RECT marq = {};
    bool showMarq = m_marquee && m_marqueeMoved;
    if (showMarq) marq = MarqueeRect();
    m_render->BeginDraw();
    // Explorer-style states: hover plate, selection plates, the translucent
    // "lifted" look for the whole dragged selection (only once the drag has
    // actually moved), and the rubber band while one is live.
    FenceViewState view;
    view.filter     = SearchActive() ? &m_filterIdx : nullptr;
    view.searchText = IsMapped() ? &m_searchText : nullptr;
    view.caretOn    = m_searchFocused && m_cursorVisible;
    view.loading    = m_loading;
    view.titleSelectAll = m_renaming && m_titleRenameSelectAll;
    view.titleCaret = (m_renaming && m_cursorVisible && !m_titleRenameSelectAll)
        ? (int)m_titleRenameCaret : -1;
    std::wstring iconRenameDisplay;
    if (m_renameIcon >= 0) {
        iconRenameDisplay = m_iconRenameBuf + m_iconRenameExt;
        view.renameIcon = m_renameIcon;
        view.iconRenameText = &iconRenameDisplay;
        view.renameCaret = m_iconRenameCaret;
        view.renameAnchor = m_iconRenameAnchor;
        view.renameCaretVisible = m_cursorVisible;
    }
    m_render->DrawFence(displayTitle, m_icons, m_renaming, m_dragOver, m_collapsed,
                        m_collapsed ? -1 : m_hoverIcon,
                        &m_selectedPaths,
                        m_dragMoved && m_dragIcon >= 0,
                        showMarq ? &marq : nullptr,
                        m_chevronHover, m_chevronDown,
                        m_listScroll, &view);
    m_render->EndDraw();
    m_render->Present(m_hwnd, m_x, m_y);
}

void FenceWindow::SetIcons(const std::vector<IconEntry>& entries) {
    m_icons = entries;
    m_render->RetainFileIcons(m_icons);
    PruneSelectionToIcons();
    // The visibility bitmap is indexed by icon index: keep it sized with the
    // list or hit-testing would read past its end.
    if (SearchActive()) RebuildFilter();
    ApplyAutoHeight();
    Redraw();
}

void FenceWindow::AddIcon(const std::wstring& name, const std::wstring& path,
                          float atX, float atY) {
    // Snap onto the icon grid: the drop point picks the nearest cell, and a
    // taken cell defers to the nearest free one. Dropping a whole file
    // selection therefore fills cells around the drop point instead of
    // stacking every icon on top of the others.
    IconGrid g = GetIconGrid();
    int c = (int)floorf((atX - g.x0) / g.cw);
    int r = (int)floorf((atY - g.y0) / g.ch);
    c = (std::min)((std::max)(c, 0), g.cols - 1);
    r = (std::min)((std::max)(r, 0), g.rows - 1);
    int cell = r * g.cols + c;

    // The same file already lives in this fence: move its icon to the drop
    // cell (pushing the occupant aside) instead of adding a duplicate.
    // Paths are case-insensitive on Windows.
    for (int i = 0; i < (int)m_icons.size(); i++) {
        if (lstrcmpiW(m_icons[i].path.c_str(), path.c_str()) == 0) {
            PushOccupantOf(cell, { i });
            PlaceIconAt(m_icons[i], cell);
            if (m_autoSort) { SortIconsByName(); return; }
            Redraw();
            Config::MarkDirty();
            return;
        }
    }

    IconEntry e;
    e.name = name;
    e.path = path;
    PlaceIconAt(e, FindFreeCell(cell, OccupiedCells({})));
    m_icons.push_back(std::move(e));
    ApplyAutoHeight();
    // Keep the search filter's index bitmap in step with the new entry.
    if (m_autoSort) { SortIconsByName(); return; }
    if (SearchActive()) RebuildFilter();
    Redraw();
    Config::MarkDirty();
}

int FenceWindow::HitTestIcon(int mx, int my) const {
    IconGrid g = GetIconGrid();
    float adjY = (float)my;
    if (m_render->Appearance().displayMode == 1 && my >= (int)ContentTop())
        adjY += m_listScroll;
    // Topmost icon wins → iterate in reverse draw order
    for (int i = (int)m_icons.size() - 1; i >= 0; i--) {
        if (SearchActive() && (i >= (int)m_filterBits.size() || !m_filterBits[i])) continue;
        if ((float)mx >= m_icons[i].x && (float)mx < m_icons[i].x + g.cw &&
            adjY >= m_icons[i].y && adjY < m_icons[i].y + g.ch)
            return i;
    }
    return -1;
}

// Path-keyed membership: the bring-to-front reorder a drag performs must
// not drop the selection, so no selection state may hang off indexes.
static bool ContainsPath(const std::vector<std::wstring>& paths,
                         const std::wstring& path) {
    return std::find_if(paths.begin(), paths.end(), [&](const std::wstring& p) {
        return lstrcmpiW(p.c_str(), path.c_str()) == 0;
    }) != paths.end();
}

bool FenceWindow::IsPathSelected(const std::wstring& path) const {
    return ContainsPath(m_selectedPaths, path);
}

void FenceWindow::ClearSelection() { m_selectedPaths.clear(); }

void FenceWindow::ClaimSelection() {
    for (FenceWindow* f : s_liveFences) {
        if (f == this || f->m_selectedPaths.empty()) continue;
        f->m_selectedPaths.clear();
        f->m_selAnchorPath.clear();
        f->Redraw();
    }
}

void FenceWindow::SelectOnly(int idx) {
    m_selectedPaths.clear();
    if (idx >= 0 && idx < (int)m_icons.size())
        m_selectedPaths.push_back(m_icons[idx].path);
}

void FenceWindow::PruneSelectionToIcons(bool visibleOnly) {
    auto present = [this, visibleOnly](const std::wstring& path) {
        for (int i = 0; i < (int)m_icons.size(); i++)
            if (lstrcmpiW(m_icons[i].path.c_str(), path.c_str()) == 0)
                return !visibleOnly || IconVisible(i);
        return false;
    };
    m_selectedPaths.erase(
        std::remove_if(m_selectedPaths.begin(), m_selectedPaths.end(),
                       [&](const std::wstring& p) { return !present(p); }),
        m_selectedPaths.end());
    if (!m_selAnchorPath.empty() && !present(m_selAnchorPath))
        m_selAnchorPath.clear();
    // Toute réorganisation peut avoir déplacé l'index survolé.
    m_hoverIcon = -1;
}

void FenceWindow::SelectVisibleRange(int anchorIdx, int targetIdx) {
    if (!IconVisible(targetIdx)) return;
    if (!IconVisible(anchorIdx)) {
        SelectOnly(targetIdx);
        m_selAnchorPath = m_icons[targetIdx].path;
        return;
    }
    int a = CellOf(m_icons[anchorIdx]);
    int b = CellOf(m_icons[targetIdx]);
    if (a > b) std::swap(a, b);
    m_selectedPaths.clear();
    for (int i = 0; i < (int)m_icons.size(); i++) {
        if (!IconVisible(i)) continue;
        int c = CellOf(m_icons[i]);
        if (c >= a && c <= b) m_selectedPaths.push_back(m_icons[i].path);
    }
}

int FenceWindow::SelectedIndex() const {
    for (int i = 0; i < (int)m_icons.size(); i++)
        if (IsPathSelected(m_icons[i].path)) return i;
    return -1;
}

void FenceWindow::BringSelectedToFront() {
    // Selected icons draw above the rest (draw order = vector order). The
    // relative order inside each group is kept, and selection is path-keyed,
    // so callers must re-locate any index they still hold.
    if (m_selectedPaths.empty()) return;
    std::vector<IconEntry> rest, sel;
    rest.reserve(m_icons.size());
    sel.reserve(m_selectedPaths.size());
    for (auto& e : m_icons) {
        if (IsPathSelected(e.path)) sel.push_back(std::move(e));
        else                        rest.push_back(std::move(e));
    }
    m_icons.clear();
    for (auto& e : rest) m_icons.push_back(std::move(e));
    for (auto& e : sel)  m_icons.push_back(std::move(e));
    if (SearchActive()) RebuildFilter();
}

bool FenceWindow::IconVisible(int idx) const {
    if (idx < 0 || idx >= (int)m_icons.size()) return false;
    return !SearchActive() ||
           (idx < (int)m_filterBits.size() && m_filterBits[idx]);
}

int FenceWindow::NeighborIcon(int from, int dx, int dy) const {
    if (from < 0 || from >= (int)m_icons.size() || (!dx && !dy)) return -1;
    IconGrid g = GetIconGrid();
    int cell = CellOf(m_icons[from]);
    int fc = cell % g.cols, fr = cell / g.cols;
    int best = -1;
    long bestScore = 0x7FFFFFFF;
    for (int i = 0; i < (int)m_icons.size(); i++) {
        if (i == from || !IconVisible(i)) continue;
        int c = CellOf(m_icons[i]);
        int dc = c % g.cols - fc, dr = c / g.cols - fr;
        if (dx && dc * dx <= 0) continue;   // must progress in x
        if (dy && dr * dy <= 0) continue;   // must progress in y
        // Cross-axis distance dominates: stay on the current row/column as
        // long as one exists, then fall back to the nearest other line.
        long along  = dx ? abs(dc) : abs(dr);
        long across = dx ? abs(dr) : abs(dc);
        long score = across * 10000 + along;
        if (score < bestScore) { bestScore = score; best = i; }
    }
    return best;
}

void FenceWindow::ScrollIconIntoView(int idx) {
    if (idx < 0 || idx >= (int)m_icons.size()) return;
    const auto& app = m_render->Appearance();
    if (app.displayMode != 1) return;
    float rowH = app.iconSize * 2.6f;
    float contentH = (float)m_render->Height() - ContentTop();
    // Le défilement est relatif au corps de la zone, pas à son coin supérieur.
    float rowTop = m_icons[idx].y - ContentTop();
    if (rowTop < m_listScroll)
        m_listScroll = rowTop;
    else if (rowTop + rowH > m_listScroll + contentH)
        m_listScroll = rowTop + rowH - contentH;
    ClampListScroll();
}

void FenceWindow::NavigateIcons(int vk, bool extend) {
    if (m_icons.empty()) return;
    bool listMode = m_render->Appearance().displayMode == 1;

    // Visible icons in reading order (row-major on the grid, top-to-bottom
    // in the list). The vector order is NOT the visual order: a click moves
    // the pressed icon to the end so it draws on top, so navigation must key
    // off positions.
    std::vector<int> order;
    order.reserve(m_icons.size());
    for (int i = 0; i < (int)m_icons.size(); i++)
        if (IconVisible(i)) order.push_back(i);
    if (order.empty()) return;
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
        return CellOf(m_icons[a]) < CellOf(m_icons[b]);
    });

    int from = SelectedIndex();
    if (from < 0) from = m_hoverIcon;
    auto it = std::find(order.begin(), order.end(), from);
    int pos = it == order.end() ? 0 : (int)(it - order.begin());
    int target = -1;

    if (vk == VK_HOME) {
        target = order.front();
    } else if (vk == VK_END) {
        target = order.back();
    } else if (it == order.end()) {
        target = order.front();          // nothing current yet: enter the list
    } else if (listMode) {
        float rowH = m_render->Appearance().iconSize * 2.6f;
        int page = (std::max)(1, (int)(((float)m_render->Height() - ContentTop()) / rowH));
        int step = (vk == VK_DOWN || vk == VK_RIGHT) ? 1
                 : (vk == VK_UP || vk == VK_LEFT) ? -1
                 : (vk == VK_NEXT) ? page : (vk == VK_PRIOR) ? -page : 0;
        pos = (std::max)(0, (std::min)(pos + step, (int)order.size() - 1));
        target = order[pos];
    } else if (vk == VK_LEFT || vk == VK_RIGHT) {
        // Horizontal flow follows reading order, like Explorer's list view.
        pos = (std::max)(0, (std::min)(pos + (vk == VK_RIGHT ? 1 : -1),
                                      (int)order.size() - 1));
        target = order[pos];
    } else {
        target = NeighborIcon(from, 0, vk == VK_UP ? -1 : 1);
    }
    if (target < 0) return;

    if (extend && !m_selAnchorPath.empty()) {
        int ai = -1;
        for (int i = 0; i < (int)m_icons.size(); i++)
            if (lstrcmpiW(m_icons[i].path.c_str(), m_selAnchorPath.c_str()) == 0) { ai = i; break; }
        SelectVisibleRange(ai, target);
    } else {
        SelectOnly(target);
        m_selAnchorPath = m_icons[target].path;
    }
    ClaimSelection();
    ScrollIconIntoView(target);
    Redraw();
}

void FenceWindow::OpenSelection() {
    std::vector<std::wstring> paths;
    for (const auto& e : m_icons)
        if (IsPathSelected(e.path)) paths.push_back(e.path);
    if (paths.empty() && m_hoverIcon >= 0 && m_hoverIcon < (int)m_icons.size())
        paths.push_back(m_icons[m_hoverIcon].path);
    NestedOperationGuard nestedGuard;
    for (const auto& p : paths) OpenIcon(p);
}

static bool IsMissingSourceError(DWORD error) {
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

static bool HasMissingShortcutTarget(const std::wstring& path) {
    if (_wcsicmp(PathFindExtensionW(path.c_str()), L".lnk") != 0) return false;
    CComPtr<IShellLinkW> link;
    if (FAILED(link.CoCreateInstance(CLSID_ShellLink))) return false;
    CComQIPtr<IPersistFile> file(link);
    if (!file || FAILED(file->Load(path.c_str(), STGM_READ))) return false;
    wchar_t target[MAX_PATH] = {};
    if (link->GetPath(target, _countof(target), nullptr, 0) != S_OK ||
        !target[0] || PathIsRelativeW(target))
        return false;
    return GetFileAttributesW(target) == INVALID_FILE_ATTRIBUTES && IsMissingSourceError(GetLastError());
}

static bool ConfirmLocateSource(HWND owner, const std::wstring& name, const std::wstring& path) {
    const std::wstring detail = name + L"\n\n" + path +
        L"\n\nChoisissez le raccourci ou le programme à utiliser à la place.";
    const TASKDIALOG_BUTTON locate{IDYES, L"Localiser…"};
    TASKDIALOGCONFIG dialog{sizeof(dialog)};
    dialog.hwndParent = owner;
    dialog.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    dialog.nDefaultButton = IDCANCEL;
    dialog.pszWindowTitle = L"openFences";
    dialog.pszMainInstruction = L"Source introuvable";
    dialog.pszMainIcon = TD_WARNING_ICON;
    dialog.pszContent = detail.c_str();
    dialog.cButtons = 1;
    dialog.pButtons = &locate;
    int button = IDCANCEL;
    if (SUCCEEDED(TaskDialogIndirect(&dialog, &button, nullptr, nullptr)))
        return button == IDYES;
    return MessageBoxW(owner, (detail + L"\n\nLocaliser la source ?").c_str(),
                       L"Source introuvable", MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) == IDYES;
}

static HRESULT PickIconSource(HWND owner, std::wstring& path) {
    CComPtr<IFileOpenDialog> dialog;
    HRESULT hr = dialog.CoCreateInstance(CLSID_FileOpenDialog);
    if (FAILED(hr)) return hr;
    // Conserver les arguments et le dossier de travail d'un raccourci choisi.
    FILEOPENDIALOGOPTIONS options = 0;
    hr = dialog->GetOptions(&options);
    if (SUCCEEDED(hr))
        hr = dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST |
                                FOS_FILEMUSTEXIST | FOS_NODEREFERENCELINKS | FOS_NOCHANGEDIR);
    if (FAILED(hr)) return hr;
    const COMDLG_FILTERSPEC types[] = {
        {L"Raccourcis et programmes", L"*.lnk;*.exe;*.url;*.appref-ms"},
        {L"Tous les fichiers", L"*.*"},
    };
    dialog->SetFileTypes(_countof(types), types);
    dialog->SetTitle(L"Localiser la source de l’entrée");
    hr = dialog->Show(owner);
    if (FAILED(hr)) return hr;
    CComPtr<IShellItem> item;
    hr = dialog->GetResult(&item);
    if (FAILED(hr)) return hr;
    CComHeapPtr<wchar_t> selected;
    hr = item->GetDisplayName(SIGDN_FILESYSPATH, &selected);
    if (SUCCEEDED(hr) && selected.m_pData) path = selected.m_pData;
    return hr;
}

bool FenceWindow::ReplaceIconSource(const std::wstring& oldPath, const std::wstring& newPath) {
    if (IsMapped() || newPath.empty()) return false;
    auto old = std::find_if(m_icons.begin(), m_icons.end(), [&](const IconEntry& icon) {
        return lstrcmpiW(icon.path.c_str(), oldPath.c_str()) == 0;
    });
    if (old == m_icons.end()) return false;
    if (lstrcmpiW(oldPath.c_str(), newPath.c_str()) == 0) return true;
    if (std::any_of(m_icons.begin(), m_icons.end(), [&](const IconEntry& icon) {
            return lstrcmpiW(icon.path.c_str(), newPath.c_str()) == 0;
        }))
        return false;

    WIN32_FILE_ATTRIBUTE_DATA attrs = {};
    if (!GetFileAttributesExW(newPath.c_str(), GetFileExInfoStandard, &attrs)) return false;
    auto undo = CaptureUndo({m_hwnd});
    old->path = newPath;
    old->isDir = (attrs.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    old->size = (static_cast<ULONGLONG>(attrs.nFileSizeHigh) << 32) | attrs.nFileSizeLow;
    old->lastWrite = attrs.ftLastWriteTime;
    old->ext = PathFindExtensionW(newPath.c_str());
    for (auto& path : m_selectedPaths)
        if (lstrcmpiW(path.c_str(), oldPath.c_str()) == 0) path = newPath;
    if (lstrcmpiW(m_selAnchorPath.c_str(), oldPath.c_str()) == 0) m_selAnchorPath = newPath;
    m_render->RetainFileIcons(m_icons);
    CommitUndo(L"Localiser la source", std::move(undo));
    Config::MarkDirty();
    Redraw();
    return true;
}

void FenceWindow::OpenIcon(std::wstring path) {
    if (path.empty() || !m_hwnd || !IsWindow(m_hwnd)) return;
    NestedOperationGuard nestedGuard;
    SHELLEXECUTEINFOW launch{sizeof(launch)};
    launch.fMask = SEE_MASK_FLAG_NO_UI;
    launch.hwnd = m_hwnd;
    launch.lpVerb = L"open";
    launch.lpFile = path.c_str();
    launch.nShow = SW_SHOW;
    if (ShellExecuteExW(&launch)) return;

    DWORD error = GetLastError();
    // Pour un .lnk dont la cible manque, le Shell peut renvoyer « annulé ».
    // Un refus UAC ou une cible virtuelle ne suffit pas à déclarer le lien cassé.
    const bool missing = IsMissingSourceError(error) ||
        (!IsMapped() && error == ERROR_CANCELLED && HasMissingShortcutTarget(path));
    if (!IsMapped() && missing) {
        auto entry = std::find_if(m_icons.begin(), m_icons.end(), [&](const IconEntry& icon) {
            return lstrcmpiW(icon.path.c_str(), path.c_str()) == 0;
        });
        if (entry == m_icons.end()) return;
        if (!ConfirmLocateSource(m_hwnd, entry->name, path) || !IsWindow(m_hwnd)) return;

        std::wstring replacement;
        HRESULT result = PickIconSource(m_hwnd, replacement);
        if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED) || !IsWindow(m_hwnd)) return;
        if (FAILED(result)) {
            MessageBoxW(m_hwnd, L"Impossible de sélectionner une source.", L"openFences", MB_OK | MB_ICONERROR);
        } else if (!ReplaceIconSource(path, replacement)) {
            MessageBoxW(m_hwnd, L"La source est inaccessible ou déjà utilisée dans cette zone.",
                        L"openFences", MB_OK | MB_ICONWARNING);
        }
        return;
    }

    if (error == ERROR_CANCELLED) return;
    wchar_t systemMessage[512] = {};
    FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                   error, 0, systemMessage, _countof(systemMessage), nullptr);
    std::wstring detail = L"Impossible d’ouvrir :\n" + path + L"\n\n" + systemMessage;
    MessageBoxW(m_hwnd, detail.c_str(), L"openFences", MB_OK | MB_ICONWARNING);
}

void FenceWindow::ClampIconPos(float& x, float& y) const {
    IconGrid g = GetIconGrid();
    float minX = kGridPad;
    float minY = ContentTop() + kGridPad;
    float maxX = (float)m_render->Width()  - g.cw - kGridPad;
    float maxY = (float)m_render->Height() - g.ch - kGridPad;
    // (max)(…, minX) keeps the clamp sane if the fence is smaller than a cell
    x = (std::min)((std::max)(x, minX), (std::max)(maxX, minX));
    y = (std::min)((std::max)(y, minY), (std::max)(maxY, minY));
}

// ── Icon grid ──

FenceWindow::IconGrid FenceWindow::GetIconGrid() const {
    const auto& app = m_render->Appearance();
    float W = (float)m_render->Width(), H = (float)m_render->Height();
    float ct = ContentTop();
    IconGrid g;
    if (app.displayMode == 1) {   // list mode: single column, compact rows
        g.cw = W - 2 * kGridPad;
        g.ch = app.iconSize * 2.6f;  // one line of text + small icon + padding
        g.x0 = kGridPad;
        g.y0 = ct + kGridPad;
        g.cols = 1;
        int visRows = (std::max)(1, (int)((H - kGridPad - g.y0) / g.ch));
        g.rows = (std::max)(visRows, VisibleCount());
    } else {
        g.cw = app.cellW; g.ch = app.cellH;
        g.x0 = kGridPad;
        g.y0 = ct + kGridPad;
        g.cols = (std::max)(1, (int)((W - 2 * kGridPad) / g.cw));
        g.rows = (std::max)(1, (int)((H - kGridPad - g.y0) / g.ch));
    }
    return g;
}

int FenceWindow::CellOf(const IconEntry& e) const {
    IconGrid g = GetIconGrid();
    // Map the icon's *center* so a half-cell offset still rounds to the cell
    // the icon visually belongs to.
    int c = (int)floorf((e.x + g.cw * 0.5f - g.x0) / g.cw);
    int r = (int)floorf((e.y + g.ch * 0.5f - g.y0) / g.ch);
    c = (std::min)((std::max)(c, 0), g.cols - 1);
    r = (std::min)((std::max)(r, 0), g.rows - 1);
    return r * g.cols + c;
}

void FenceWindow::PlaceIconAt(IconEntry& e, int cell) const {
    IconGrid g = GetIconGrid();
    int c = cell % g.cols, r = cell / g.cols;
    // Whole-pixel positions: fractional offsets force bilinear resampling
    // and make the glyph look blurry.
    e.x = floorf(g.x0 + c * g.cw + 0.5f);
    e.y = floorf(g.y0 + r * g.ch + 0.5f);
}

std::vector<int> FenceWindow::OccupiedCells(const std::vector<int>& excludes) const {
    std::vector<int> occ;
    occ.reserve(m_icons.size());
    for (int i = 0; i < (int)m_icons.size(); i++)
        if (std::find(excludes.begin(), excludes.end(), i) == excludes.end())
            occ.push_back(CellOf(m_icons[i]));
    return occ;
}

int FenceWindow::FindFreeCell(int prefer, const std::vector<int>& occupied) const {
    IconGrid g = GetIconGrid();
    auto taken = [&](int idx) {
        return std::find(occupied.begin(), occupied.end(), idx) != occupied.end();
    };
    if (!taken(prefer)) return prefer;
    // Walk Chebyshev rings around the preferred cell, columns first so a
    // crowded drop fills downward, then to the right — desktop-like.
    int pc = prefer % g.cols, pr = prefer / g.cols;
    auto dist = [](int a, int b) { int d = a - b; return d < 0 ? -d : d; };
    for (int d = 1, maxD = (std::max)(g.cols, g.rows); d <= maxD; d++) {
        for (int c = pc - d; c <= pc + d; c++) {
            for (int r = pr - d; r <= pr + d; r++) {
                if ((std::max)(dist(c, pc), dist(r, pr)) != d) continue;   // ring only
                if (c < 0 || c >= g.cols || r < 0 || r >= g.rows) continue;
                int idx = r * g.cols + c;
                if (!taken(idx)) return idx;
            }
        }
    }
    return prefer;   // fence completely full — overlap is unavoidable
}

int FenceWindow::FindPushCell(int prefer, const std::vector<int>& occupied, int dirX) const {
    IconGrid g = GetIconGrid();
    auto taken = [&](int idx) {
        return std::find(occupied.begin(), occupied.end(), idx) != occupied.end();
    };
    int pc = prefer % g.cols, pr = prefer / g.cols;
    int maxD = (std::max)(g.cols, g.rows);
    // Scan one row outward from pc: the drag-direction side first, then the
    // other side, nearest cells first — pushed icons slide along the row.
    auto scanRow = [&](int r) -> int {
        if (r < 0 || r >= g.rows) return -1;
        for (int dc = 0; dc <= maxD; dc++) {
            int passes = (dc == 0) ? 1 : 2;
            for (int pass = 0; pass < passes; pass++) {
                int side;
                if (dc == 0)       side = 0;
                else if (pass == 0) side = (dirX < 0) ? -1 : 1;
                else                side = (dirX < 0) ? 1 : -1;
                int c = pc + side * dc;
                if (c < 0 || c >= g.cols) continue;
                int idx = r * g.cols + c;
                if (!taken(idx)) return idx;
            }
        }
        return -1;
    };
    // Same row first; only a completely full row spills, downward before up.
    for (int dr = 0; dr <= maxD; dr++) {
        if (dr == 0) {
            int f = scanRow(pr);
            if (f >= 0) return f;
        } else {
            int f = scanRow(pr + dr);
            if (f >= 0) return f;
            f = scanRow(pr - dr);
            if (f >= 0) return f;
        }
    }
    return prefer;   // fence completely full — overlap unavoidable
}

void FenceWindow::SaveGridLayout() {
    m_gridH = (int)m_render->Height();
    m_gridPositions.clear();
    m_gridPositions.reserve(m_icons.size());
    for (const auto& ic : m_icons)
        m_gridPositions.push_back({ic.x, ic.y});
}

void FenceWindow::RestoreGridLayout() {
    if (SearchActive() || m_gridPositions.size() != m_icons.size()) return;
    for (size_t i = 0; i < m_icons.size(); i++) {
        m_icons[i].x = m_gridPositions[i].first;
        m_icons[i].y = m_gridPositions[i].second;
    }
    if (m_gridH > 0) {
        int th = (int)(m_render->Appearance().titleH + 0.5f);
        int minH = th + (int)(40.0f * DpiScale() + 0.5f);
        int h = (std::max)(m_gridH, minH);
        int w = (int)m_render->Width();
        SetWindowPos(m_hwnd, nullptr, 0, 0, w, h,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

float FenceWindow::ListMaxScroll() const {
    const auto& app = m_render->Appearance();
    if (app.displayMode != 1 || m_icons.empty()) return 0;
    float rowH = app.iconSize * 2.6f;
    float totalH = (float)VisibleCount() * rowH;
    float contentH = (float)m_render->Height() - ContentTop();
    return (std::max)(0.0f, totalH - contentH);
}

void FenceWindow::ClampListScroll() {
    float maxS = ListMaxScroll();
    if (m_listScroll > maxS) m_listScroll = maxS;
    if (m_listScroll < 0) m_listScroll = 0;
}

void FenceWindow::ApplyAutoHeight() {
    if (!m_autoHeight || !m_hwnd || m_collapsed || m_autoHeightBusy) return;
    const auto& app = m_render->Appearance();
    int w   = (int)m_render->Width();
    int ct  = (int)(ContentTop() + 0.5f);
    int pad = (int)(kGridPad + 0.5f);

    // Content height for the CURRENT width: the filter is deliberately not
    // applied so the window does not jump while the user types a search.
    int contentH = 0;
    if (app.displayMode == 1) {
        contentH = (int)(m_icons.size() * app.iconSize * 2.6f + 0.5f);
    } else {
        int cols = (std::max)(1, (int)((w - 2 * kGridPad) / app.cellW));
        int rows = (int)((m_icons.size() + (size_t)cols - 1) / (size_t)cols);
        contentH = (int)(rows * app.cellH + 0.5f);
    }

    int th   = (int)(app.titleH + 0.5f);
    int minH = th + (int)(40.0f * DpiScale() + 0.5f);
    int neededH = (std::max)(ct + 2 * pad + contentH, minH);

    // Never grow past the monitor's work area (or off its bottom edge): a
    // folder with hundreds of files must stay reachable.
    HMONITOR mon = MonitorFromWindow(m_hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (GetMonitorInfoW(mon, &mi)) {
        int maxH = mi.rcWork.bottom - mi.rcWork.top - (int)(24.0f * DpiScale() + 0.5f);
        if (m_y > mi.rcWork.top && m_y < mi.rcWork.bottom)
            maxH = (std::min)(maxH, (int)(mi.rcWork.bottom - m_y));
        neededH = (std::min)(neededH, (std::max)(maxH, minH));
    }

    if (neededH == (int)m_render->Height()) return;
    m_autoHeightBusy = true;
    SetWindowPos(m_hwnd, nullptr, 0, 0, w, neededH,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    m_autoHeightBusy = false;
}

void FenceWindow::RelayoutIcons() {
    if (m_collapsed) return;
    if (SearchActive()) { RelayoutFiltered(); return; }
    if (m_render->Appearance().displayMode == 1 && !m_icons.empty()) {
        // En liste, préserver la ligne la plus proche sans balayer des carrés
        // autour de chaque icône. À distance égale, garder la ligne supérieure.
        std::set<int> freeRows;
        const int rows = GetIconGrid().rows;
        for (int row = 0; row < rows; ++row)
            freeRows.insert(freeRows.end(), row);
        for (auto& ic : m_icons) {
            int preferred = CellOf(ic);
            auto row = freeRows.lower_bound(preferred);
            if (row != freeRows.begin()) {
                auto above = std::prev(row);
                if (row == freeRows.end() || preferred - *above <= *row - preferred)
                    row = above;
            }
            PlaceIconAt(ic, *row);
            freeRows.erase(row);
        }
    } else {
        std::vector<int> taken;
        taken.reserve(m_icons.size());
        for (auto& ic : m_icons) {
            int cell = FindFreeCell(CellOf(ic), taken);
            PlaceIconAt(ic, cell);
            taken.push_back(cell);
        }
    }
    ApplyAutoHeight();
    Redraw();
}

void FenceWindow::SyncDesktopIconSize(int physicalPx) {
    if (!m_hwnd || physicalPx <= 0) return;
    // Never fight a live gesture — the icon being dragged (or the whole
    // fence being moved/resized, or a marquee on the move) works in the
    // current metrics; catch up instead.
    if (m_dragIcon >= 0 || m_moving || m_resizeMask || m_marquee) return;
    if (!m_render->AdoptDesktopIconSize(physicalPx)) return;
    if (m_collapsed) {
        // The grid cannot be rebuilt while folded (height = title bar only).
        m_relayoutPending = true;
        return;
    }
    RelayoutIcons();   // re-seats every icon on the resized grid and redraws
}

void FenceWindow::PushOccupantOf(int cell, const std::vector<int>& excludes,
                                 int dirX) {
    for (int j = 0; j < (int)m_icons.size(); j++) {
        if (std::find(excludes.begin(), excludes.end(), j) != excludes.end())
            continue;
        if (CellOf(m_icons[j]) != cell) continue;
        // Occupancy excludes only the floating (dragged) group; the
        // occupant's own claim on `cell` keeps the search from sending it
        // right back. The cells the group lifted from count as free, so
        // pushes naturally flow into the gaps the drag leaves behind. dirX
        // steers the search along the row in the drag's direction.
        PlaceIconAt(m_icons[j], FindPushCell(cell, OccupiedCells(excludes), dirX));
        return;   // one occupant per cell
    }
}

void FenceWindow::PushGroupOut() {
    // Clear bystanders from every cell the dragged group currently covers.
    // Distinct cells only — members folded onto one cell during the drag
    // must not trigger the same sweep twice.
    std::vector<int> covered;
    covered.reserve(m_dragGroup.size());
    for (const auto& d : m_dragGroup) {
        if (d.idx < 0 || d.idx >= (int)m_icons.size()) continue;
        int c = CellOf(m_icons[d.idx]);
        if (std::find(covered.begin(), covered.end(), c) == covered.end())
            covered.push_back(c);
    }
    for (int c : covered) PushOccupantOf(c, m_dragExcludes, m_dragDirX);
}

void FenceWindow::SettleDragGroup() {
    if (m_dragIcon >= 0 && !m_dragGroup.empty()) {
        // Settle the pressed icon first, then the rest of the group in draw
        // order: each snaps to the nearest cell that is free of both the
        // bystanders and the already-settled members. Before the drag
        // threshold every member sits on its own cell, so this settles in
        // place — no visible change for a plain click.
        std::vector<int> order;
        order.reserve(m_dragGroup.size());
        for (const auto& d : m_dragGroup) if (d.idx == m_dragIcon) order.push_back(d.idx);
        for (const auto& d : m_dragGroup) if (d.idx != m_dragIcon) order.push_back(d.idx);
        std::vector<int> taken = OccupiedCells(m_dragExcludes);
        taken.reserve(taken.size() + order.size());
        for (int idx : order) {
            if (idx < 0 || idx >= (int)m_icons.size()) continue;
            int cell = FindFreeCell(CellOf(m_icons[idx]), taken);
            PlaceIconAt(m_icons[idx], cell);
            taken.push_back(cell);
        }
    }
    bool moved = m_dragMoved;
    if (m_dragMoved) Config::MarkDirty();   // icons changed cells
    m_dragIcon = -1;
    m_dragHoverCell = -1;
    m_dragDirX = 0;
    m_dragMoved = false;
    m_dragGroup.clear();
    m_dragExcludes.clear();
    // After the gesture state is fully cleared, re-sort if the user asked for
    // automatic ordering (the redraw below would otherwise paint a stale
    // lifted frame).
    if (moved) AutoSortIfEnabled();
    if (moved) CommitUndo(L"Déplacer", std::move(s_pendingDragUndo));
    s_pendingDragUndo.clear();
    Redraw();
    if (m_refreshPending) RefreshFromSource();
}

void FenceWindow::BeginShellDrag() {
    NestedOperationGuard nestedGuard;
    std::vector<std::wstring> paths;
    paths.reserve(m_dragGroup.size());
    for (const auto& d : m_dragGroup)
        if (d.idx >= 0 && d.idx < (int)m_icons.size())
            paths.push_back(m_icons[d.idx].path);
    if (paths.empty()) return;

    // One undo record covers the whole gesture: the source removal AND the
    // target fence's additions. A drop on a mapped fence moves real files,
    // which cannot be undone, so that case commits nothing.
    std::vector<HWND> all;
    all.reserve(s_liveFences.size());
    for (FenceWindow* f : s_liveFences)
        if (f->Hwnd()) all.push_back(f->Hwnd());
    auto undo = CaptureUndo(all);

    CComPtr<IDataObject> dataObj;
    dataObj.Attach(new FenceDataObject(paths));
    FenceDropSource* src = new FenceDropSource();
    DWORD effect = DROPEFFECT_NONE;
    s_lastDropHwnd = nullptr;
    s_lastDropAcceptedPaths.clear();
    s_pendingDragUndo.clear();   // the capture settle below is not its own step
    HRESULT hrDrag = DoDragDrop(dataObj, src,
                                DROPEFFECT_MOVE | DROPEFFECT_COPY, &effect);
    src->Release();

    // OLE took the mouse capture, so WM_CAPTURECHANGED already settled the
    // group; this is a no-op unless the drag loop never moved capture.
    SettleDragGroup();
    FenceWindow* target = FenceFromHwnd(s_lastDropHwnd);
    bool realFileOperation = false;
    if (target && target != this) {
        // Une cible openFences indique précisément les chemins acceptés, même
        // lorsque le drop n'était que partiel.
        if (!s_lastDropAcceptedPaths.empty()) {
            realFileOperation = target->IsMapped();
            RemoveIconsByPath(s_lastDropAcceptedPaths);
        }
    } else if (SUCCEEDED(hrDrag) && effect == DROPEFFECT_MOVE &&
               s_lastDropHwnd != m_hwnd) {
        // L'Explorateur a effectué le déplacement réel hors d'openFences.
        realFileOperation = true;
        RemoveIconsByPath(paths);
    }
    // Un instantané ne doit jamais prétendre annuler une opération fichier,
    // et les anciens records ne doivent pas ressusciter des chemins déplacés.
    if (realFileOperation) InvalidateUndoHistory();
    else CommitUndo(L"Déplacer", std::move(undo));
    s_lastDropAcceptedPaths.clear();
    s_lastDropHwnd = nullptr;
}

void FenceWindow::RemoveIconsByPath(const std::vector<std::wstring>& paths) {
    // A mapped fence's contents mirror its folder: the watcher refresh is the
    // only truth. For an unmapped fence the entries are the truth, so erase
    // them (and every selection/hover reference that pointed at them).
    if (IsMapped()) { RefreshFromSource(); return; }
    bool changed = false;
    for (const auto& p : paths) {
        for (int i = (int)m_icons.size() - 1; i >= 0; i--) {
            if (lstrcmpiW(m_icons[i].path.c_str(), p.c_str()) != 0) continue;
            auto& sel = m_selectedPaths;
            sel.erase(std::remove_if(sel.begin(), sel.end(),
                [&](const std::wstring& s) { return lstrcmpiW(s.c_str(), p.c_str()) == 0; }),
                sel.end());
            m_icons.erase(m_icons.begin() + i);
            changed = true;
        }
    }
    if (!changed) return;
    m_render->RetainFileIcons(m_icons);
    m_hoverIcon = -1;
    if (SearchActive()) RebuildFilter();
    ApplyAutoHeight();
    Redraw();
    Config::MarkDirty();
}

void FenceWindow::CopySelection(bool cut) {
    std::vector<ClipboardEntry> next;
    next.reserve(m_selectedPaths.size());
    for (const auto& e : m_icons) {
        if (!IsPathSelected(e.path)) continue;
        ClipboardEntry ce;
        ce.name = e.name; ce.path = e.path; ce.ext = e.ext;
        ce.size = e.size; ce.lastWrite = e.lastWrite; ce.isDir = e.isDir;
        next.push_back(std::move(ce));
    }
    if (next.empty()) return;   // an empty selection leaves the clipboard alone
    s_iconClipboard.entries = std::move(next);
    s_iconClipboard.cut = cut;
    s_iconClipboard.source = m_hwnd;
}

void FenceWindow::PasteClipboard() {
    if (s_iconClipboard.entries.empty()) return;
    std::vector<HWND> touched{ m_hwnd };
    if (s_iconClipboard.cut && s_iconClipboard.source &&
        s_iconClipboard.source != m_hwnd)
        touched.push_back(s_iconClipboard.source);
    auto undo = CaptureUndo(touched);
    std::wstring folder = SourceFolder();
    bool folderChanged = false;
    std::vector<std::wstring> pastedFromCut;
    for (const auto& ce : s_iconClipboard.entries) {
        if (!folder.empty()) {
            // Mapped fence: the folder listing is the truth, so the paste
            // must touch the real files - move for a cut, copy for a copy.
            if (s_iconClipboard.cut) {
                FolderMove result = MoveIntoFolder(ce.path, folder);
                if (result != FolderMove::Rejected) folderChanged = true;
                if (result == FolderMove::Moved) pastedFromCut.push_back(ce.path);
            } else if (CopyIntoFolder(ce.path, folder)) {
                folderChanged = true;
            }
            continue;
        }
        bool exists = false;
        for (const auto& e : m_icons)
            if (lstrcmpiW(e.path.c_str(), ce.path.c_str()) == 0) { exists = true; break; }
        if (exists) continue;   // one entry per file: never duplicate an icon
        AddIcon(ce.name, ce.path, (float)kGridPad, ContentTop() + kGridPad);
        pastedFromCut.push_back(ce.path);
    }
    if (folderChanged) RefreshFromSource();

    if (s_iconClipboard.cut) {
        HWND srcHwnd = s_iconClipboard.source;
        if (!pastedFromCut.empty() && srcHwnd && srcHwnd != m_hwnd && IsWindow(srcHwnd)) {
            auto* src = (FenceWindow*)GetWindowLongPtr(srcHwnd, GWLP_USERDATA);
            if (src) src->RemoveIconsByPath(pastedFromCut);
        }
        // Une collision n'oblige pas à couper de nouveau les entrées refusées.
        std::erase_if(s_iconClipboard.entries, [&](const ClipboardEntry& entry) {
            return ContainsPath(pastedFromCut, entry.path);
        });
        if (s_iconClipboard.entries.empty()) {
            s_iconClipboard.cut = false;
            s_iconClipboard.source = nullptr;
        }
    }
    if (folderChanged) InvalidateUndoHistory();
    else CommitUndo(L"Coller", std::move(undo));
}

static std::wstring NormalizePathSeparators(std::wstring path) {
    for (auto& ch : path) if (ch == L'/') ch = L'\\';
    // Retirer les slash finaux redondants sans jamais retirer celui d'une
    // racine de lecteur (C:\ ou \\?\C:\).
    while (path.size() > 3 && path.back() == L'\\' &&
           path[path.size() - 2] != L':')
        path.pop_back();
    return path;
}

static bool IsDirectChildPath(const std::wstring& folder, const std::wstring& path) {
    std::wstring prefix = NormalizePathSeparators(folder);
    std::wstring normalized = NormalizePathSeparators(path);
    if (prefix.empty() || normalized.empty()) return false;
    if (prefix.back() != L'\\') prefix.push_back(L'\\');
    if (normalized.size() <= prefix.size() ||
        _wcsnicmp(normalized.c_str(), prefix.c_str(), prefix.size()) != 0)
        return false;
    // L'énumération n'est pas récursive : un sous-dossier ne doit pas élargir
    // la suppression à des chemins qui ne sont pas affichés dans la zone.
    return wcschr(normalized.c_str() + prefix.size(), L'\\') == nullptr;
}

void FenceWindow::DeleteSelectedIcons() {
    NestedOperationGuard nestedGuard;
    std::vector<std::wstring> paths;
    paths.reserve(m_icons.size());
    // La sélection peut contenir d'anciens chemins après un mapping ou une
    // actualisation. Seules les icônes actuellement affichées sont éligibles.
    for (int i = 0; i < (int)m_icons.size(); i++) {
        const auto& e = m_icons[i];
        if (!IconVisible(i) || !IsPathSelected(e.path)) continue;
        if (IsMapped() && !IsDirectChildPath(m_sourceFolder, e.path)) continue;
        if (GetFileAttributesW(e.path.c_str()) != INVALID_FILE_ATTRIBUTES)
            paths.push_back(e.path);
    }
    if (paths.empty()) return;

    std::wstring msg = paths.size() == 1
        ? L"Mettre cet élément à la corbeille ?"
        : L"Mettre ces " + std::to_wstring(paths.size()) + L" éléments à la corbeille ?";
    // Owner window (not the desktop child) so the dialog reliably reaches
    // the foreground, the same way the fence-delete confirmation does.
    HWND owner = Owner() ? Owner() : m_hwnd;
    if (MessageBoxW(owner, msg.c_str(), L"openFences",
                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
        return;

    // SHFileOperation wants a double-NUL-terminated list.
    std::wstring from;
    for (const auto& p : paths) { from += p; from += L'\0'; }
    from += L'\0';
    SHFILEOPSTRUCTW op = {};
    op.hwnd   = owner;
    op.wFunc  = FO_DELETE;
    op.pFrom  = from.c_str();
    // FOF_ALLOWUNDO seul autorise Windows à supprimer définitivement si la
    // corbeille est impossible : l'avertissement spécifique reste obligatoire.
    op.fFlags = FOF_ALLOWUNDO | FOF_WANTNUKEWARNING |
                FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    // Même si l'opération est interrompue après quelques suppressions, seuls
    // les chemins réellement disparus sont retirés et invalident l'historique.
    SHFileOperationW(&op);
    std::vector<std::wstring> gone;
    for (const auto& p : paths)
        if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) gone.push_back(p);
    if (!gone.empty()) {
        RemoveIconsByPath(gone);
        InvalidateUndoHistory();
    }
}

bool FenceWindow::ConfirmRemoveFromZone(int count) {
    std::wstring msg = count > 1
        ? L"Retirer " + std::to_wstring(count) + L" éléments de cette zone ?"
        : L"Retirer cet élément de cette zone ?";
    msg += L"\n\nLes fichiers ne seront pas supprimés.";
    HWND owner = Owner() ? Owner() : m_hwnd;
    NestedOperationGuard nestedGuard;
    return MessageBoxW(owner, msg.c_str(), L"openFences",
                       MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES;
}

// ── Marquee (rubber-band) multi-select ──

RECT FenceWindow::MarqueeRect() const {
    // Anchor→cursor, normalized and clamped to the fence body: the band
    // never paints over the title bar even when the captured cursor sweeps
    // above it, and it cannot leak past the window edges.
    int w = (int)m_render->Width(), h = (int)m_render->Height();
    int top = (int)(ContentTop() + 0.5f);
    int l = (std::min)(m_marqAX, m_marqCX), r = (std::max)(m_marqAX, m_marqCX);
    int t = (std::min)(m_marqAY, m_marqCY), b = (std::max)(m_marqAY, m_marqCY);
    l = (std::min)((std::max)(l, 0), w);
    r = (std::min)((std::max)(r, 0), w);
    t = (std::min)((std::max)(t, top), h);
    b = (std::min)((std::max)(b, top), h);
    return RECT{ l, t, r, b };
}

void FenceWindow::UpdateMarqueeSelection() {
    RECT band = MarqueeRect();
    IconGrid g = GetIconGrid();
    std::vector<std::wstring> next;
    if (m_marqueeAdd) next = m_marqueeBase;   // Ctrl: keep what was selected
    next.reserve(next.size() + m_icons.size());
    float adjY = 0;
    if (m_render->Appearance().displayMode == 1) adjY = -m_listScroll;
    for (int i = 0; i < (int)m_icons.size(); i++) {
        const auto& ic = m_icons[i];
        if (SearchActive() && (i >= (int)m_filterBits.size() || !m_filterBits[i])) continue;
        // Test against the same cell rect HitTestIcon clicks against, and
        // count mere intersection (not containment) — desktop behavior.
        long visY = (long)(ic.y + adjY);
        RECT cell{ (long)ic.x, visY,
                   (long)(ic.x + g.cw), visY + (long)g.ch };
        RECT inter;
        if (!IntersectRect(&inter, &band, &cell)) continue;
        if (!ContainsPath(next, ic.path)) next.push_back(ic.path);
    }
    m_selectedPaths = std::move(next);
    if (!m_selectedPaths.empty()) ClaimSelection();
}

void FenceWindow::SetDragOver(bool over) {
    if (m_dragOver != over) {
        m_dragOver = over;
        Redraw();
    }
}

void FenceWindow::ToggleCollapse() {
    int th = (int)(m_render->Appearance().titleH + 0.5f);
    int w  = (int)m_render->Width();
    if (m_collapsed) {
        // Expand back to the remembered full height
        m_collapsed = false;
        int h = m_expandedH > th ? m_expandedH : th * 4;
        SetWindowPos(m_hwnd, nullptr, 0, 0, w, h,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        // Icon metrics may have changed while folded (desktop icon zoom);
        // the grid is available again now, so apply the deferred relayout.
        if (m_relayoutPending) {
            m_relayoutPending = false;
            RelayoutIcons();
        }
    } else {
        // Collapse down to just the title bar
        m_collapsed = true;
        m_expandedH = (int)m_render->Height();
        SetWindowPos(m_hwnd, nullptr, 0, 0, w, th,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
    // SetWindowPos raises WM_SIZE → Resize + Redraw, and Redraw already knows
    // the new m_collapsed state (arrow direction, icons skipped).
    Config::MarkDirty();
}

void FenceWindow::SyncCollapsedSize() {
    if (!m_collapsed) return;
    int th = (int)(m_render->Appearance().titleH + 0.5f);
    int w  = (int)m_render->Width();
    SetWindowPos(m_hwnd, nullptr, 0, 0, w, th,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void FenceWindow::ScheduleBackdropRefresh() {
    if (!m_hwnd || !IsWindow(m_hwnd)) return;
    // Same debounce the move/resize path uses (WM_WINDOWPOSCHANGED); timer-2
    // fires CaptureBackdrop once things go quiet for 150 ms.
    SetTimer(m_hwnd, 2, 150, nullptr);
}

void FenceWindow::RestoreAnchor() {
    if (!m_hwnd || !IsWindow(m_hwnd)) return;
    if (m_moving || m_resizeMask || m_dragIcon >= 0 || m_marquee) return;
    RECT wr;
    if (!GetWindowRect(m_hwnd, &wr)) return;

    int w = (int)m_render->Width(), h = (int)m_render->Height();
    if (w <= 0 || h <= 0) return;

    // Une zone peut toucher l'écran sans qu'on puisse saisir son titre.
    // Garder les placements partiels tant que la barre reste accessible.
    const int titleH = std::clamp(static_cast<int>(m_render->Appearance().titleH), 1, h);
    const int gripWidth = std::min(w, 64);
    const int gripHeight = std::min(titleH, 16);
    RECT anchor{ m_x, m_y, m_x + w, m_y + titleH };
    POINT c{ m_x + w / 2, m_y + titleH / 2 };
    HMONITOR mon = MonitorFromPoint(c, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    RECT hit = {};
    if (mon && GetMonitorInfoW(mon, &mi) &&
        (!IntersectRect(&hit, &anchor, &mi.rcWork) ||
         hit.right - hit.left < gripWidth || hit.bottom - hit.top < gripHeight)) {
        RECT wa = mi.rcWork;
        int nx = (std::min)((std::max)(m_x, (int)wa.left),
                            (std::max)((int)wa.left, (int)wa.right - w));
        int ny = (std::min)((std::max)(m_y, (int)wa.top),
                            (std::max)((int)wa.top, (int)wa.bottom - h));
        if (nx != m_x || ny != m_y) {
            m_x = nx; m_y = ny;
            Config::MarkDirty();   // the clamped spot becomes the new saved position
        }
    }
    if (wr.left == m_x && wr.top == m_y) return;   // in place, nothing to do

    HWND parent = GetParent(m_hwnd);
    POINT p{ m_x, m_y };
    if (parent) ScreenToClient(parent, &p);
    SetWindowPos(m_hwnd, nullptr, p.x, p.y, 0, 0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    ScheduleBackdropRefresh();   // the pixels behind the fence changed
}

void FenceWindow::EnsureHosted() {
    if (!m_hwnd || !IsWindow(m_hwnd)) return;
    if (m_floating) return;   // deliberately above the desktop: do not re-host
    if (GetWindowLongW(m_hwnd, GWL_STYLE) & WS_CHILD) return;   // already hosted
    // Only the icon list composites our child painting (see DesktopHost);
    // Progman itself never shows anything we parent to it.
    HWND host = DesktopHost();
    if (!host) return;
    wchar_t cls[64] = {};
    if (!GetClassNameW(host, cls, 64) || wcscmp(cls, L"SysListView32") != 0)
        return;

    // Same DPI-context dance as creation: a child may only be parented to a
    // window whose awareness context matches ours.
    RECT wr;
    if (!GetWindowRect(m_hwnd, &wr)) return;
    DPI_AWARENESS_CONTEXT prevCtx = AdoptHostAwareness(host);
    LONG_PTR style = GetWindowLongPtrW(m_hwnd, GWL_STYLE);
    SetWindowLongPtrW(m_hwnd, GWL_STYLE, (style & ~WS_POPUP) | WS_CHILD);
    HWND old = SetParent(m_hwnd, host);
    RestoreAwareness(prevCtx);
    if (!old) {
        // Parent refused (desktop tearing down): stay a popup and retry on
        // the next tick instead of leaving a half-converted window.
        SetWindowLongPtrW(m_hwnd, GWL_STYLE, style);
        return;
    }
    POINT p{ wr.left, wr.top };
    ScreenToClient(host, &p);
    SetWindowPos(m_hwnd, HWND_TOP, p.x, p.y, wr.right - wr.left, wr.bottom - wr.top,
                 SWP_NOACTIVATE);
    // m_x / m_y are screen coordinates and stay valid across the reparent.
    CaptureBackdrop();
    Redraw();
}

void FenceWindow::DetachToTopLevel(bool stayOnTop) {
    if (!m_hwnd || !IsWindow(m_hwnd)) return;
    HWND zorder = stayOnTop ? HWND_TOPMOST : HWND_TOP;
    if (m_floating) {
        // Already floating: re-assert instead of doing nothing, so a repeated
        // tray click recovers the zones from behind a newer window (or from
        // a Win+D minimize) instead of leaving them lost.
        if (IsIconic(m_hwnd)) ShowWindow(m_hwnd, SW_RESTORE);
        SetWindowPos(m_hwnd, zorder, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW | SWP_NOACTIVATE);
        Redraw();
        return;
    }
    RECT wr;
    if (!GetWindowRect(m_hwnd, &wr)) return;

    LONG_PTR style = GetWindowLongPtrW(m_hwnd, GWL_STYLE);
    if (style & WS_CHILD) {
        // Same order as EnsureHosted: switch the style first, then reparent,
        // so the window is never a WS_CHILD without a parent in between.
        SetWindowLongPtrW(m_hwnd, GWL_STYLE, (style & ~WS_CHILD) | WS_POPUP);
        SetParent(m_hwnd, nullptr);
    }
    m_floating = true;
    m_appHidden = false;   // shown by SWP_SHOWWINDOW below
    SetWindowPos(m_hwnd, zorder, wr.left, wr.top,
                 wr.right - wr.left, wr.bottom - wr.top,
                 SWP_SHOWWINDOW | SWP_NOACTIVATE);
    // The frosted glass now samples the applications behind the fence.
    CaptureBackdrop();
    Redraw();
}

void FenceWindow::SetTopmost(bool on) {
    if (!m_hwnd || !IsWindow(m_hwnd) || !m_floating) return;
    // HWND_NOTOPMOST re-enters the normal band at the top, which is exactly
    // the transient state: the next activated window covers the fence again.
    SetWindowPos(m_hwnd, on ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void FenceWindow::CaptureBackdrop() {
    int w = (int)m_render->Width(), h = (int)m_render->Height();
    if (w <= 0 || h <= 0) return;

    // Snapshot the desktop area behind the fence. Windows excludes
    // WS_EX_LAYERED windows (including this one) from GDI screen captures,
    // so the fence does not end up inside its own backdrop and we do not
    // need to hide the window (which would break an in-progress drag).
    HDC screenDC = GetDC(nullptr);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;   // top-down rows
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (dib) {
        HDC memDC = CreateCompatibleDC(screenDC);
        HGDIOBJ oldBmp = SelectObject(memDC, dib);
        BitBlt(memDC, 0, 0, w, h, screenDC, m_x, m_y, SRCCOPY);
        if (bits) m_render->SetBackdrop((const BYTE*)bits, w, h);
        SelectObject(memDC, oldBmp);
        DeleteDC(memDC);
        DeleteObject(dib);
    }
    ReleaseDC(nullptr, screenDC);
    Redraw();
}

FenceData FenceWindow::GetData() const {
    return { m_id, m_title, m_x, m_y, (int)m_render->Width(), (int)m_render->Height(), m_sourceFolder, m_sortColumn, m_sortAscending, m_autoSort, m_autoHeight };
}

// ── Sort ──

static int CompareIcons(const IconEntry& a, const IconEntry& b,
                        int column, bool asc) {
    if (a.isDir != b.isDir) return a.isDir ? -1 : 1;
    int r = 0;
    switch (column) {
    case 1: // Date modified — newest first descending (Explorer default)
        r = CompareFileTime(&a.lastWrite, &b.lastWrite); break;
    case 2: // Size
        r = a.size < b.size ? -1 : (a.size > b.size ? 1 : 0); break;
    case 3: // Type (extension)
        r = StrCmpLogicalW(a.ext.c_str(), b.ext.c_str()); break;
    default: // Name
        r = StrCmpLogicalW(a.name.c_str(), b.name.c_str()); break;
    }
    if (!asc) r = -r;
    if (r == 0) r = StrCmpLogicalW(a.name.c_str(), b.name.c_str());
    return r;
}

void FenceWindow::ApplySort() {
    if (m_sourceFolder.empty()) return;
    if (!m_sortInitialized) {
        m_sortInitialized = true;
        int col; bool asc;
        if (QueryExplorerSortForFolder(m_sourceFolder, col, asc)) {
            m_sortColumn = col; m_sortAscending = asc;
            Config::MarkDirty();
        }
    }
    std::stable_sort(m_icons.begin(), m_icons.end(),
        [this](const IconEntry& a, const IconEntry& b) {
            return CompareIcons(a, b, m_sortColumn, m_sortAscending) < 0;
        });
}

void FenceWindow::SetSort(int column, bool ascending) {
    m_sortColumn = column;
    m_sortAscending = ascending;
    m_sortInitialized = true;
    if (!m_sourceFolder.empty()) {
        ApplySort();
        if (SearchActive()) RebuildFilter();
        else {
            for (auto& ic : m_icons) ic.x = ic.y = 0;
            RelayoutIcons();
        }
        Config::MarkDirty();
    }
}

void FenceWindow::SetSortPreset(int column, bool ascending) {
    m_sortColumn = column;
    m_sortAscending = ascending;
    m_sortInitialized = true;
}

// One sort pass by display name, shared by the context menu's "Trier par nom"
// and the automatic re-sort. Reuses the mapped-fence layout rules: filtered
// fences re-place only the visible icons, plain ones re-seat the whole grid.
void FenceWindow::SortIconsByName() {
    m_sortColumn = 0;
    m_sortAscending = true;
    std::stable_sort(m_icons.begin(), m_icons.end(),
        [](const IconEntry& a, const IconEntry& b) {
            return CompareIcons(a, b, 0, true) < 0;
        });
    if (SearchActive()) {
        RebuildFilter();
    } else {
        for (auto& ic : m_icons) ic.x = ic.y = 0;
        RelayoutIcons();
    }
    Redraw();
    Config::MarkDirty();
}

void FenceWindow::AutoSortIfEnabled() {
    if (m_autoSort) SortIconsByName();
}

void FenceWindow::SetAutoSort(bool on) {
    if (m_autoSort == on) return;
    m_autoSort = on;
    Config::MarkDirty();
    // Enabling sorts right away so the option's effect is immediately
    // visible; disabling leaves the current order alone.
    if (on) SortIconsByName();
}

void FenceWindow::SetAutoHeight(bool on) {
    if (m_autoHeight == on) return;
    m_autoHeight = on;
    Config::MarkDirty();
    // Enabling re-fits right away; disabling leaves the current height as
    // the new manual one.
    if (on) ApplyAutoHeight();
}

// ── Search / filter ──

float FenceWindow::ContentTop() const {
    const auto& app = m_render->Appearance();
    return app.titleH + (IsMapped() ? app.searchH : 0.0f);
}

int FenceWindow::VisibleCount() const {
    return SearchActive() ? (int)m_filterIdx.size() : (int)m_icons.size();
}

void FenceWindow::RebuildFilter() {
    m_filterIdx.clear();
    m_filterBits.assign(m_icons.size(), 0);
    if (SearchActive()) {
        for (int i = 0; i < (int)m_icons.size(); i++) {
            if (StrStrIW(m_icons[i].name.c_str(), m_searchText.c_str())) {
                m_filterIdx.push_back(i);
                m_filterBits[i] = 1;
            }
        }
    }
    // Un filtre ne doit pas laisser une suppression ou un drag porter sur des
    // éléments que l'utilisateur ne voit plus.
    PruneSelectionToIcons(true);
    RelayoutFiltered();
    Redraw();
}

void FenceWindow::RelayoutFiltered() {
    if (!SearchActive()) { RelayoutIcons(); return; }
    IconGrid g = GetIconGrid();
    for (int k = 0; k < (int)m_filterIdx.size(); k++)
        PlaceIconAt(m_icons[m_filterIdx[k]], k);
    ApplyAutoHeight();
}

void FenceWindow::FocusSearch() {
    if (!IsMapped() || m_renaming) return;
    m_searchFocused = true;
    m_cursorVisible = true;
    if (m_cursorTimer) { KillTimer(m_hwnd, 1); m_cursorTimer = 0; }
    m_cursorTimer = SetTimer(m_hwnd, 1, 530, nullptr);
    // Attach thread input so SetFocus can reach this desktop child window
    if (!s_focusAttachedThread) {
        HWND fg = GetForegroundWindow();
        DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
        DWORD self_ = GetCurrentThreadId();
        if (fgThread && fgThread != self_ && AttachThreadInput(self_, fgThread, TRUE))
            s_focusAttachedThread = fgThread;
    }
    SetFocus(m_hwnd);
    Redraw();
}

void FenceWindow::ClearSearch() {
    m_searchText.clear();
    if (m_searchFocused) {
        m_searchFocused = false;
        m_cursorVisible = false;
        if (m_cursorTimer) { KillTimer(m_hwnd, 1); m_cursorTimer = 0; }
        if (s_focusAttachedThread) {
            AttachThreadInput(GetCurrentThreadId(), s_focusAttachedThread, FALSE);
            s_focusAttachedThread = 0;
        }
    }
    m_filterIdx.clear();
    m_filterBits.clear();
    RelayoutIcons();
    Redraw();
}

// ── Folder mapping ──

// The watcher owns its own state: it must never dereference the FenceWindow,
// which can be destroyed while a slow notification call is still in flight on
// a dead network share (the old code then waited 2 s, gave up and freed the
// object the thread was still using). The thread closes its handles and frees
// the context itself, so abandoning it only delays cleanup, never corrupts it.
namespace {
constexpr UINT_PTR kSourceWatchRetryTimer = 7;
constexpr UINT kSourceWatchRetryMs = 2000;
UINT_PTR s_nextSourceWatchId = 0;

struct SourceWatchCtx {
    HWND hwnd;
    UINT_PTR id;
    HANDLE stop;
    std::wstring folder;
};
} // namespace

DWORD WINAPI FenceWindow::ChangeThreadProc(LPVOID param) {
    std::unique_ptr<SourceWatchCtx> ctx(static_cast<SourceWatchCtx*>(param));
    HANDLE change = FindFirstChangeNotificationW(
        ctx->folder.c_str(), FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
        FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE |
        FILE_NOTIFY_CHANGE_ATTRIBUTES);
    bool stopped = false;
    if (change != INVALID_HANDLE_VALUE) {
        HANDLE handles[] = { ctx->stop, change };
        // Rafraîchir après l'abonnement ferme la fenêtre entre lecture et surveillance.
        PostMessage(ctx->hwnd, WM_FENCE_REFRESH, 0, static_cast<LPARAM>(ctx->id));
        for (;;) {
            DWORD result = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
            stopped = result == WAIT_OBJECT_0;
            if (result != WAIT_OBJECT_0 + 1 || !FindNextChangeNotification(change)) break;
            PostMessage(ctx->hwnd, WM_FENCE_REFRESH, 0, static_cast<LPARAM>(ctx->id));
        }
        FindCloseChangeNotification(change);
    }
    CloseHandle(ctx->stop);
    if (!stopped)
        PostMessage(ctx->hwnd, WM_FENCE_REFRESH, 1, static_cast<LPARAM>(ctx->id));
    return 0;
}

void FenceWindow::StartSourceWatch() {
    if (m_sourceFolder.empty() || m_sourceWatchId || !m_hwnd) return;
    auto ctx = std::make_unique<SourceWatchCtx>();
    ctx->hwnd = m_hwnd;
    ctx->id = ++s_nextSourceWatchId;
    ctx->folder = m_sourceFolder;
    HANDLE stop = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!stop) {
        SetTimer(m_hwnd, kSourceWatchRetryTimer, kSourceWatchRetryMs, nullptr);
        return;
    }
    // L'UI garde stop ; le thread reçoit un duplicata qu'il fermera seul.
    // Un timeout ne peut donc plus laisser l'UI avec un handle déjà fermé.
    if (!DuplicateHandle(GetCurrentProcess(), stop, GetCurrentProcess(), &ctx->stop,
                         0, FALSE, DUPLICATE_SAME_ACCESS)) {
        CloseHandle(stop);
        SetTimer(m_hwnd, kSourceWatchRetryTimer, kSourceWatchRetryMs, nullptr);
        return;
    }
    const UINT_PTR watchId = ctx->id;
    auto* threadCtx = ctx.release();
    HANDLE thread = CreateThread(nullptr, 0, ChangeThreadProc, threadCtx, 0, nullptr);
    if (!thread) {
        // The thread never started: reclaim what we just allocated.
        CloseHandle(threadCtx->stop);
        CloseHandle(stop);
        delete threadCtx;
        SetTimer(m_hwnd, kSourceWatchRetryTimer, kSourceWatchRetryMs, nullptr);
        return;
    }
    // Le contexte appartient au thread, y compris si l'UI change de dossier.
    CloseHandle(thread);
    m_sourceWatchId = watchId;
    m_stopEvent = stop;
}

void FenceWindow::StopSourceWatch() {
    if (m_hwnd && GetWindowLongPtrW(m_hwnd, GWLP_USERDATA) == reinterpret_cast<LONG_PTR>(this)) {
        KillTimer(m_hwnd, kSourceWatchRetryTimer);
        KillTimer(m_hwnd, 5);
    }
    m_sourceWatchId = 0;
    if (m_stopEvent) {
        SetEvent(m_stopEvent);
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }
}

void FenceWindow::MapToFolder(const std::wstring& folderPath) {
    if (folderPath != m_sourceFolder) InvalidateUndoHistory();
    StopSourceWatch();
    if (folderPath.empty()) {
        m_refreshPending = false;
        // ClearSearch replace les icônes via ContentTop() : la source doit
        // déjà être effacée, sinon elles gardent le décalage de la recherche.
        m_sourceFolder.clear();
        ClearSearch();
        Config::MarkDirty();
        return;
    }
    ClearSearch();
    m_refreshPending = false;
    m_sourceFolder = folderPath;
    EnumerateSourceFolder(false);
    StartSourceWatch();
    Config::MarkDirty();
}

void FenceWindow::UnmapFolder() {
    MapToFolder(L"");
}

void FenceWindow::RefreshFromSource() {
    if (m_sourceFolder.empty()) return;
    // Une énumération pendant un geste invaliderait ses index. On conserve la
    // demande et on la consommera à la fin du geste au lieu de la perdre.
    if (HasActiveGesture() || m_renaming || m_renameIcon >= 0) {
        m_refreshPending = true;
        return;
    }
    m_refreshPending = false;
    EnumerateSourceFolder(true);
    Config::MarkDirty();
}

void FenceWindow::EnumerateSourceFolder(bool keepPositions) {
    if (m_sourceFolder.empty()) return;

    std::unordered_map<std::wstring, std::pair<float, float>> oldPos;
    if (keepPositions) {
        for (const auto& icon : m_icons) {
            std::wstring key = icon.path;
            for (auto& ch : key) ch = (wchar_t)::towlower(ch);
            oldPos[key] = { icon.x, icon.y };
        }
    }

    std::vector<IconEntry> newIcons;
    std::wstring basePath = NormalizePathSeparators(m_sourceFolder);
    if (basePath.back() != L'\\') basePath.push_back(L'\\');
    std::wstring searchPath = basePath + L"*";
    WIN32_FIND_DATAW fd;
    HANDLE hFind = FindFirstFileW(searchPath.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == L'\0' ||
                (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0')))
                continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) continue;

            IconEntry e;
            e.name = fd.cFileName;
            e.path = basePath + fd.cFileName;
            e.size = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            e.lastWrite = fd.ftLastWriteTime;
            e.isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            e.ext = PathFindExtensionW(fd.cFileName);

            if (keepPositions) {
                std::wstring key = e.path;
                for (auto& ch : key) ch = (wchar_t)::towlower(ch);
                auto it = oldPos.find(key);
                if (it != oldPos.end()) {
                    e.x = it->second.first;
                    e.y = it->second.second;
                }
            }
            newIcons.push_back(std::move(e));
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    m_icons = std::move(newIcons);
    m_render->RetainFileIcons(m_icons);
    ApplySort();
    if (SearchActive()) RebuildFilter();
    else              RelayoutIcons();
    // The folder listing is the content here: with automatic sorting on, any
    // added or moved file lands in name order regardless of the column the
    // user last picked.
    if (m_autoSort) SortIconsByName();
    PruneSelectionToIcons();
    Redraw();
}

// Clicking a fence must also give it the keyboard: F2 then renames the
// selected entry, and the rename box can be typed into right away. The
// attachment is kept until focus leaves (WM_KILLFOCUS) or a session ends.
void FenceWindow::TakeKeyboardFocus() {
    if (!m_hwnd || GetFocus() == m_hwnd) return;
    HWND fg = GetForegroundWindow();
    DWORD fgThread = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
    DWORD self_ = GetCurrentThreadId();
    if (fgThread && fgThread != self_ && !s_focusAttachedThread &&
        AttachThreadInput(self_, fgThread, TRUE))
        s_focusAttachedThread = fgThread;
    SetFocus(m_hwnd);
}

void FenceWindow::EnterRename() {
    m_renaming = true;
    m_renameBuf = m_title;
    m_titleRenameCaret = m_renameBuf.size();
    m_titleRenameSelectAll = false;
    m_cursorVisible = true;
    m_cursorTimer = SetTimer(m_hwnd, 1, 530, nullptr);
    // A desktop child shares explorer's foreground; SetFocus can only reach
    // it with our input queue attached to the foreground thread. Attach for
    // the whole rename session (detached in ExitRename).
    TakeKeyboardFocus();
    Redraw();
}

void FenceWindow::ExitRename(bool commit) {
    if (!m_renaming) return;
    m_renaming = false;
    m_titleRenameSelectAll = false;
    if (commit && m_renameBuf != m_title) {
        m_title = m_renameBuf;
        Config::MarkDirty();
    }
    KillTimer(m_hwnd, 1);
    m_cursorTimer = 0;
    if (s_focusAttachedThread) {
        AttachThreadInput(GetCurrentThreadId(), s_focusAttachedThread, FALSE);
        s_focusAttachedThread = 0;
    }
    Redraw();
    if (m_refreshPending) RefreshFromSource();
}

void FenceWindow::EnterIconRename(int idx) {
    if (idx < 0 || idx >= (int)m_icons.size() || m_renaming || m_collapsed) return;
    m_renameIcon = idx;
    // Explorer semantics: the base name comes up selected (typing replaces
    // it) while the extension stays fixed. Folders have no extension.
    const std::wstring& full = m_icons[idx].name;
    m_iconRenameExt = m_icons[idx].isDir ? L"" : PathFindExtensionW(full.c_str());
    m_iconRenameBuf = full.substr(0, full.size() - m_iconRenameExt.size());
    m_iconRenameCaret = m_iconRenameBuf.size();
    m_iconRenameAnchor = 0;
    ScrollIconIntoView(idx);
    m_cursorVisible = true;
    if (!m_cursorTimer) m_cursorTimer = SetTimer(m_hwnd, 1, 530, nullptr);
    // Same focus trick as the title rename: a desktop child can only hold
    // keyboard focus with our input queue attached to the foreground thread.
    TakeKeyboardFocus();
    Redraw();
}

namespace {
struct TextClipboard {
    explicit TextClipboard(HWND window) : open(OpenClipboard(window) != FALSE) {}
    ~TextClipboard() { if (open) CloseClipboard(); }
    const bool open;
};

bool CopyRenameText(HWND window, std::wstring_view text) {
    const size_t bytes = text.size() * sizeof(wchar_t);
    HGLOBAL data = GlobalAlloc(GHND, bytes + sizeof(wchar_t));
    if (!data) return false;
    void* buffer = GlobalLock(data);
    if (buffer) {
        memcpy(buffer, text.data(), bytes);
        GlobalUnlock(data);
        TextClipboard clipboard(window);
        if (clipboard.open && EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data))
            return true;
    }
    GlobalFree(data);
    return false;
}

std::wstring PasteRenameText(HWND window) {
    TextClipboard clipboard(window);
    if (!clipboard.open) return {};
    HGLOBAL data = GetClipboardData(CF_UNICODETEXT);
    if (!data) return {};
    const auto* buffer = static_cast<const wchar_t*>(GlobalLock(data));
    if (!buffer) return {};
    const auto size = GlobalSize(data) / sizeof(wchar_t);
    std::wstring text;
    for (size_t i = 0; i < size && buffer[i]; ++i) {
        if (buffer[i] >= L' ' && buffer[i] != L'\x7f') text.push_back(buffer[i]);
    }
    GlobalUnlock(data);
    return text;
}

size_t StepRenameCaret(std::wstring_view text, size_t caret, bool right) {
    if (right) {
        if (caret < text.size() && IS_HIGH_SURROGATE(text[caret]) &&
            caret + 1 < text.size() && IS_LOW_SURROGATE(text[caret + 1]))
            return caret + 2;
        return (std::min)(caret + 1, text.size());
    }
    if (caret >= 2 && IS_LOW_SURROGATE(text[caret - 1]) && IS_HIGH_SURROGATE(text[caret - 2]))
        return caret - 2;
    return caret > 0 ? caret - 1 : 0;
}
} // namespace

void FenceWindow::ReplaceIconRenameSelection(std::wstring_view replacement) {
    const size_t start = (std::min)(m_iconRenameCaret, m_iconRenameAnchor);
    const size_t end = (std::max)(m_iconRenameCaret, m_iconRenameAnchor);
    m_iconRenameBuf.replace(start, end - start, replacement);
    m_iconRenameCaret = m_iconRenameAnchor = start + replacement.size();
}

void FenceWindow::ExitIconRename(bool commit) {
    if (m_renameIcon < 0) return;
    int idx = m_renameIcon;
    m_renameIcon = -1;
    if (m_iconRenameSelecting) {
        m_iconRenameSelecting = false;
        if (GetCapture() == m_hwnd) ReleaseCapture();
    }
    if (commit && idx < (int)m_icons.size()) {
        // Explorer only keeps the old extension when the typed name has none
        // of its own: renaming "a.png" to "b.jpeg" must not yield
        // "b.jpeg.png". A leading dot is part of the base name, not an
        // extension (".hidden" stays as typed).
        std::wstring newName = m_iconRenameBuf;
        size_t dot = newName.find_last_of(L'.');
        bool typedExt = dot != std::wstring::npos && dot > 0;
        if (!typedExt) newName += m_iconRenameExt;
        if (newName != m_icons[idx].name) {
            auto undo = CaptureUndo({ m_hwnd });
            // Label-only rename: only the entry's display name changes (the
            // "name" field saved in config.json). The file on disk keeps its
            // own name and path, so nothing outside the fence is touched.
            m_icons[idx].name = newName;
            // A live search filter is keyed on the names: rebuild it so the
            // renamed entry matches (or drops out) immediately instead of
            // keeping a stale visibility bit.
            if (SearchActive()) RebuildFilter();
            AutoSortIfEnabled();
            Config::MarkDirty();
            CommitUndo(L"Renommer", std::move(undo));
        }
    }
    if (!m_renaming && !m_searchFocused) {
        if (m_cursorTimer) { KillTimer(m_hwnd, 1); m_cursorTimer = 0; }
        if (s_focusAttachedThread) {
            AttachThreadInput(GetCurrentThreadId(), s_focusAttachedThread, FALSE);
            s_focusAttachedThread = 0;
        }
    }
    Redraw();
    if (m_refreshPending) RefreshFromSource();
}

// Edge hit-test shared by WM_NCHITTEST (resize behavior) and cursor picking.
// Returns HTLEFT/HTRIGHT/… near a border, HTCLIENT anywhere in the body.
// `collapsed` fences are a bare title pill — nothing to resize there.
static int EdgeHit(HWND hwnd, bool collapsed, bool autoHeight, int mx, int my) {
    if (collapsed) return HTCLIENT;
    RECT rc; GetClientRect(hwnd, &rc);
    const int E = (int)(8.0f * DpiScale() + 0.5f);
    bool L = mx < E, R = mx > rc.right - E;
    bool T = my < E, B = my > rc.bottom - E;
    // Auto height owns the vertical size: only the side edges stay draggable
    // (corners included), the top/bottom bands behave as content.
    if (autoHeight) {
        if (L) return HTLEFT;
        if (R) return HTRIGHT;
        return HTCLIENT;
    }
    if (T && L) return HTTOPLEFT;
    if (T && R) return HTTOPRIGHT;
    if (B && L) return HTBOTTOMLEFT;
    if (B && R) return HTBOTTOMRIGHT;
    if (L) return HTLEFT;
    if (R) return HTRIGHT;
    if (T) return HTTOP;
    if (B) return HTBOTTOM;
    return HTCLIENT;
}

// Pointer shape matching a WM_NCHITTEST code.
static LPCWSTR CursorForHT(int ht) {
    switch (ht) {
    case HTTOPLEFT: case HTBOTTOMRIGHT: return IDC_SIZENWSE;
    case HTTOPRIGHT: case HTBOTTOMLEFT: return IDC_SIZENESW;
    case HTLEFT:     case HTRIGHT:      return IDC_SIZEWE;
    case HTTOP:      case HTBOTTOM:     return IDC_SIZENS;
    default:                            return IDC_ARROW;
    }
}

// ── Shell context menu (the Explorer right-click menu for a file) ──
//
// Resolving one: parse the full path into an absolute PIDL, bind to the parent
// folder's IShellFolder, and ask it for the child's IContextMenu. Displaying:
// let the shell fill a popup (command ids in [1, 0x7FFF]), append our single
// fence-specific verb above that range, then dispatch the chosen id.

static HRESULT CreateShellContextMenu(const std::wstring& path, IContextMenu** ppCM) {
    *ppCM = nullptr;

    PIDLIST_ABSOLUTE pidlFull = nullptr;
    HRESULT hr = SHParseDisplayName(path.c_str(), nullptr, &pidlFull, 0, nullptr);
    if (FAILED(hr) || !pidlFull) return E_FAIL;

    // Child = the file's own ID (points inside pidlFull); parent = the folder.
    LPCITEMIDLIST pidlChild = ILFindLastID(pidlFull);
    PIDLIST_ABSOLUTE pidlParent = ILCloneFull(pidlFull);
    if (pidlParent) ILRemoveLastID(pidlParent);

    CComPtr<IShellFolder> spParent;
    CComPtr<IShellFolder> spDesktop;
    hr = SHGetDesktopFolder(&spDesktop);
    if (SUCCEEDED(hr)) {
        if (!pidlParent || ILIsEmpty(pidlParent)) {
            spParent = spDesktop;                    // file lives on the desktop
        } else {
            hr = spDesktop->BindToObject(pidlParent, nullptr, IID_PPV_ARGS(&spParent));
        }
    }

    if (SUCCEEDED(hr) && spParent && pidlChild) {
        hr = spParent->GetUIObjectOf(nullptr, 1,
            reinterpret_cast<PCUITEMID_CHILD_ARRAY>(&pidlChild),
            IID_IContextMenu, nullptr, (void**)ppCM);
    }

    if (pidlParent) CoTaskMemFree(pidlParent);
    CoTaskMemFree(pidlFull);
    return hr;
}

// ── "New" submenu (the shell's own NewMenuHandler) ──
//
// Explorer's "Nouveau" submenu is produced by the handler registered under
// HKCR\Directory\Background\shellex\ContextMenuHandlers\New (stable CLSID
// since Win2000). Instantiating it directly yields the exact system menu —
// localized labels, third-party ShellNew templates — and InvokeCommand
// creates the file in the folder the handler was initialized with. Passing
// the desktop PIDL (not a plain folder path) makes the handler recognize the
// desktop, so it adds the desktop-only entries like "Raccourci".
static const CLSID kCLSID_NewMenu = { 0xD969A300, 0xE7FF, 0x11D0,
                                      { 0xA9, 0x3B, 0x00, 0xA0, 0xC9, 0x0F, 0x27, 0x19 } };

// Command-id base the handler owns inside the fence menu (above our own ids).
static const int kCmdNewFirst = 0x200;

// Set while a "Nouveau" menu session is live so the fence wndproc can forward the
// menu messages the handler needs (Explorer does the same forwarding).
static IContextMenu* s_activeNewCM = nullptr;

// The shell handler creates the file but doesn't tell us its final name
// ("Nouveau document texte (2).txt" on collisions), so diff the folder's names
// around the invocation to find it.
static void SnapshotFolderNames(const std::wstring& dir, std::vector<std::wstring>& out) {
    if (dir.empty()) return;
    std::wstring sp = dir + L"\\*";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(sp.c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do { out.push_back(fd.cFileName); } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

static HRESULT CreateNewMenuHandler(PCIDLIST_ABSOLUTE pidlFolder, IContextMenu** ppCM) {
    *ppCM = nullptr;

    CComPtr<IContextMenu> spCM;
    HRESULT hr = spCM.CoCreateInstance(kCLSID_NewMenu, nullptr, CLSCTX_INPROC_SERVER);
    if (SUCCEEDED(hr)) {
        CComPtr<IShellExtInit> spInit;
        hr = spCM.QueryInterface(&spInit);
        if (SUCCEEDED(hr)) hr = spInit->Initialize(pidlFolder, nullptr, nullptr);
    }
    if (SUCCEEDED(hr)) *ppCM = spCM.Detach();
    return hr;
}

// The fence-only verb is placed far above the shell's command-id range.
static const int kCmdRemoveFromFence = 0x8001;
static const int kCmdDeleteSelection = 0x8002;

// Shows the Explorer menu for `path` at `ptScreen` (screen coords) with a
// "remove from fence" entry appended. Returns false only when no system menu
// could be produced (caller falls back to the plain fence menu). Sets
// `invoked` when a shell command ran, `removeChosen` for our own verb, and
// `renameChosen` when the shell's "Renommer" verb was picked (the caller starts
// the fence's in-place rename instead of handing it to Explorer).
static bool RunShellContextMenu(HWND hwnd, const std::wstring& path,
                                const std::wstring& displayName, int selCount,
                                bool fileDeleteAllowed, POINT ptScreen,
                                bool& invoked, bool& removeChosen,
                                bool& renameChosen, bool& deleteChosen, bool& openChosen) {
    invoked = removeChosen = renameChosen = deleteChosen = openChosen = false;

    CComPtr<IContextMenu> spCM;
    if (FAILED(CreateShellContextMenu(path, &spCM)) || !spCM) return false;

    HMENU menu = CreatePopupMenu();
    if (!menu) return false;

    if (FAILED(spCM->QueryContextMenu(menu, 0, 1, 0x7FFF,
                                      CMF_EXPLORE | CMF_CANRENAME))) {
        DestroyMenu(menu);
        return false;
    }

    // The shell's rename verb would start Explorer's rename in ITS view
    // (invisible when desktop icons are hidden); intercept its command id so
    // the fence renames in place instead. The delete verb is intercepted too:
    // this menu was built for one item, and our bulk delete covers the whole
    // selection with an explicit confirmation.
    int renameCmdId = 0;
    int deletePos = -1;
    int deleteCmdId = 0;
    int itemCount = GetMenuItemCount(menu);
    for (int i = 0; i < itemCount; i++) {
        MENUITEMINFOW mii = { sizeof(mii) };
        mii.fMask = MIIM_ID | MIIM_SUBMENU;
        if (!GetMenuItemInfoW(menu, i, TRUE, &mii)) continue;
        if (mii.hSubMenu || !mii.wID || mii.wID > 0x7FFF) continue;
        char verb[64] = {};
        // _stricmp, not lstrcmpiA: the canonical shell verb is ASCII, and the
        // case-insensitive compare must not depend on the user's locale.
        if (FAILED(spCM->GetCommandString(mii.wID - 1, GCS_VERBA, nullptr,
                                         verb, sizeof(verb))))
            continue;
        if (_stricmp(verb, "rename") == 0)      renameCmdId = (int)mii.wID;
        else if (_stricmp(verb, "delete") == 0) { deleteCmdId = (int)mii.wID; deletePos = i; }
        if (renameCmdId && deleteCmdId) break;
    }

    // Sans identification certaine du verbe Supprimer, on ne peut garantir ni
    // son retrait dans une zone normale ni notre confirmation dans une zone
    // mappée. Le menu interne prend le relais plutôt que d'invoquer l'inconnu.
    if (!deleteCmdId) {
        DestroyMenu(menu);
        return false;
    }

    // The shell's delete only knows the clicked file. A mapped fence mirrors
    // a real folder, so swap it in place for our selection-wide delete
    // (explicit recycle-bin confirmation). An ordinary fence only holds
    // references: its entries are removed with our own verb, never by
    // touching the file, so the shell's delete is simply dropped.
    if (deleteCmdId && deletePos >= 0) {
        DeleteMenu(menu, (UINT)deletePos, MF_BYPOSITION);
        if (fileDeleteAllowed)
            InsertMenuW(menu, (UINT)deletePos, MF_BYPOSITION | MF_STRING,
                        kCmdDeleteSelection, L"Supprimer");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    std::wstring rm = selCount > 1
        ? L"Retirer " + std::to_wstring(selCount) + L" éléments de la zone"
        : std::wstring(L"Retirer de la zone") + L"  \"" + displayName + L"\"";
    AppendMenuW(menu, MF_STRING, kCmdRemoveFromFence, rm.c_str());

    // Win11 look first: we repaint the (identical) HMENU contents ourselves,
    // because Explorer's XAML menu cannot be obtained cross-process. If the
    // Fluent layer fails to start, fall back to the classic system menu.
    SetForegroundWindow(hwnd);
    int idCmd = FluentMenu::Run(hwnd, spCM, menu, path, ptScreen);
    if (idCmd < 0)
        idCmd = TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_RETURNCMD | TPM_RIGHTBUTTON,
                               ptScreen.x, ptScreen.y, 0, hwnd, nullptr);
    DestroyMenu(menu);

    if (idCmd <= 0) return true;                 // dismissed — nothing to run

    if (idCmd == kCmdRemoveFromFence) {
        removeChosen = true;
        return true;
    }
    if (renameCmdId && idCmd == renameCmdId) {
        renameChosen = true;
        return true;
    }
    if (idCmd == kCmdDeleteSelection) {
        deleteChosen = true;
        return true;
    }
    if (idCmd >= 1 && idCmd <= 0x7FFF) {
        char verb[64] = {};
        if (!fileDeleteAllowed &&
            SUCCEEDED(spCM->GetCommandString(idCmd - 1, GCS_VERBA, nullptr, verb, sizeof(verb))) &&
            _stricmp(verb, "open") == 0) {
            openChosen = true;
            return true;
        }
        CMINVOKECOMMANDINFO ici = {};
        ici.cbSize = sizeof(ici);
        ici.hwnd = hwnd;
        ici.lpVerb = MAKEINTRESOURCEA(idCmd - 1);
        ici.nShow = SW_SHOWNORMAL;
        if (SUCCEEDED(spCM->InvokeCommand(&ici))) invoked = true;
    }
    return true;
}

void FenceWindow::RegisterClass(HINSTANCE hInst) {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = ClassName();
    RegisterClassExW(&wc);
}

LRESULT CALLBACK FenceWindow::WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* self = (FenceWindow*)GetWindowLongPtr(hwnd, GWLP_USERDATA);

    // While the "Nouveau" menu session is live, forward the menu messages the
    // shell handler needs (Explorer forwards these to its handlers too):
    // WM_INITMENUPOPUP fills the lazy submenu, DRAW/MEASURE let the classic
    // TrackPopupMenu fallback render the handler's owner-drawn icons.
    if (s_activeNewCM && (msg == WM_INITMENUPOPUP || msg == WM_DRAWITEM ||
                          msg == WM_MEASUREITEM)) {
        CComPtr<IContextMenu3> cm3;
        CComPtr<IContextMenu2> cm2;
        s_activeNewCM->QueryInterface(IID_PPV_ARGS(&cm3));
        s_activeNewCM->QueryInterface(IID_PPV_ARGS(&cm2));
        LRESULT lr = 0;
        if (cm3)      cm3->HandleMenuMsg2(msg, wp, lp, &lr);
        else if (cm2) cm2->HandleMenuMsg(msg, wp, lp);
    }

    switch (msg) {
    case WM_CREATE: {
        auto* cs = (CREATESTRUCT*)lp;
        SetWindowLongPtr(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return 0;
    }
    case WM_DROPFILES: {
        HDROP hdrop = (HDROP)wp;
        if (!self) { DragFinish(hdrop); return 0; }
        self->SetDragOver(false);

        POINT dropPt = {};
        DragQueryPoint(hdrop, &dropPt);
        float dx = (float)dropPt.x, dy = (float)dropPt.y;

        std::wstring destFolder = self->SourceFolder();
        bool folderChanged = false;
        UINT count = DragQueryFileW(hdrop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; i++) {
            std::wstring path = ReadDropPath(hdrop, i);
            if (path.empty()) continue;
            if (!destFolder.empty()) {
                if (MoveIntoFolder(path, destFolder) != FolderMove::Rejected)
                    folderChanged = true;
                continue;
            }
            std::wstring display = DisplayLabelForPath(path);
            if (!display.empty())
                self->AddIcon(display, path, dx, dy);
        }
        if (folderChanged) {
            self->RefreshFromSource();
            InvalidateUndoHistory();
        }
        DragFinish(hdrop);
        return 0;
    }
    case WM_NCHITTEST: {
        if (!self) return HTCLIENT;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &pt);
        return EdgeHit(hwnd, self->m_collapsed, self->m_autoHeight, pt.x, pt.y);
    }
    case WM_SETCURSOR: {
        // A fence is a layered child of *another process's* desktop list, so
        // the usual cursor plumbing (class cursor applied through the parent
        // chain) never reaches it — without this the pointer keeps whatever
        // shape it had before entering. Recompute the hit from the live
        // cursor position: during a resize drag the pointer can leave the
        // edge zone, and we still want the sizing shape in that case.
        if (self) {
            POINT p = {};
            GetCursorPos(&p);
            ScreenToClient(hwnd, &p);
            if (self->m_renameIcon >= 0 && self->m_render->HitTestIconRename((float)p.x, (float)p.y)) {
                SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                return TRUE;
            }
            int ht = self->m_resizeMask
                ? self->m_resizeHT
                : EdgeHit(hwnd, self->m_collapsed, self->m_autoHeight, p.x, p.y);
            SetCursor(LoadCursorW(nullptr, CursorForHT(ht)));
            return TRUE;
        }
        return DefWindowProc(hwnd, msg, wp, lp);
    }
    case WM_WINDOWPOSCHANGING: {
        auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
        if (self && !(pos->flags & SWP_NOSIZE) && pos->cx > 0 && pos->cy > 0) {
            int w = std::min(pos->cx, kMaxFenceDimension);
            int h = std::min(pos->cy, kMaxFenceDimension);
            // Une zone repliée doit aussi pouvoir allouer sa surface dépliée.
            if (self->m_collapsed || (self->m_resizeMask && !(self->m_resizeMask & 12))) {
                int expanded = std::max(h, self->ExpandedHeight());
                w = std::min(w, kMaxFencePixels / expanded);
            }
            h = std::min(h, kMaxFencePixels / w);
            if (self->m_resizeMask & 1) pos->x += pos->cx - w;
            if (self->m_resizeMask & 4) pos->y += pos->cy - h;
            pos->cx = w;
            pos->cy = h;
        }
        return DefWindowProc(hwnd, msg, wp, lp);
    }
    case WM_SIZE: {
        UINT w = LOWORD(lp), h = HIWORD(lp);
        if (self && w > 0 && h > 0 && (w != self->m_render->Width() || h != self->m_render->Height())) {
            if (self->m_render->Resize(w, h)) {
                KillTimer(hwnd, 6);
                // Re-seat the icons on the resized grid (also resolves overlaps
                // when the fence shrinks). Skip while collapsing: the tiny height
                // would crush every icon's row and the layout would be lost on
                // expand. RelayoutIcons redraws on its own.
                if (!self->m_collapsed) self->RelayoutIcons();
                else                    self->Redraw();
            } else {
                // Réessayer même si les dimensions ne changent plus : un échec
                // d'allocation ne doit pas laisser la zone sans surface définitivement.
                SetTimer(hwnd, 6, 1000, nullptr);
            }
        }
        return 0;
    }
    case WM_WINDOWPOSCHANGED: {
        if (self) {
            RECT wr; GetWindowRect(hwnd, &wr);
            self->m_x = wr.left;
            self->m_y = wr.top;
            // Re-snapshot the frosted-glass backdrop shortly after the
            // window settles. SetTimer resets the countdown, so a continuous
            // move/resize only triggers one capture once it stops.
            SetTimer(hwnd, 2, 150, nullptr);
        }
        return DefWindowProc(hwnd, msg, wp, lp);
    }
    case WM_NCLBUTTONDOWN: {
        // Edge resize. DefWindowProc's size loop only works for top-level
        // windows, so for our desktop-child fences we run it manually:
        // remember the starting rect/cursor and follow WM_MOUSEMOVE.
        if (!self) return DefWindowProc(hwnd, msg, wp, lp);
        int code = (int)wp;
        if (code >= HTLEFT && code <= HTBOTTOMRIGHT) {
            int mask = 0;
            if (code == HTLEFT || code == HTTOPLEFT || code == HTBOTTOMLEFT)      mask |= 1;
            if (code == HTRIGHT || code == HTTOPRIGHT || code == HTBOTTOMRIGHT)   mask |= 2;
            if (code == HTTOP || code == HTTOPLEFT || code == HTTOPRIGHT)         mask |= 4;
            if (code == HTBOTTOM || code == HTBOTTOMLEFT || code == HTBOTTOMRIGHT) mask |= 8;
            POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };   // screen coords
            RECT wr; GetWindowRect(hwnd, &wr);
            HWND parent = GetParent(hwnd);
            if (parent) {                   // screen → parent-client
                ScreenToClient(parent, &pt);
                POINT a{ wr.left, wr.top }, b{ wr.right, wr.bottom };
                ScreenToClient(parent, &a);
                ScreenToClient(parent, &b);
                wr = { a.x, a.y, b.x, b.y };
            }
            self->m_resizeMask = mask;
            self->m_resizeHT = code;      // keep this sizing shape for the drag
            self->m_resizeStart = wr;
            self->m_resizePtX = pt.x;
            self->m_resizePtY = pt.y;
            SetCapture(hwnd);
            SetCursor(LoadCursorW(nullptr, CursorForHT(code)));
            return 0;
        }
        return DefWindowProc(hwnd, msg, wp, lp);
    }
    case WM_LBUTTONDOWN: {
        if (!self) return 0;
        // Le clic dans une zone reprend le mode « toutes au premier plan » du
        // tray. Envoi synchrone avant de créer un geste : le owner peut ainsi
        // détacher les zones sans invalider le drag qui va commencer.
        if (Owner() && !self->m_renaming && self->m_renameIcon < 0)
            SendMessageW(Owner(), WM_FENCE_RAISE, (WPARAM)hwnd, 0);
        int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
        // Clicking anywhere on the fence claims the keyboard: F2 renames the
        // selection, Ctrl+C/X/V move icons around.
        self->TakeKeyboardFocus();
        self->m_titleFocus = false;
        if (self->m_renaming && my < (int)self->m_render->Appearance().titleH) {
            // Le clic positionne le curseur à l'index de caractère le plus
            // proche, sans quitter le renommage ni déplacer la zone.
            int arrowL = (int)(self->m_render->Width() - self->m_render->Appearance().titleH);
            if (mx >= arrowL) return 0;
            self->m_titleRenameCaret = (size_t)self->m_render->TitleCaretFromX(
                self->m_renameBuf, (float)mx);
            self->m_titleRenameSelectAll = false;
            self->m_cursorVisible = true;
            self->Redraw();
            return 0;
        }

        // List-mode scrollbar hit test (before icon/chevron/move handling)
        float maxS = self->ListMaxScroll();
        if (maxS > 0) {
            const auto& app = self->m_render->Appearance();
            float bt = self->ContentTop();
            float w = (float)self->m_render->Width();
            float h = (float)self->m_render->Height();
            float rowH = app.iconSize * 2.6f;
            float sbW = 6.0f, sbPad = 2.0f;
            float trackX = w - sbW - sbPad;
            if ((float)mx >= trackX && (float)my >= bt) {
                float trackH = h - bt - sbPad * 2;
                float totalH = (float)self->VisibleCount() * rowH;
                float contentH = h - bt;
                float thumbH = (std::max)(20.0f, trackH * contentH / totalH);
                float thumbY = bt + sbPad + (self->m_listScroll / maxS) * (trackH - thumbH);
                if ((float)my < thumbY) {
                    self->m_listScroll -= contentH;
                    self->ClampListScroll();
                    self->Redraw();
                    return 0;
                } else if ((float)my > thumbY + thumbH) {
                    self->m_listScroll += contentH;
                    self->ClampListScroll();
                    self->Redraw();
                    return 0;
                } else {
                    self->m_scrollbarDrag = true;
                    self->m_scrollDragStartY = (float)my;
                    self->m_scrollDragStartOffset = self->m_listScroll;
                    SetCapture(hwnd);
                    return 0;
                }
            }
        }

        // A click inside the renaming icon's cell keeps the edit box alive;
        // anywhere else commits the rename first (Explorer behavior), then
        // the click acts normally. Committing matters for correctness: the
        // drag path below reorders m_icons, which would leave m_renameIcon
        // pointing at a different entry.
        if (self->m_renameIcon >= 0) {
            if (self->m_render->HitTestIconRename((float)mx, (float)my)) {
                self->m_iconRenameCaret = (std::min)(self->m_iconRenameBuf.size(),
                    self->m_render->IconRenameCaretFromX((float)mx));
                if (!(wp & MK_SHIFT)) self->m_iconRenameAnchor = self->m_iconRenameCaret;
                SetCapture(hwnd);
                self->m_iconRenameSelecting = GetCapture() == hwnd;
                self->m_cursorVisible = true;
                self->Redraw();
                return 0;
            }
            if (self->HitTestIcon(mx, my) == self->m_renameIcon) return 0;
            self->ExitIconRename(true);
        }

        if (!self->m_renaming && my < (int)self->m_render->Appearance().titleH) {
            // F2 now targets the zone title (see WM_KEYDOWN).
            self->m_titleFocus = true;
            // Top-right corner of the title bar = collapse/expand arrow.
            int arrowL = (int)(self->m_render->Width() - self->m_render->Appearance().titleH);
            if (mx >= arrowL) {
                self->m_chevronDown = true;
                self->m_chevronHover = true;
                SetCapture(hwnd);
                self->Redraw();
                return 0;
            }
            // Rest of the title bar → drag the whole fence. Manual capture
            // drag: DefWindowProc's HTCAPTION loop doesn't move child windows.
            self->m_moveOffX = mx;
            self->m_moveOffY = my;
            self->m_moving = true;
            SetCapture(hwnd);
            return 0;
        }
        // Search-box strip (mapped fences): focus the box on click, consume the event
        if (self && !self->m_renaming && self->IsMapped() &&
            my >= (int)self->m_render->Appearance().titleH &&
            my < (int)self->ContentTop()) {
            self->FocusSearch();
            return 0;
        }
        // Icon → select it and arm a drag inside the fence
        int hit = self->HitTestIcon(mx, my);
        if (hit >= 0) {
            std::wstring pressedPath = self->m_icons[hit].path;
            bool ctrl  = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            // Explorer selection rules: a plain press collapses to the icon
            // (unless it is already part of the selection, which is kept so
            // the whole group drags), Ctrl toggles one icon, Shift extends a
            // row-major range from the last anchor.
            if (shift && !self->m_selAnchorPath.empty()) {
                int ai = -1;
                for (int i = 0; i < (int)self->m_icons.size(); i++)
                    if (lstrcmpiW(self->m_icons[i].path.c_str(), self->m_selAnchorPath.c_str()) == 0) { ai = i; break; }
                self->SelectVisibleRange(ai, hit);
            } else if (ctrl) {
                auto& sel = self->m_selectedPaths;
                auto it = std::find_if(sel.begin(), sel.end(), [&](const std::wstring& p) {
                    return lstrcmpiW(p.c_str(), pressedPath.c_str()) == 0;
                });
                if (it != sel.end()) {
                    sel.erase(std::remove_if(sel.begin(), sel.end(), [&](const std::wstring& p) {
                        return lstrcmpiW(p.c_str(), pressedPath.c_str()) == 0;
                    }), sel.end());
                } else sel.push_back(pressedPath);
                self->m_selAnchorPath = pressedPath;
            } else {
                if (!self->IsPathSelected(pressedPath)) self->SelectOnly(hit);
                self->m_selAnchorPath = pressedPath;
            }
            if (!self->m_selectedPaths.empty()) self->ClaimSelection();
            // Bring the WHOLE selection to the front so it draws above the
            // rest while dragging. That reorders the vector, so re-locate
            // every index by path afterwards.
            self->BringSelectedToFront();
            self->m_dragGroup.clear();
            self->m_dragExcludes.clear();
            for (int i = 0; i < (int)self->m_icons.size(); i++) {
                if (!self->IsPathSelected(self->m_icons[i].path)) continue;
                self->m_dragGroup.push_back({ i, self->m_icons[i].x, self->m_icons[i].y });
                self->m_dragExcludes.push_back(i);
                if (self->m_icons[i].path == pressedPath) hit = i;
            }
            self->m_hoverIcon = hit;
            // Ctrl+click that removed the icon leaves nothing to drag.
            if (!self->IsPathSelected(pressedPath)) {
                self->m_dragIcon = -1;
                self->Redraw();
                return 0;
            }
            self->m_dragIcon = hit;         // the pressed icon leads the group
            self->m_dragDirX = 0;
            self->m_dragMoved = false;      // real drag starts past the
            self->m_dragGrabX = mx;         // system drag distance — a plain
            self->m_dragGrabY = my;         // click must not disturb anything
            self->m_dragHoverCell = self->CellOf(self->m_icons[hit]);
            SetCapture(hwnd);
            self->Redraw();
        } else {
            // Empty body → marquee multi-select (desktop style). The press
            // arms the band; the click/drag threshold in WM_MOUSEMOVE
            // decides whether it becomes a plain click (which clears the
            // selection) or a live rubber band. Ctrl keeps the current
            // selection and adds to it instead of replacing it.
            self->m_marquee = true;
            self->m_marqueeMoved = false;
            self->m_marqueeAdd = (wp & MK_CONTROL) != 0;
            if (self->m_marqueeAdd) {
                self->m_marqueeBase = self->m_selectedPaths;
            } else {
                self->m_marqueeBase.clear();
                self->ClearSelection();
                self->m_selAnchorPath.clear();
            }
            self->m_marqAX = self->m_marqCX = mx;
            self->m_marqAY = self->m_marqCY = my;
            SetCapture(hwnd);
            self->Redraw();
        }
        return 0;
    }
    case WM_MOUSEMOVE: {
        if (self && self->m_renameIcon >= 0 &&
            (self->m_iconRenameSelecting ||
             self->m_render->HitTestIconRename((float)GET_X_LPARAM(lp), (float)GET_Y_LPARAM(lp)))) {
            SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
            if (self->m_iconRenameSelecting) {
                self->m_iconRenameCaret = (std::min)(self->m_iconRenameBuf.size(),
                    self->m_render->IconRenameCaretFromX((float)GET_X_LPARAM(lp)));
                self->m_cursorVisible = true;
                self->Redraw();
            }
            return 0;
        }
        // Belt and suspenders alongside WM_SETCURSOR: mouse moves are routed
        // straight to this window, so setting the shape here works even if the
        // desktop list parent swallows WM_SETCURSOR. lParam is client coords.
        if (self) {
            int ht = self->m_resizeMask
                ? self->m_resizeHT
                : EdgeHit(hwnd, self->m_collapsed, self->m_autoHeight, GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            SetCursor(LoadCursorW(nullptr, CursorForHT(ht)));
        }
        // List-mode scrollbar thumb drag
        if (self && self->m_scrollbarDrag) {
            float dy = (float)GET_Y_LPARAM(lp) - self->m_scrollDragStartY;
            float maxS = self->ListMaxScroll();
            if (maxS > 0) {
                const auto& app = self->m_render->Appearance();
                float rowH = app.iconSize * 2.6f;
                float bt = self->ContentTop();
                float h = (float)self->m_render->Height();
                float sbPad = 2.0f;
                float trackH = h - bt - sbPad * 2;
                float totalH = (float)self->VisibleCount() * rowH;
                float contentH = h - bt;
                float thumbH = (std::max)(20.0f, trackH * contentH / totalH);
                float range = trackH - thumbH;
                if (range > 0) {
                    self->m_listScroll = self->m_scrollDragStartOffset + (dy / range) * maxS;
                    self->ClampListScroll();
                    self->Redraw();
                }
            }
            return 0;
        }

        // Hover plate (Explorer style). No capture is active in this branch,
        // so re-arm leave tracking on every move and hit-test the cursor.
        if (self && !self->m_collapsed && !self->m_moving &&
            !self->m_resizeMask && self->m_dragIcon < 0 && !self->m_marquee) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            TrackMouseEvent(&tme);
            int h = self->HitTestIcon(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (h != self->m_hoverIcon) {
                self->m_hoverIcon = h;
                self->Redraw();
            }
        }
        // Chevron hover. Works expanded AND collapsed (the arrow is the only
        // control a collapsed fence has), and also while the button is
        // pressed — capture keeps the moves coming here, so the plate follows
        // the cursor on and off the button (under-capture coordinates may be
        // negative, hence the explicit >= 0 checks).
        if (self && !self->m_renaming && !self->m_moving &&
            !self->m_resizeMask && self->m_dragIcon < 0 && !self->m_marquee) {
            int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
            int th = (int)self->m_render->Appearance().titleH;
            int arrowL = (int)(self->m_render->Width() - self->m_render->Appearance().titleH);
            bool in = my >= 0 && my < th && mx >= arrowL;
            if (in != self->m_chevronHover) {
                self->m_chevronHover = in;
                self->Redraw();
            }
        }
        if (self && self->m_marquee) {
            int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
            if (!self->m_marqueeMoved) {
                // The same click/drag discrimination icon drags use: a press
                // that never travels the system drag distance stays a plain
                // click (settled in WM_LBUTTONUP).
                int t = GetSystemMetrics(SM_CXDRAG);
                if (abs(mx - self->m_marqAX) < t && abs(my - self->m_marqAY) < t)
                    return 0;
                self->m_marqueeMoved = true;
            }
            self->m_marqCX = mx;
            self->m_marqCY = my;
            self->UpdateMarqueeSelection();
            self->Redraw();
            return 0;
        }
        if (self && self->m_moving) {
            // Cursor to parent-client coords, keep the grabbed offset
            POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ClientToScreen(hwnd, &p);
            HWND parent = GetParent(hwnd);
            if (parent) ScreenToClient(parent, &p);
            // Alignment grid: quantize the fence origin so zones dragged
            // anywhere line up on the same rows/columns (shared with resize).
            int step = SnapStepPx();
            int nx = SnapToGrid(p.x - self->m_moveOffX, step);
            int ny = SnapToGrid(p.y - self->m_moveOffY, step);
            SetWindowPos(hwnd, nullptr, nx, ny,
                0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        if (self && self->m_resizeMask) {
            POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
            ClientToScreen(hwnd, &p);
            HWND parent = GetParent(hwnd);
            if (parent) ScreenToClient(parent, &p);
            int dx = p.x - self->m_resizePtX;
            int dy = p.y - self->m_resizePtY;
            RECT r = self->m_resizeStart;
            if (self->m_resizeMask & 1) r.left   += dx;
            if (self->m_resizeMask & 2) r.right  += dx;
            if (self->m_resizeMask & 4) r.top    += dy;
            if (self->m_resizeMask & 8) r.bottom += dy;
            // Same alignment grid as fence moves: only the edges the user is
            // dragging are quantized, the opposite side stays where it was.
            int step = SnapStepPx();
            if (self->m_resizeMask & 1) r.left   = SnapToGrid(r.left, step);
            if (self->m_resizeMask & 2) r.right  = SnapToGrid(r.right, step);
            if (self->m_resizeMask & 4) r.top    = SnapToGrid(r.top, step);
            if (self->m_resizeMask & 8) r.bottom = SnapToGrid(r.bottom, step);
            // Enforce a sane minimum so the fence can't vanish
            int th  = (int)(self->m_render->Appearance().titleH + 0.5f);
            int minW = (int)(120.0f * DpiScale() + 0.5f);
            int minH = th + (int)(40.0f * DpiScale() + 0.5f);
            if (r.right - r.left < minW) {
                if (self->m_resizeMask & 1) r.left = r.right - minW;
                else                        r.right = r.left + minW;
            }
            if (r.bottom - r.top < minH) {
                if (self->m_resizeMask & 4) r.top = r.bottom - minH;
                else                        r.bottom = r.top + minH;
            }
            SetWindowPos(hwnd, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        if (self && self->m_dragIcon >= 0) {
            int mx = GET_X_LPARAM(lp), my = GET_Y_LPARAM(lp);
            if (!self->m_dragMoved) {
                // Explorer's click/drag discrimination: an icon press only
                // becomes a drag once the cursor travels the system drag
                // distance. Until then the icons stay put (click = select).
                int t = GetSystemMetrics(SM_CXDRAG);
                if (abs(mx - self->m_dragGrabX) < t &&
                    abs(my - self->m_dragGrabY) < t)
                    return 0;
                self->m_dragMoved = true;
                // Remember where the icons sat before the group (and the
                // bystanders it pushes) started moving.
                s_pendingDragUndo = CaptureUndo({ hwnd });
                // Stale overlaps under the lifted group resolve at drag
                // start — squatters are pushed to the nearest free cells.
                self->PushGroupOut();
            }
            // Once the cursor leaves the fence, hand the gesture to the shell:
            // another fence (or Explorer/desktop) can then take the item.
            // Returning into this fence and dropping is still handled by our
            // own drop target, which treats it as an in-place move.
            RECT rc; GetClientRect(hwnd, &rc);
            POINT cur{ mx, my };
            if (!PtInRect(&rc, cur)) {
                self->BeginShellDrag();
                return 0;
            }
            // The whole selection rides ONE shared delta (Explorer group
            // drag). For a single-icon selection this is exactly the old
            // offset-follow behavior.
            float dx = (float)(mx - self->m_dragGrabX);
            float dy = (float)(my - self->m_dragGrabY);
            for (const auto& d : self->m_dragGroup) {
                if (d.idx < 0 || d.idx >= (int)self->m_icons.size()) continue;
                float nx = d.x + dx, ny = d.y + dy;
                self->ClampIconPos(nx, ny);
                self->m_icons[d.idx].x = floorf(nx + 0.5f);   // whole pixels
                self->m_icons[d.idx].y = floorf(ny + 0.5f);
            }
            // Une mutation externe ne doit jamais laisser un ancien index être
            // déréférencé. On abandonne le geste plutôt que de déplacer une
            // icône qui ne correspond plus à celui qui avait été saisi.
            if (self->m_dragIcon >= (int)self->m_icons.size()) {
                self->m_dragIcon = -1;
                self->m_dragHoverCell = -1;
                self->m_dragGroup.clear();
                self->m_dragExcludes.clear();
                self->m_dragMoved = false;
                s_pendingDragUndo.clear();
                ReleaseCapture();
                self->Redraw();
                if (self->m_refreshPending) self->RefreshFromSource();
                return 0;
            }
            // Push-aside: whenever the pressed icon enters a new cell, sweep
            // every cell the group now covers — bystanders flow out of the
            // way mid-drag, along the row in the drag's direction.
            int hovered = self->CellOf(self->m_icons[self->m_dragIcon]);
            if (hovered != self->m_dragHoverCell) {
                FenceWindow::IconGrid g = self->GetIconGrid();
                int dc = (hovered % g.cols) - (self->m_dragHoverCell % g.cols);
                if (dc != 0) self->m_dragDirX = dc > 0 ? 1 : -1;
                self->m_dragHoverCell = hovered;
                self->PushGroupOut();
            }
            self->Redraw();
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        if (!self) return 0;
        if (self->m_iconRenameSelecting) {
            self->m_iconRenameCaret = (std::min)(self->m_iconRenameBuf.size(),
                self->m_render->IconRenameCaretFromX((float)GET_X_LPARAM(lp)));
            self->m_iconRenameSelecting = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            self->Redraw();
            return 0;
        }
        if (self->m_scrollbarDrag) {
            self->m_scrollbarDrag = false;
            ReleaseCapture();
            return 0;
        }
        if (self->m_chevronDown) {
            self->m_chevronDown = false;
            ReleaseCapture();
            POINT p; GetCursorPos(&p); ScreenToClient(hwnd, &p);
            int th = (int)self->m_render->Appearance().titleH;
            int arrowL = (int)(self->m_render->Width() - self->m_render->Appearance().titleH);
            bool inside = p.y >= 0 && p.y < th && p.x >= arrowL;
            self->m_chevronHover = inside;
            if (inside) self->ToggleCollapse();
            else        self->Redraw();
            return 0;
        }
        bool wasBusy = self->m_dragIcon >= 0 || self->m_moving ||
                       self->m_resizeMask || self->m_marquee;
        if (self->m_marquee) {
            // A press that never passed the drag threshold was a plain click
            // on empty ground — the selection was already cleared at press
            // time (additive mode left it alone). A real sweep keeps the
            // band's final selection. Either way: drop the band's state.
            self->m_marquee = false;
            self->m_marqueeMoved = false;
            self->m_marqueeAdd = false;
            self->m_marqueeBase.clear();
            self->Redraw();   // erase the rubber band
        }
        if (self->m_dragIcon >= 0) {
            // Mouse capture routed every move to the drag path, so the hover
            // plate is stale — re-derive it from the live cursor before the
            // settle redraw paints the final frame.
            POINT p; GetCursorPos(&p); ScreenToClient(hwnd, &p);
            self->m_hoverIcon = self->HitTestIcon(p.x, p.y);
            self->SettleDragGroup();
        }
        bool geomChanged = self->m_moving || self->m_resizeMask;
        self->m_moving = false;
        self->m_resizeMask = 0;
        if (wasBusy) ReleaseCapture();
        if (geomChanged) Config::MarkDirty();   // fence moved / resized
        if (self->m_refreshPending) self->RefreshFromSource();
        return 0;
    }
    case WM_CAPTURECHANGED: {
        // Capture stolen mid-gesture: settle the group instead of leaving it
        // overlapping somebody, and drop any half-drawn rubber band. (Our own
        // ReleaseCapture in WM_LBUTTONUP gets here with the drag/marquee
        // state already cleared — no double settle.)
        if (self) {
            self->m_scrollbarDrag = false;
            self->m_iconRenameSelecting = false;
            if (self->m_chevronDown) {   // press disarmed without a release
                self->m_chevronDown = false;
                self->Redraw();
            }
            if (self->m_dragIcon >= 0) self->SettleDragGroup();
            if (self->m_marquee) {
                self->m_marquee = false;
                self->m_marqueeMoved = false;
                self->m_marqueeAdd = false;
                self->m_marqueeBase.clear();
                self->Redraw();
            }
            if (self->m_moving || self->m_resizeMask) Config::MarkDirty();
            self->m_moving = false;
            self->m_resizeMask = 0;
            if (self->m_refreshPending) self->RefreshFromSource();
        }
        return 0;
    }
    case WM_MOUSELEAVE: {
        // Cursor left the fence: drop the hover states. (While a capture is
        // active — drag/move/resize/chevron press — leave notifications are
        // suppressed.)
        if (self && self->m_dragIcon < 0 &&
            !self->m_moving && !self->m_resizeMask && !self->m_marquee) {
            bool dirty = false;
            if (self->m_hoverIcon >= 0) { self->m_hoverIcon = -1;       dirty = true; }
            if (self->m_chevronHover)   { self->m_chevronHover = false; dirty = true; }
            if (dirty) self->Redraw();
        }
        return 0;
    }
    case WM_LBUTTONDBLCLK: {
        if (!self) return 0;
        int mx = GET_X_LPARAM(lp);
        int my = GET_Y_LPARAM(lp);
        if (self->m_renameIcon >= 0 && self->m_render->HitTestIconRename((float)mx, (float)my)) {
            self->m_iconRenameAnchor = 0;
            self->m_iconRenameCaret = self->m_iconRenameBuf.size();
            self->Redraw();
            return 0;
        }
        if (my < (int)self->m_render->Appearance().titleH) {
            // Ignore the collapse-arrow box so it doesn't trigger a rename
            int arrowL = (int)(self->m_render->Width() - self->m_render->Appearance().titleH);
            if (mx >= arrowL) return 0;
            if (!self->m_renaming) self->EnterRename();
            // Ne pas rappeler EnterRename ici : le brouillon en cours doit
            // survivre au double-clic qui sélectionne tout le texte.
            self->m_titleRenameCaret = self->m_renameBuf.size();
            self->m_titleRenameSelectAll = true;
            self->m_cursorVisible = false;
            self->Redraw();
            return 0;
        }
        // Search-box strip: no action on double-click
        if (self->IsMapped() && my < (int)self->ContentTop()) return 0;
        // Double-click on an icon → open it
        int hit = self->HitTestIcon(mx, my);
        if (hit >= 0) self->OpenIcon(self->m_icons[hit].path);
        return 0;
    }
    case WM_RBUTTONUP: {
        // Un menu ou une de ses commandes ne doit jamais réordonner les index
        // pendant qu'un geste souris est actif.
        if (self && self->HasActiveGesture()) return 0;
        NestedOperationGuard nestedGuard;
        POINT pt{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ClientToScreen(hwnd, &pt);
        POINT cli{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };

        // Detect which icon was clicked (same geometry as rendering)
        int iconHit = -1;
        if (self && !self->m_icons.empty())
            iconHit = self->HitTestIcon(cli.x, cli.y);
        std::wstring clickedPath;
        if (self && iconHit >= 0) clickedPath = self->m_icons[iconHit].path;

        // Right-click selects too, so the menu appears over the selection
        // plate exactly like the Explorer desktop. A press on an icon that is
        // ALREADY selected keeps the whole multi-selection (Explorer keeps the
        // group intact so the menu verbs apply to every member); otherwise
        // the selection collapses to the pressed icon.
        if (self && iconHit >= 0) {
            if (!self->IsPathSelected(self->m_icons[iconHit].path))
                self->SelectOnly(iconHit);
            self->ClaimSelection();
            self->m_hoverIcon = iconHit;
            self->Redraw();
        }

        // Remove icon `idx`, repairing selection/hover bookkeeping.
        auto eraseIcon = [&](int idx) {
            if (!self || idx < 0 || idx >= (int)self->m_icons.size()) return;
            // Drop the removed path from the selection set so no entry
            // dangles pointing at a dead icon.
            auto& sel = self->m_selectedPaths;
            sel.erase(std::remove_if(sel.begin(), sel.end(), [&](const std::wstring& p) {
                return lstrcmpiW(p.c_str(), self->m_icons[idx].path.c_str()) == 0;
            }), sel.end());
                        self->m_icons.erase(self->m_icons.begin() + idx);
                        self->m_render->RetainFileIcons(self->m_icons);
            if (self->m_hoverIcon == idx)      self->m_hoverIcon = -1;
            else if (self->m_hoverIcon > idx)  self->m_hoverIcon--;
            if (self->SearchActive()) self->RebuildFilter();
            self->ApplyAutoHeight();
            self->Redraw();
            Config::MarkDirty();
        };

        // Icon → show the real Explorer context menu (Open / Cut / Copy /
        // Delete / Properties …) with our fence-only verb appended.
        if (self && iconHit >= 0) {
            // The menu runs a nested message loop: a folder watcher refresh
            // can reorder m_icons while it is open, so every post-menu action
            // re-locates the entry by path instead of trusting iconHit.
            const std::wstring shellPath = clickedPath;
            const std::wstring shellName = self->m_icons[iconHit].name;
            auto indexOfPath = [&](const std::wstring& p) {
                for (int i = 0; i < (int)self->m_icons.size(); i++)
                    if (lstrcmpiW(self->m_icons[i].path.c_str(), p.c_str()) == 0)
                        return i;
                return -1;
            };
            int selCount = (int)self->m_selectedPaths.size();
            bool invoked = false, removeChosen = false, renameChosen = false,
                 deleteChosen = false, openChosen = false;
            if (RunShellContextMenu(hwnd, shellPath, shellName, selCount,
                                    self->IsMapped(), pt,
                                    invoked, removeChosen, renameChosen, deleteChosen, openChosen)) {
                if (openChosen) {
                    self->OpenIcon(shellPath);
                } else if (renameChosen) {
                    // Rename right here in the fence instead of letting the
                    // shell rename the desktop/Explorer copy.
                    int idx = indexOfPath(shellPath);
                    if (idx >= 0) {
                        self->SelectOnly(idx);
                        self->EnterIconRename(idx);
                    }
                } else if (removeChosen) {
                    auto undo = CaptureUndo({ hwnd });
                    if (self->ConfirmRemoveFromZone(selCount)) {
                        if (selCount > 1) {
                            auto sel = self->m_selectedPaths;   // erased in place
                            self->RemoveIconsByPath(sel);
                        } else {
                            int idx = indexOfPath(shellPath);
                            if (idx >= 0) eraseIcon(idx);
                        }
                        CommitUndo(L"Retirer de la zone", std::move(undo));
                    }
                } else if (deleteChosen) {
                    self->DeleteSelectedIcons();
                } else if (invoked) {
                    // If the shell command got rid of the file (e.g. Delete),
                    // don't leave a dangling icon behind in the fence.
                    if (GetFileAttributesW(shellPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
                        InvalidateUndoHistory();
                        int idx = indexOfPath(shellPath);
                        if (idx >= 0) eraseIcon(idx);
                    }
                }
                return 0;
            }
            // Shell menu unavailable — fall through to the fence menu below.
        }

        // Fence-level menu (background, or fallback when the shell menu fails)
        HMENU menu = CreatePopupMenu();
        if (iconHit >= 0 && self) {
            if (!self->IsMapped()) AppendMenuW(menu, MF_STRING, 18, L"Ouvrir");
            int selCount = (int)self->m_selectedPaths.size();
            std::wstring rm = selCount > 1
                ? L"Retirer " + std::to_wstring(selCount) + L" éléments"
                : std::wstring(L"Retirer") + L" \"" + self->m_icons[iconHit].name + L"\"";
            AppendMenuW(menu, MF_STRING, 3, rm.c_str());
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }

        AppendMenuW(menu, MF_STRING, 1, L"Renommer");
        AppendMenuW(menu, MF_STRING, 4, L"Paramètres d'apparence…");
        AppendMenuW(menu, MF_STRING, 17, L"Nouvelle zone");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        // Explorer's own "Nouveau" submenu, queried straight into the fence menu.
        // Mapped fences create into their folder; unmapped ones point the
        // handler at the desktop PIDL itself so the entries match the system
        // desktop menu exactly (e.g. "Raccourci").
        PIDLIST_ABSOLUTE pidlNewFolder = nullptr;
        if (self && self->IsMapped())
            SHParseDisplayName(self->m_sourceFolder.c_str(), nullptr,
                               &pidlNewFolder, 0, nullptr);
        else if (FAILED(SHGetSpecialFolderLocation(nullptr, CSIDL_DESKTOP,
                                                   &pidlNewFolder)))
            pidlNewFolder = nullptr;
        CComPtr<IContextMenu> spNewCM;
        UINT newMenuPos = 0;
        bool newMenuAdded = false;
        if (pidlNewFolder &&
            SUCCEEDED(CreateNewMenuHandler(pidlNewFolder, &spNewCM))) {
            newMenuPos = (UINT)GetMenuItemCount(menu);
            HRESULT hrQ = spNewCM->QueryContextMenu(menu, newMenuPos,
                    (UINT)kCmdNewFirst, 0x7FFF, CMF_NORMAL);
            if (SUCCEEDED(hrQ)) {
                // The handler fills its submenu lazily on WM_INITMENUPOPUP —
                // the same message Explorer forwards before showing it.
                HMENU hNewSub = GetSubMenu(menu, newMenuPos);
                if (hNewSub) {
                    CComPtr<IContextMenu3> cm3;
                    CComPtr<IContextMenu2> cm2;
                    spNewCM->QueryInterface(IID_PPV_ARGS(&cm3));
                    spNewCM->QueryInterface(IID_PPV_ARGS(&cm2));
                    LRESULT lr = 0;
                    if (cm3)      cm3->HandleMenuMsg2(WM_INITMENUPOPUP, (WPARAM)hNewSub, 0, &lr);
                    else if (cm2) cm2->HandleMenuMsg(WM_INITMENUPOPUP, (WPARAM)hNewSub, 0);
                }
                newMenuAdded = true;
                s_activeNewCM = spNewCM;
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            } else {
                spNewCM.Release();
            }
        }

        AppendMenuW(menu, MF_STRING, 2, L"Supprimer la zone");

        // Sort-by submenu. Mapped fences sort the folder listing by any
        // column; plain fences only have the icon names to sort on.
        if (self && !self->m_sourceFolder.empty()) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            HMENU sortMenu = CreatePopupMenu();
            auto addSortItem = [&](UINT id, int col, const wchar_t* label) {
                UINT flags = MF_STRING;
                if (self->m_sortColumn == col) flags |= MF_CHECKED;
                AppendMenuW(sortMenu, flags, id, label);
            };
            addSortItem(10, 0, L"Nom");
            addSortItem(11, 1, L"Date de modification");
            addSortItem(12, 3, L"Type");
            addSortItem(13, 2, L"Taille");
            AppendMenuW(sortMenu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(sortMenu, MF_STRING | (self->m_sortAscending ? MF_CHECKED : 0),
                        14, L"Croissant");
            AppendMenuW(sortMenu, MF_STRING | (!self->m_sortAscending ? MF_CHECKED : 0),
                        15, L"Décroissant");
            AppendMenuW(menu, MF_POPUP, (UINT_PTR)sortMenu,
                        L"Trier par");
        } else if (self) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 16, L"Trier par nom");
        }

        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 5, L"Associer un dossier…");
        if (self && !self->m_sourceFolder.empty())
            AppendMenuW(menu, MF_STRING, 6, L"Dissocier le dossier");

        // Fluent glyph icons. The set owns the HBITMAPs until the menu
        // interaction below has fully returned (MIIM_BITMAP is by reference).
        GlyphBitmapSet glyphs;
        {
            int gsz = MenuGlyphSizePx();
            auto icon = [&](UINT id, MenuGlyph g) {
                HBITMAP b = glyphs.add(g, gsz);
                if (!b) return;
                MENUITEMINFOW mii = { sizeof(mii) };
                mii.fMask = MIIM_BITMAP;
                mii.hbmpItem = b;
                SetMenuItemInfoW(menu, id, FALSE, &mii);
            };
            if (iconHit >= 0) icon(3, MenuGlyph::Remove);
            icon(1, MenuGlyph::Pencil);    // Rename
            icon(4, MenuGlyph::Sliders);   // Appearance Settings
            icon(17, MenuGlyph::Grid);     // New Fence
            // The New popup is addressed by position: the shell inserts it
            // without a command id of its own.
            if (newMenuAdded) {
                HBITMAP b = glyphs.add(MenuGlyph::Plus, gsz);
                if (b) {
                    MENUITEMINFOW mii = { sizeof(mii) };
                    mii.fMask = MIIM_BITMAP;
                    mii.hbmpItem = b;
                    SetMenuItemInfoW(menu, newMenuPos, TRUE, &mii);
                }
            }
            icon(2, MenuGlyph::Trash);     // Delete Fence
            icon(5, MenuGlyph::Folder);    // Map Folder
            if (self && !self->m_sourceFolder.empty())
                icon(6, MenuGlyph::Remove); // Unmap Folder
        }

        SetForegroundWindow(hwnd);
        // Prefer the Win11 Fluent rendering; -1 means it could not be built
        // (empty model / D2D failure) → classic menu, the same fallback the
        // shell icon menu uses. The Fluent loop swallows the dismiss click,
        // which is exactly what a context menu must do over a surface where
        // a stray press would otherwise start a fence drag.
        int cmd = FluentMenu::Run(hwnd, menu, pt);
        if (cmd < 0)
            cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                pt.x, pt.y, 0, hwnd, nullptr);

        if (self) {
            switch (cmd) {
            case 1: self->EnterRename(); break;
            case 2:
                if (s_owner)
                    PostMessage(s_owner, WM_FENCE_DELETE, (WPARAM)hwnd, 0);
                break;
            case 3: {
                auto undo = CaptureUndo({ hwnd });
                int n = (std::max)(1, (int)self->m_selectedPaths.size());
                if (self->ConfirmRemoveFromZone(n)) {
                    if (n > 1) {
                        auto sel = self->m_selectedPaths;
                        self->RemoveIconsByPath(sel);
                    } else if (!clickedPath.empty()) {
                        // Le watcher a pu réordonner la liste pendant le menu :
                        // ne jamais réutiliser l'index d'avant la boucle modale.
                        self->RemoveIconsByPath(std::vector<std::wstring>{ clickedPath });
                    }
                    CommitUndo(L"Retirer de la zone", std::move(undo));
                }
                break;
            }
            case 4: SettingsPanel::Run(self); break;
            case 18: self->OpenIcon(clickedPath); break;
            case 17:
                if (s_owner)
                    PostMessage(s_owner, WM_FENCE_NEW, (WPARAM)hwnd, 0);
                break;
            case 5: {
                CComPtr<IFileOpenDialog> pDlg;
                if (SUCCEEDED(pDlg.CoCreateInstance(CLSID_FileOpenDialog))) {
                    pDlg->SetOptions(FOS_PICKFOLDERS | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR);
                    if (SUCCEEDED(pDlg->Show(hwnd))) {
                        CComPtr<IShellItem> psi;
                        if (SUCCEEDED(pDlg->GetResult(&psi))) {
                            LPWSTR path = nullptr;
                            if (SUCCEEDED(psi->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                                int res = MessageBoxW(hwnd,
                                    L"L'association d'un dossier effacera le contenu actuel de la zone. Continuer ?",
                                    L"Associer un dossier",
                                    MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2);
                                if (res == IDYES) {
                                    self->GetRender().Appearance().displayMode = 1;
                                    self->GetRender().RebuildStyles();
                                    self->m_loading = true;
                                    self->Redraw();
                                    // Force paint before blocking enumeration
                                    self->GetRender().BeginDraw();
                                    self->GetRender().EndDraw();
                                    self->GetRender().Present(self->m_hwnd, self->m_x, self->m_y);
                                    self->MapToFolder(path);
                                    self->m_loading = false;
                                }
                                CoTaskMemFree(path);
                            }
                        }
                    }
                }
                break;
            }
            case 6: self->UnmapFolder(); break;
            case 10: case 11: case 12: case 13: {
                // Column IDs map: 10=Name(0), 11=Date(1), 12=Type(3), 13=Size(2)
                static const int colMap[] = { 0, 1, 3, 2 };
                int col = colMap[cmd - 10];
                bool natAsc = (col == 0 || col == 3);   // Name/Type default ascending
                self->SetSort(col, natAsc);
                break;
            }
            case 14: self->SetSort(self->m_sortColumn, true); break;
            case 15: self->SetSort(self->m_sortColumn, false); break;
            case 16: {
                // Plain fence: no folder listing to re-enumerate, so sort the
                // icon entries in place by (logical) display name and re-seat
                // them on the grid. The new positions are what gets saved.
                self->SortIconsByName();
                break;
            }
            default:
                // An entry from the shell "Nouveau" submenu: hand it back to the
                // handler, which creates the file in the target folder.
                if (cmd > kCmdNewFirst && cmd <= 0x7FFF && spNewCM && self) {
                    std::wstring targetDir = self->m_sourceFolder;
                    if (targetDir.empty()) {
                        wchar_t buf[MAX_PATH] = {};
                        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY,
                                                       nullptr, 0, buf)))
                            targetDir = buf;
                    }
                    std::vector<std::wstring> before, after;
                    SnapshotFolderNames(targetDir, before);
                    CMINVOKECOMMANDINFO ici = {};
                    ici.cbSize = sizeof(ici);
                    ici.hwnd = hwnd;
                    ici.lpVerb = MAKEINTRESOURCEA(cmd - kCmdNewFirst);
                    ici.nShow = SW_SHOWNORMAL;
                    spNewCM->InvokeCommand(&ici);
                    SnapshotFolderNames(targetDir, after);
                    std::wstring newPath;
                    for (const auto& n : after) {
                        if (std::find(before.begin(), before.end(), n) == before.end()) {
                            newPath = targetDir + L"\\" + n;
                            break;
                        }
                    }
                    if (!newPath.empty()) {
                        if (self->IsMapped()) {
                            // The watcher re-enumerates on its own; refresh
                            // synchronously so the new file is visible and
                            // can enter rename mode right away.
                            self->ClearSearch();
                            self->RefreshFromSource();
                        } else {
                            self->AddIcon(newPath.substr(newPath.find_last_of(L'\\') + 1),
                                          newPath, (float)cli.x, (float)cli.y);
                        }
                        for (int i = 0; i < (int)self->m_icons.size(); i++) {
                            if (lstrcmpiW(self->m_icons[i].path.c_str(), newPath.c_str()) == 0) {
                                self->SelectOnly(i);
                                self->EnterIconRename(i);
                                break;
                            }
                        }
                    }
                }
                break;
            }
        }
        // Destroy only after dispatch: the shell "Nouveau" handler keeps its
        // cached submenu alive until InvokeCommand runs — destroying the
        // menu first makes it fail with E_FAIL.
        DestroyMenu(menu);
        s_activeNewCM = nullptr;
        if (pidlNewFolder) CoTaskMemFree(pidlNewFolder);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (!self) return 0;
        float maxS = self->ListMaxScroll();
        if (maxS <= 0) return 0;
        float rowH = self->m_render->Appearance().iconSize * 2.6f;
        int steps = GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA;
        self->m_listScroll -= steps * rowH * 3;
        self->ClampListScroll();
        self->Redraw();
        return 0;
    }
    case WM_CHAR:
        // La saisie ne doit pas reconfigurer le filtre ou déplacer les icônes
        // pendant qu'un geste conserve leurs index.
        if (self && self->HasActiveGesture()) return 0;
        if (self && self->m_renaming && wp >= 32) {
            if (self->m_titleRenameSelectAll) {
                self->m_renameBuf.clear();
                self->m_titleRenameCaret = 0;
                self->m_titleRenameSelectAll = false;
            }
            if (self->m_titleRenameCaret > self->m_renameBuf.size())
                self->m_titleRenameCaret = self->m_renameBuf.size();
            self->m_renameBuf.insert(self->m_titleRenameCaret, 1, (wchar_t)wp);
            self->m_titleRenameCaret++;
            self->m_cursorVisible = true;
            self->Redraw();
        } else if (self && self->m_renameIcon >= 0 && wp >= 32) {
            const wchar_t ch = (wchar_t)wp;
            self->ReplaceIconRenameSelection(std::wstring_view(&ch, 1));
            self->m_cursorVisible = true;
            self->Redraw();
        } else if (self && self->m_searchFocused) {
            if (wp == 0x08) {   // backspace
                if (!self->m_searchText.empty()) {
                    self->m_searchText.pop_back();
                    self->RebuildFilter();
                }
            } else if (wp >= 32) {
                self->m_searchText += (wchar_t)wp;
                self->RebuildFilter();
            }
        } else if (self && self->IsMapped() && wp >= 32) {
            self->FocusSearch();
            self->m_searchText += (wchar_t)wp;
            self->RebuildFilter();
        }
        return 0;

    case WM_KEYDOWN:
        // Suppr, F2, les flèches et les raccourcis éditoriaux sont suspendus
        // pendant un geste ; seul le relâchement souris termine cette phase.
        if (self && self->HasActiveGesture()) return 0;
        if (self && self->m_renaming) {
            auto& buf = self->m_renameBuf;
            auto& caret = self->m_titleRenameCaret;
            if (caret > buf.size()) caret = buf.size();
            if (wp == VK_RETURN) {
                self->ExitRename(true);
            } else if (wp == VK_ESCAPE) {
                self->ExitRename(false);
            } else if (wp == 'A' && (GetKeyState(VK_CONTROL) & 0x8000)) {
                caret = buf.size();
                self->m_titleRenameSelectAll = true;
                self->m_cursorVisible = false;
                self->Redraw();
            } else if (wp == VK_LEFT) {
                if (self->m_titleRenameSelectAll) { caret = 0; self->m_titleRenameSelectAll = false; }
                else if (caret > 0) caret--;
                self->m_cursorVisible = true;
                self->Redraw();
            } else if (wp == VK_RIGHT) {
                if (self->m_titleRenameSelectAll) { caret = buf.size(); self->m_titleRenameSelectAll = false; }
                else if (caret < buf.size()) caret++;
                self->m_cursorVisible = true;
                self->Redraw();
            } else if (wp == VK_HOME || wp == VK_END) {
                caret = wp == VK_HOME ? 0 : buf.size();
                self->m_titleRenameSelectAll = false;
                self->m_cursorVisible = true;
                self->Redraw();
            } else if (wp == VK_BACK) {
                if (self->m_titleRenameSelectAll) {
                    buf.clear(); caret = 0; self->m_titleRenameSelectAll = false;
                } else if (caret > 0) {
                    buf.erase(caret - 1, 1); caret--;
                }
                self->m_cursorVisible = true;
                self->Redraw();
            } else if (wp == VK_DELETE) {
                if (self->m_titleRenameSelectAll) {
                    buf.clear(); caret = 0; self->m_titleRenameSelectAll = false;
                } else if (caret < buf.size()) {
                    buf.erase(caret, 1);
                }
                self->m_cursorVisible = true;
                self->Redraw();
            }
        } else if (self && self->m_renameIcon >= 0) {
            auto& buf = self->m_iconRenameBuf;
            auto& caret = self->m_iconRenameCaret;
            auto& anchor = self->m_iconRenameAnchor;
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (wp == VK_RETURN) {
                self->ExitIconRename(true);
                return 0;
            } else if (wp == VK_ESCAPE) {
                self->ExitIconRename(false);
                return 0;
            } else if (ctrl && wp == 'A') {
                anchor = 0;
                caret = buf.size();
            } else if (ctrl && (wp == 'C' || wp == 'X')) {
                const size_t start = (std::min)(caret, anchor);
                const size_t length = (std::max)(caret, anchor) - start;
                if (length && CopyRenameText(hwnd, std::wstring_view(buf).substr(start, length)) && wp == 'X')
                    self->ReplaceIconRenameSelection({});
            } else if (ctrl && wp == 'V') {
                std::wstring pasted = PasteRenameText(hwnd);
                if (!pasted.empty()) self->ReplaceIconRenameSelection(pasted);
            } else if (wp == VK_BACK || wp == VK_DELETE) {
                if (anchor == caret) anchor = StepRenameCaret(buf, caret, wp == VK_DELETE);
                self->ReplaceIconRenameSelection({});
            } else if (wp == VK_LEFT || wp == VK_RIGHT) {
                const bool right = wp == VK_RIGHT;
                if (!shift && anchor != caret)
                    caret = right ? (std::max)(caret, anchor) : (std::min)(caret, anchor);
                else
                    caret = StepRenameCaret(buf, caret, right);
                if (!shift) anchor = caret;
            } else if (wp == VK_HOME || wp == VK_END) {
                caret = wp == VK_HOME ? 0 : buf.size();
                if (!shift) anchor = caret;
            } else {
                return 0;
            }
            self->m_cursorVisible = true;
            self->Redraw();
        } else if (self && self->m_searchFocused) {
            if (wp == VK_ESCAPE) { self->ClearSearch(); }
        } else if (self && wp == VK_F2) {
            // Explorer style: rename the selected entry. With no selection,
            // or when the last click was on the title bar, rename the zone.
            int idx = self->SelectedIndex();
            if (!self->m_titleFocus && idx >= 0)
                self->EnterIconRename(idx);
            else
                self->EnterRename();
        } else if (self && wp == VK_DELETE) {
            // Delete key = the zone's delete verb, always confirmed: entries
            // only for a normal fence, real files for a folder-mapped one.
            if (self->IsMapped()) {
                self->DeleteSelectedIcons();
            } else if (!self->m_selectedPaths.empty()) {
                auto undo = CaptureUndo({ hwnd });
                int n = (int)self->m_selectedPaths.size();
                if (self->ConfirmRemoveFromZone(n)) {
                    auto sel = self->m_selectedPaths;
                    self->RemoveIconsByPath(sel);
                    CommitUndo(L"Retirer de la zone", std::move(undo));
                }
            }
        } else if (self && wp == VK_ESCAPE) {
            if (!self->m_selectedPaths.empty()) { self->ClearSelection(); self->Redraw(); }
        } else if (self && wp == VK_RETURN) {
            self->OpenSelection();
        } else if (self && !(GetKeyState(VK_CONTROL) & 0x8000) &&
                   (wp == VK_LEFT || wp == VK_RIGHT || wp == VK_UP || wp == VK_DOWN ||
                    wp == VK_HOME || wp == VK_END || wp == VK_PRIOR || wp == VK_NEXT)) {
            self->m_titleFocus = false;   // keyboard selection takes over F2
            self->NavigateIcons((int)wp, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
        } else if (self && !self->m_searchFocused && !self->HasActiveGesture() &&
                   (GetKeyState(VK_CONTROL) & 0x8000) &&
                   (wp == 'C' || wp == 'X' || wp == 'V' || wp == 'A' ||
                    wp == 'Z' || wp == 'Y')) {
            if (wp == 'Z') {
                if (GetKeyState(VK_SHIFT) & 0x8000) Redo(); else Undo();
            } else if (wp == 'Y') {
                Redo();
            } else if (wp == 'V') {
                self->PasteClipboard();
            } else if (wp == 'A') {
                // Select all (only the visible entries while a search runs).
                self->m_titleFocus = false;
                self->m_selectedPaths.clear();
                for (int i = 0; i < (int)self->m_icons.size(); i++) {
                    if (self->SearchActive() &&
                        (i >= (int)self->m_filterBits.size() || !self->m_filterBits[i]))
                        continue;
                    self->m_selectedPaths.push_back(self->m_icons[i].path);
                }
                if (!self->m_selectedPaths.empty()) self->ClaimSelection();
                self->Redraw();
            } else {
                self->CopySelection(wp == 'X');
            }
        } else if (self && self->IsMapped() && wp == 'F' &&
                   (GetKeyState(VK_CONTROL) & 0x8000)) {
            self->FocusSearch();
        }
        return 0;

    case WM_KILLFOCUS:
        if (self) {
            if (self->m_renaming)
                self->ExitRename(false);
            else if (self->m_renameIcon >= 0)
                self->ExitIconRename(true);   // Explorer commits on focus loss
            else if (self->m_searchFocused) {
                self->m_searchFocused = false;
                self->m_cursorVisible = false;
                if (self->m_cursorTimer) { KillTimer(hwnd, 1); self->m_cursorTimer = 0; }
                if (s_focusAttachedThread) {
                    AttachThreadInput(GetCurrentThreadId(), s_focusAttachedThread, FALSE);
                    s_focusAttachedThread = 0;
                }
                self->Redraw();
            }
            // Plain click-focus (no rename/search session): release the
            // thread-input attachment now that the keyboard moved elsewhere.
            if (!self->m_renaming && self->m_renameIcon < 0 &&
                !self->m_searchFocused && s_focusAttachedThread) {
                AttachThreadInput(GetCurrentThreadId(), s_focusAttachedThread, FALSE);
                s_focusAttachedThread = 0;
            }
        }
        return 0;

    case WM_TIMER:
        if (!self) return 0;
        if (wp == 1 && (self->m_renaming || self->m_renameIcon >= 0 ||
                        self->m_searchFocused)) {
            self->m_cursorVisible = !self->m_cursorVisible;
            self->Redraw();
        } else if (wp == 2) {
            KillTimer(hwnd, 2);
            self->CaptureBackdrop();
        } else if (wp == 5) {
            KillTimer(hwnd, 5);
            self->RefreshFromSource();
        } else if (wp == 6) {
            KillTimer(hwnd, 6);
            RECT rc = {};
            GetClientRect(hwnd, &rc);
            UINT w = (UINT)(rc.right - rc.left), h = (UINT)(rc.bottom - rc.top);
            if (w > 0 && h > 0 && self->m_render->Resize(w, h)) {
                if (!self->m_collapsed) self->RelayoutIcons();
                else                    self->Redraw();
                self->ScheduleBackdropRefresh();
            } else {
                SetTimer(hwnd, 6, 1000, nullptr);
            }
        } else if (wp == kSourceWatchRetryTimer) {
            KillTimer(hwnd, kSourceWatchRetryTimer);
            self->StartSourceWatch();
        }
        return 0;

    case WM_FENCE_REFRESH:
        if (self && self->m_sourceWatchId != 0 &&
            self->m_sourceWatchId == static_cast<UINT_PTR>(lp)) {
            if (wp == 1) {
                self->StopSourceWatch();
                SetTimer(hwnd, kSourceWatchRetryTimer, kSourceWatchRetryMs, nullptr);
            } else {
                SetTimer(hwnd, 5, 500, nullptr);
            }
        }
        return 0;

    case WM_SHOWWINDOW:
        // Win+D ("Show desktop") hides every top-level window that is not
        // part of the shell's desktop tree. A fence belongs *on* the desktop,
        // so resist any hide we did not cause ourselves (m_appHidden is set
        // by Hide()). The re-show is posted, not done in-place: by the time
        // the posted message runs, the hide sweep has finished, so the fence
        // cannot be hidden a second time.
        // (lp != 0 means the hide came from a parent state change — as a
        // desktop child we get those legitimately; only fight direct hides.)
        if (self && !wp && !lp && !self->m_appHidden)
            PostMessage(hwnd, WM_FENCE_RESHOW, 0, 0);
        return 0;

    case WM_FENCE_RESHOW:
        if (self && !self->m_appHidden && !IsWindowVisible(hwnd))
            ShowWindow(hwnd, SW_SHOWNA);   // don't steal focus from the desktop
        return 0;

    case WM_SYSCOMMAND:
        // Win+M minimizes every window; a toolwindow fence has no taskbar
        // button to bring it back, so simply refuse to minimize.
        if ((wp & 0xFFF0) == SC_MINIMIZE) return 0;
        return DefWindowProc(hwnd, msg, wp, lp);

    case WM_DESTROY:
        if (self) {
            // Un HWND détruit par Explorer ne doit pas laisser un geste actif
            // qui bloquerait indéfiniment le prochain rebuild.
            if (self->m_dragIcon >= 0) s_pendingDragUndo.clear();
            self->m_dragIcon = -1;
            self->m_dragHoverCell = -1;
            self->m_dragGroup.clear();
            self->m_dragExcludes.clear();
            self->m_dragMoved = false;
            self->m_moving = false;
            self->m_resizeMask = 0;
            self->m_marquee = false;
            self->m_marqueeMoved = false;
            self->m_marqueeBase.clear();
            self->m_refreshPending = false;
            self->StopSourceWatch();
            SetWindowLongPtr(hwnd, GWLP_USERDATA, 0);
        }
        return 0;
    }
    return DefWindowProc(hwnd, msg, wp, lp);
}
