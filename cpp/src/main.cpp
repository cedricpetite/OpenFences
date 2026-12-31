#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commctrl.h>
#include "render.h"
#include "fence_window.h"
#include "context_menu.h"
#include "settings_panel.h"
#include "menu_icons.h"
#include "config.h"
#include "firewall.h"
#include "resource.h"
#include "version.h"
#include <vector>
#include <memory>
#include <algorithm>

// Not file-static: config.cpp serializes / rebuilds them (see Config::SaveNow
// / Config::LoadApp).
std::vector<std::unique_ptr<FenceWindow>> g_fences;
static HWND g_owner = nullptr;
static HWND g_pendingFenceDelete = nullptr;
static UINT g_taskbarCreated = 0;   // broadcast when explorer (re)starts
// Bring-to-front mode: fences are temporarily lifted out of the desktop tree
// as popups so they are visible above other applications. Transient by
// design (never persisted): a second tray click puts them back.
static bool g_floating = false;
// The user's persistent option ("Garder au premier plan"): while set, the
// lifted fences stay in the topmost band instead of yielding to the next
// activated window.
static bool g_pinOnTop = false;

// Une reconstruction ou un reparentage pendant ces opérations détruirait des
// objets encore utilisés par leur propre pile d'appels. Le minuteur 4 réessaiera.
static bool NestedUiActive() {
    if (SettingsPanel::IsActive() || FluentMenu::IsRunning() ||
        FenceWindow::IsNestedOperationActive()) return true;
    for (const auto& f : g_fences)
        if (f->Hwnd() && IsWindow(f->Hwnd()) && f->HasActiveGesture()) return true;
    return false;
}

struct MainNestedOperationGuard {
    MainNestedOperationGuard() { FenceWindow::BeginNestedOperation(); }
    ~MainNestedOperationGuard() { FenceWindow::EndNestedOperation(); }
};

// Physical-pixels-per-DIP factor for the primary display. GetDC can fail in
// a stressed session; fall back to 96 DPI rather than letting every metric
// collapse to zero.
static float ScreenScale() {
    HDC hdc = GetDC(nullptr);
    int dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 0;
    if (hdc) ReleaseDC(nullptr, hdc);
    return dpi > 0 ? dpi / 96.0f : 1.0f;
}

// ── Perception DPI ──
// Without this, Windows virtualizes the process at 96 DPI on scaled displays
// and bitmap-upscales every window we present — the classic cause of blurry
// icons/text at 125%/150% scaling. Must run before any window is created.
//
// Prefer Per-Monitor V2: that is the awareness context explorer's Progman
// runs with, and CreateWindowExW refuses to create a WS_CHILD whose context
// differs from the parent's — fence windows are Progman children, so we must
// match it. (DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 == (HANDLE)-4.)
static void EnableDpiAwareness() {
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef BOOL (WINAPI* SetCtxT)(HANDLE);
        auto setCtx = (SetCtxT)(void*)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (setCtx && setCtx((HANDLE)-4 /* PER_MONITOR_AWARE_V2 */)) return;
    }
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore) {
        typedef HRESULT (WINAPI* SetDpiAwarenessT)(int);
        auto setAwareness = (SetDpiAwarenessT)(void*)GetProcAddress(shcore, "SetProcessDpiAwareness");
        HRESULT hr = setAwareness ? setAwareness(2 /* PROCESS_SYSTEM_DPI_AWARE */) : E_FAIL;
        FreeLibrary(shcore);
        if (SUCCEEDED(hr)) return;
    }
    SetProcessDPIAware();
}

// ── Contraintes des icônes du bureau ──
// LVM_* message constants come from <commctrl.h>

HWND FindDesktopLV() {
    // DesktopHost finds the icon list through Progman or through the WorkerW
    // that actually hosts SHELLDLL_DefView (wallpaper slideshows move it) and
    // falls back to Progman when the icons are disabled. Keep a single
    // discovery path so toggling/parking never targets a stale window.
    HWND host = FenceWindow::DesktopHost();
    wchar_t cls[64] = {};
    if (host && GetClassNameW(host, cls, 64) && wcscmp(cls, L"SysListView32") == 0)
        return host;
    return nullptr;
}

// Move a fence to a new parent without changing its screen position. Used to
// park fences on SHELLDLL_DefView while their usual parent (SysListView32) is
// hidden — see ToggleDesktopIcons. SetParent across the process boundary to
// explorer-owned parents is supported (the fences already cross it at birth),
// but only for windows that are children; a popup-fallback fence is left alone.
// HWND_TOP keeps the fence above its new siblings, matching the way fences
// sit above the desktop icons under the listview.
static void ReparentFence(HWND fence, HWND newParent) {
    if (!fence || !IsWindow(fence) || !newParent) return;
    if (!(GetWindowLongW(fence, GWL_STYLE) & WS_CHILD)) return;
    if (GetParent(fence) == newParent) return;
    RECT rc;
    if (!GetWindowRect(fence, &rc)) return;
    if (!SetParent(fence, newParent)) return;
    POINT p{ rc.left, rc.top };
    ScreenToClient(newParent, &p);
    SetWindowPos(fence, HWND_TOP, p.x, p.y, rc.right - rc.left, rc.bottom - rc.top,
                 SWP_NOACTIVATE);
}

// ── Zone de notification ──
#define WM_TRAYICON (WM_APP + 1)

// True when the next left-button UP belongs to a double click whose first UP
// already toggled the floating state.
static bool s_traySwallowUp = false;

static const wchar_t* TrayTipText() {
    if (!g_floating) return L"openFences - clic gauche : passer au premier plan";
    if (g_pinOnTop)  return L"openFences - au premier plan (permanent)";
    return L"openFences - au premier plan - clic gauche : remettre sur le bureau";
}

void AddTrayIcon(HWND hwnd) {
    NOTIFYICONDATAW nid = { sizeof(nid) };
    nid.hWnd = hwnd; nid.uID = 1;
    nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    nid.uCallbackMessage = WM_TRAYICON;
    nid.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP));
    if (!nid.hIcon) nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(nid.szTip, TrayTipText());
    Shell_NotifyIconW(NIM_ADD, &nid);
    // Bust the tray icon cache so a rebuilt exe with a new icon is picked up
    // immediately (Windows keys the cache by executable path).
    SHChangeNotify(SHCNE_UPDATEIMAGE, SHCNF_DWORD,
                   (LPVOID)(DWORD_PTR)GetCurrentProcessId(), nullptr);
}

static const wchar_t* SaveFailureText(Config::SaveResult result) {
    if (result == Config::SaveResult::BackupFailed)
        return L"Impossible de sauvegarder la configuration précédente. Le fichier existant a été conservé.";
    return L"Impossible d’enregistrer config.json. Les derniers changements restent en mémoire.";
}

static void NotifySaveFailure(HWND owner, Config::SaveResult result) {
    NOTIFYICONDATAW nid{sizeof(nid)};
    nid.hWnd = owner;
    nid.uID = 1;
    nid.uFlags = NIF_INFO;
    nid.dwInfoFlags = NIIF_WARNING;
    wcscpy_s(nid.szInfoTitle, L"Configuration non enregistrée");
    wcscpy_s(nid.szInfo, SaveFailureText(result));
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

bool g_allHidden = false;        // extern'd by config.cpp (persisted)
static bool g_deskHidden = false;
// Set by WatchDesktopIconVisibility when EXPLORER hid the icon list (desktop
// right-click → View → Show desktop icons) and the fences were parked on
// SHELLDLL_DefView to survive it. Distinct from g_deskHidden, which means WE
// hid the list via ToggleDesktopIcons.
static bool g_extParked = false;

void ToggleDesktopIcons() {
    HWND lv = FindDesktopLV();
    HWND defview = lv ? GetParent(lv) : nullptr;
    if (!lv || !defview) return;
    // The fences are children of the icon list, so plainly hiding the list
    // would hide them too. Instead park them one level up on SHELLDLL_DefView
    // for as long as the list stays hidden: same desktop tree, same
    // visibility, same hit-testing — only the icon list itself is gone.
    if (!g_deskHidden) {
        for (auto& f : g_fences) ReparentFence(f->Hwnd(), defview);
        ShowWindow(lv, SW_HIDE);
        g_deskHidden = true;
    } else {
        ShowWindow(lv, SW_SHOW);
        for (auto& f : g_fences) ReparentFence(f->Hwnd(), lv);
        g_deskHidden = false;
    }
}

// Explorer's own "Show desktop icons" switch (desktop context menu → View)
// hides SysListView32 from outside our control. The fences are its WS_CHILD
// windows, so they vanish with it; Win32 gives a child no way to opt out of
// an ancestor's visibility. Poll for the external hide and park the fences
// on SHELLDLL_DefView for as long as the list is gone — the same parking
// ToggleDesktopIcons performs when WE hide the icons — then move them back
// when the list returns. (If explorer hides DefView as well there is no
// visible desktop surface left to sit on; the fences simply reappear with
// the tree, so that case needs no special handling.) Called from the 300ms
// owner timer-2, which already watches the icon list; IsWindowVisible is a
// cheap check so the poll costs nothing.
static void WatchDesktopIconVisibility() {
    if (g_deskHidden) return;              // our own toggle owns the parking
    HWND lv = FindDesktopLV();
    if (!lv) return;
    bool shown = IsWindowVisible(lv) != FALSE;
    if (!shown && !g_extParked) {
        HWND defview = GetParent(lv);
        if (!defview) return;
        for (auto& f : g_fences) ReparentFence(f->Hwnd(), defview);
        g_extParked = true;
    } else if (shown && g_extParked) {
        for (auto& f : g_fences) ReparentFence(f->Hwnd(), lv);
        g_extParked = false;
    }
}

// ── Thème global ──
// Deux palettes de rôles identiques : la sombre est l'apparence historique,
// la claire inverse les contrastes (texte foncé, voile clair, accents plus
// soutenus). Seules les zones sont repeintes ; les menus Fluent dessinés
// maison gardent leur habillage sombre.
static void ApplyPalette(FenceAppearance& a, bool light) {
    const float bgDark[4]     = {0.08f, 0.08f, 0.10f, 0.55f};
    const float bgLight[4]    = {0.97f, 0.97f, 0.98f, 0.62f};
    const float titleDark[4]  = {0.05f, 0.05f, 0.07f, 0.80f};
    const float titleLight[4] = {0.93f, 0.94f, 0.96f, 0.88f};
    const float borderDark[4] = {1.00f, 1.00f, 1.00f, 0.10f};
    const float borderLight[4]= {0.00f, 0.00f, 0.00f, 0.12f};
    const float sepDark[4]    = {1.00f, 1.00f, 1.00f, 0.06f};
    const float sepLight[4]   = {0.00f, 0.00f, 0.00f, 0.08f};
    const float textDark[4]   = {1.00f, 1.00f, 1.00f, 0.93f};
    const float textLight[4]  = {0.10f, 0.10f, 0.12f, 0.95f};
    const float iconDark[4]   = {1.00f, 1.00f, 1.00f, 0.65f};
    const float iconLight[4]  = {0.15f, 0.15f, 0.18f, 0.80f};
    const float accentDark[4] = {0.35f, 0.55f, 0.95f, 1.00f};
    const float accentLight[4]= {0.13f, 0.38f, 0.80f, 1.00f};
    for (int i = 0; i < 4; i++) {
        a.bg[i]       = light ? bgLight[i]     : bgDark[i];
        a.title[i]    = light ? titleLight[i]  : titleDark[i];
        a.border[i]   = light ? borderLight[i] : borderDark[i];
        a.sep[i]      = light ? sepLight[i]    : sepDark[i];
        a.text[i]     = light ? textLight[i]   : textDark[i];
        a.iconText[i] = light ? iconLight[i]   : iconDark[i];
        a.accent[i]   = light ? accentLight[i] : accentDark[i];
    }
}

// 0 = sombre, 1 = clair : le choix « automatique » suit Windows.
static int EffectiveTheme() {
    int choice = Config::Theme();
    if (choice == 2) return Config::WindowsPrefersLight() ? 1 : 0;
    return choice == 1 ? 1 : 0;
}

// Applique le thème retenu à toutes les zones. Au démarrage (force=false),
// ne repeint que si le thème effectif diffère de celui appliqué la dernière
// fois : des couleurs réglées à la main dans le panneau d'une zone survivent
// ainsi au redémarrage. Un changement de thème explicite (ou Windows qui
// bascule en mode automatique) reprend la main sur toutes les zones.
static void SyncTheme(bool force) {
    int effective = EffectiveTheme();
    if (!force && effective == Config::AppliedTheme()) return;
    for (auto& f : g_fences) {
        auto& appearance = f->GetRender().Appearance();
        const float bgOpacity = appearance.bg[3];
        const float titleOpacity = appearance.title[3];
        ApplyPalette(appearance, effective == 1);
        appearance.bg[3] = bgOpacity;
        appearance.title[3] = titleOpacity;
        f->GetRender().RebuildStyles();
        f->Redraw();
    }
    Config::SetAppliedTheme(effective);
}

static const FenceAppearance* SharedFenceOpacity() {
    if (g_fences.empty()) return nullptr;
    const auto& first = g_fences.front()->GetRender().Appearance();
    for (const auto& fence : g_fences) {
        const auto& appearance = fence->GetRender().Appearance();
        if (appearance.bg[3] != first.bg[3] || appearance.title[3] != first.title[3])
            return nullptr;
    }
    return &first;
}

// One place for fence creation (tray menu and a fence's own context menu):
// default size scaled to the display DPI, then parked with the others when
// the desktop icons are hidden.
static void CreateFence(int x, int y) {
    float s = ScreenScale();
    FenceData fd{ L"f" + std::to_wstring(g_fences.size() + 1),
                  L"Nouvelle zone",
                  x, y, (int)(300 * s), (int)(220 * s) };
    auto f = std::make_unique<FenceWindow>(fd);
    if (!f->Hwnd()) return;
    // The ctor starts from the dark defaults; give the new zone the palette
    // currently in force so it matches its neighbours immediately.
    auto& appearance = f->GetRender().Appearance();
    ApplyPalette(appearance, EffectiveTheme() == 1);
    if (const auto* shared = SharedFenceOpacity()) {
        appearance.bg[3] = shared->bg[3];
        appearance.title[3] = shared->title[3];
    }
    f->GetRender().RebuildStyles();
    f->Redraw();
    if (g_floating) {
        // Created while the other zones are lifted: join them on top instead
        // of slipping back into the desktop tree.
        f->DetachToTopLevel(g_pinOnTop);
    } else if (g_deskHidden || g_extParked) {
        // It was created under the hidden icon list; park it with the rest.
        HWND lv = FindDesktopLV();
        if (lv) ReparentFence(f->Hwnd(), GetParent(lv));
    }
    g_fences.push_back(std::move(f));
    Config::MarkDirty();
}

static void UpdateTrayTip() {
    NOTIFYICONDATAW nid = { sizeof(nid) };
    nid.hWnd = g_owner; nid.uID = 1;
    nid.uFlags = NIF_TIP;
    wcscpy_s(nid.szTip, TrayTipText());
    Shell_NotifyIconW(NIM_MODIFY, &nid);
}

static void RebuildFences();

// Left click on the tray icon alternates: lift every fence above the other
// windows, then put them back into the desktop tree. The lift is transient
// (a normal raised window) unless the user checked "Garder au premier plan"
// in the menu. Right click keeps the menu (its checkbox mirrors that option).
//
// A double click delivers UP + DBLCLK + UP: without swallowing that second
// UP the two toggles cancel out and the icon looks dead to a fast clicker,
// so WM_TRAYICON drops the UP that follows a DBLCLK.
static void BringFencesToFront() {
    // A nested UI still holds fence objects on its call stack; reparenting
    // under it could invalidate what it is drawing or iterating.
    if (NestedUiActive()) return;
    g_floating = true;
    // Detaching shows a hidden fence anyway (SWP_SHOWWINDOW), so keep the
    // app-wide state coherent rather than silently reviving it later.
    g_allHidden = false;
    for (auto& f : g_fences) f->DetachToTopLevel(g_pinOnTop);
    UpdateTrayTip();
}

static void SendFencesBack() {
    if (NestedUiActive()) return;
    if (!g_floating) return;
    g_floating = false;
    // Recreate the fences as fresh desktop children instead of reparenting
    // the topmost popups back: that is the exact path used at startup and
    // after an explorer restart, known to paint correctly. A reparented
    // layered window can keep a surface the desktop never composites again,
    // which is indistinguishable from "the zones vanished".
    RebuildFences();
    UpdateTrayTip();
}

static void ToggleFloating() {
    if (g_floating) SendFencesBack();
    else            BringFencesToFront();
}

// Anchor the tray menu on the icon's own rectangle (keyboard invocation via
// NIN_KEYSELECT, or the shell's WM_CONTEXTMENU). Falls back to the cursor when
// the shell cannot report the icon position.
static POINT TrayIconAnchor(HWND hwnd) {
    NOTIFYICONIDENTIFIER id = { sizeof(id) };
    id.hWnd = hwnd;
    id.uID = 1;
    RECT rc = {};
    if (SUCCEEDED(Shell_NotifyIconGetRect(&id, &rc)))
        return POINT{ rc.left, rc.bottom };
    POINT p = {};
    GetCursorPos(&p);
    return p;
}

static HRESULT CALLBACK AboutDlgCallback(HWND, UINT msg, WPARAM, LPARAM lp, LONG_PTR) {
    if (msg == TDN_HYPERLINK_CLICKED) {
        // TaskDialog hands the HREF over in lParam, not wParam. Passing an
        // empty file (the wParam value) to ShellExecute opens Documents
        // instead of the browser; the target is our fixed repository URL.
        if (lp)
            ShellExecuteW(nullptr, L"open", reinterpret_cast<LPCWSTR>(lp), nullptr, nullptr, SW_SHOWNORMAL);
    }
    return S_OK;
}

// Tray menu → "À propos": version, one-line pitch and a clickable repository
// link. The native TaskDialog follows the user's theme and scaling, and
// handles the link activation itself through AboutDlgCallback.
static void ShowAboutDialog(HWND owner) {
    std::wstring linkText = std::wstring(L"<a href=\"") + OF_REPO_URL_W + L"\">" + OF_REPO_URL_W + L"</a>";
    std::wstring content = L"Organisez votre bureau Windows en zones.\n\n"
                           L"Version " OF_VERSION_WSTRING L"\n"
                           L"Dépôt : " + linkText + L"\n\n"
                           L"Logiciel libre distribué sous licence MIT.";

    TASKDIALOGCONFIG cfg = { sizeof(cfg) };
    cfg.hwndParent = owner;
    cfg.hInstance = GetModuleHandleW(nullptr);
    cfg.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_ENABLE_HYPERLINKS | TDF_USE_HICON_MAIN;
    cfg.dwCommonButtons = TDCBF_OK_BUTTON;
    cfg.pszWindowTitle = L"À propos d'openFences";
    cfg.hMainIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP));
    if (!cfg.hMainIcon) cfg.hMainIcon = LoadIconW(nullptr, IDI_APPLICATION);
    cfg.pszMainInstruction = L"openFences";
    cfg.pszContent = content.c_str();
    cfg.pfCallback = AboutDlgCallback;
    if (SUCCEEDED(TaskDialogIndirect(&cfg, nullptr, nullptr, nullptr))) return;

    // comctl32 v6 could not be activated (broken manifest / stripped host):
    // still surface the version and the address in a plain message box.
    std::wstring plain = L"Organisez votre bureau Windows en zones.\n\n"
                         L"Version " OF_VERSION_WSTRING L"\n"
                         + std::wstring(OF_REPO_URL_W) + L"\n\n"
                         L"Logiciel libre distribué sous licence MIT.";
    MessageBoxW(owner, plain.c_str(), L"À propos d'openFences", MB_OK | MB_ICONINFORMATION);
}

static constexpr int kOpacityCommandFirst = 140;
static constexpr int kOpacityStep = 10;
static constexpr int kOpacityCommandLast = kOpacityCommandFirst +
    (FenceAppearance::kMaxOpacityPercent - FenceAppearance::kMinOpacityPercent) / kOpacityStep;

void ShowTrayMenu(HWND hwnd, POINT pt) {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 100, L"Nouvelle zone");
    AppendMenuW(menu, MF_STRING, 101, g_allHidden
        ? L"Afficher toutes les zones"
        : L"Masquer toutes les zones");
    AppendMenuW(menu, MF_STRING | (g_pinOnTop ? MF_CHECKED : 0), 104,
        L"Garder au premier plan");
    AppendMenuW(menu, MF_STRING, 103, g_deskHidden
        ? L"Afficher les icônes du bureau"
        : L"Masquer les icônes du bureau");

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (Config::AutoStartEnabled() ? MF_CHECKED : 0),
        112, L"Démarrer avec Windows");

    // Alignment grid for fence moves: three sizes (plus off). The choice is
    // shared by every fence and persisted in config.json.
    HMENU gridMenu = CreatePopupMenu();
    struct GridChoice { int id; int px; const wchar_t* label; };
    static const GridChoice grids[] = {
        { 120,  0, L"Désactivée" },
        { 121, 10, L"Petite (10 px)" },
        { 122, 20, L"Moyenne (20 px)" },
        { 123, 40, L"Grande (40 px)" },
    };
    for (const auto& g : grids)
        AppendMenuW(gridMenu, MF_STRING | (Config::SnapGrid() == g.px ? MF_CHECKED : 0),
            g.id, g.label);
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)gridMenu, L"Grille d'alignement");

    // Global theme: one choice for every zone, persisted in config.json.
    HMENU themeMenu = CreatePopupMenu();
    int themeChoice = Config::Theme();
    AppendMenuW(themeMenu, MF_STRING | (themeChoice == 0 ? MF_CHECKED : 0),
        130, L"Sombre");
    AppendMenuW(themeMenu, MF_STRING | (themeChoice == 1 ? MF_CHECKED : 0),
        131, L"Clair");
    AppendMenuW(themeMenu, MF_STRING | (themeChoice == 2 ? MF_CHECKED : 0),
        132, L"Automatique (suit Windows)");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)themeMenu, L"Thème");

    if (HMENU opacityMenu = CreatePopupMenu()) {
        const auto* shared = SharedFenceOpacity();
        const int current = shared ? shared->OpacityPercent() : -1;
        for (int id = kOpacityCommandFirst; id <= kOpacityCommandLast; ++id) {
            const int percent = FenceAppearance::kMinOpacityPercent + (id - kOpacityCommandFirst) * kOpacityStep;
            const std::wstring label = std::to_wstring(percent) + L" %";
            AppendMenuW(opacityMenu, MF_STRING | (percent == current ? MF_CHECKED : 0), id, label.c_str());
        }
        std::wstring label = L"Opacité globale";
        if (shared) label += L" (" + std::to_wstring(current) + L" %)";
        else if (!g_fences.empty()) label += L" (variable)";
        const UINT flags = MF_POPUP | (g_fences.empty() ? MF_GRAYED : 0);
        if (!AppendMenuW(menu, flags, (UINT_PTR)opacityMenu, label.c_str()))
            DestroyMenu(opacityMenu);
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 105, L"À propos d'openFences");
    AppendMenuW(menu, MF_STRING, 102, L"Quitter");

    // Fluent glyph icons, by menu position (0 New Fence, 1 Hide/Show All
    // Fences, 2 Keep On Top, 3 Hide/Show Desktop Icons, 4 separator,
    // 5 Start with Windows, 6 Alignment Grid, 7 Theme, 8 Opacity (if available).
    // Les deux dernières commandes suivent les sous-menus disponibles.
    // The set owns the HBITMAPs until the menu interaction below has fully
    // returned (MIIM_BITMAP is by reference).
    GlyphBitmapSet glyphs;
    {
        int gsz = MenuGlyphSizePx();
        auto icon = [&](UINT pos, MenuGlyph g) {
            HBITMAP b = glyphs.add(g, gsz);
            if (!b) return;
            MENUITEMINFOW mii = { sizeof(mii) };
            mii.fMask = MIIM_BITMAP;
            mii.hbmpItem = b;
            SetMenuItemInfoW(menu, pos, TRUE, &mii);
        };
        icon(0, MenuGlyph::Plus);
        icon(1, g_allHidden ? MenuGlyph::Eye : MenuGlyph::EyeOff);
        icon(3, MenuGlyph::Grid);
        icon(5, MenuGlyph::Rocket);
        const int count = GetMenuItemCount(menu);
        if (count >= 2) {
            icon(count - 2, MenuGlyph::Info);
            icon(count - 1, MenuGlyph::Power);
        }
    }

    SetForegroundWindow(hwnd);
    // Prefer the Win11 Fluent rendering; fall back to the classic menu only
    // if it could not be built (-1). The Fluent loop swallows the click that
    // dismisses the menu — exactly right over the desktop, where a leaked
    // press would start a selection band or icon drag.
    int cmd = FluentMenu::Run(hwnd, menu, pt);
    if (cmd < 0)
        cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd == 100) {
        float s = ScreenScale();
        CreateFence((int)(100*s), (int)(100*s));
    } else if (cmd == 101) {
        g_allHidden = !g_allHidden;
        for (auto& f : g_fences) {
            if (g_allHidden) f->Hide(); else f->Show();
        }
        Config::MarkDirty();
    } else if (cmd == 103) {
        ToggleDesktopIcons();
    } else if (cmd == 104) {
        g_pinOnTop = !g_pinOnTop;
        if (g_pinOnTop) BringFencesToFront();
        else if (g_floating)
            for (auto& f : g_fences) f->SetTopmost(false);
        UpdateTrayTip();
    } else if (cmd == 112) {
        Config::SetAutoStart(!Config::AutoStartEnabled());
    } else if (cmd >= 120 && cmd <= 123) {
        static const int px[] = { 0, 10, 20, 40 };
        Config::SetSnapGrid(px[cmd - 120]);
    } else if (cmd >= 130 && cmd <= 132) {
        int choice = cmd - 130;
        int before = Config::Theme();
        Config::SetTheme(choice);
        if (choice != before) SyncTheme(true);
    } else if (cmd >= kOpacityCommandFirst && cmd <= kOpacityCommandLast) {
        const int percent = FenceAppearance::kMinOpacityPercent +
            (cmd - kOpacityCommandFirst) * kOpacityStep;
        bool changed = false;
        for (auto& f : g_fences) {
            if (!f->GetRender().Appearance().SetOpacityPercent(percent)) continue;
            changed = true;
            if (!f->Hwnd() || !IsWindow(f->Hwnd())) continue;
            f->GetRender().RebuildStyles();
            f->Redraw();
        }
        if (changed) Config::MarkDirty();
    } else if (cmd == 105) {
        ShowAboutDialog(hwnd);
    } else if (cmd == 102) {
        const auto result = Config::SaveNow(); // do not ride on the debounce for a real exit
        if (result != Config::SaveResult::Saved) {
            std::wstring text = SaveFailureText(result);
            text += L"\n\nQuitter sans enregistrer ?";
            MainNestedOperationGuard nestedGuard;
            if (MessageBoxW(hwnd, text.c_str(), L"openFences",
                            MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
                return;
        }
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        PostQuitMessage(0);
    }
}

// An explorer restart tears down the desktop tree, taking our child fences
// with it. Salvage their state from the (now dead) objects and recreate
// them; the constructor re-discovers the fresh desktop host on its own.
static void RebuildFences() {
    // Deferred actions from the old desktop generation must not fire against
    // recycled HWND values after the fences have been recreated.
    g_pendingFenceDelete = nullptr;
    KillTimer(g_owner, 4);
    KillTimer(g_owner, 5);
    struct Saved {
        FenceData data;
        std::vector<IconEntry> icons;
        bool collapsed;
        FenceAppearance app;   // colors, font, title height, display mode…
        int expandedH;         // full height while collapsed
    };
    std::vector<Saved> saved;
    saved.reserve(g_fences.size());
    for (auto& f : g_fences)
        saved.push_back({ f->GetData(), f->Icons(), f->IsCollapsed(),
                          f->GetRender().Appearance(), f->ExpandedHeight() });
    // The recreated fences may reuse the old HWND values; undo records and a
    // pending cut would then target the wrong zone.
    FenceWindow::ClearTransientState();

    // Construire à part permet de conserver l'ancien état si une création échoue.
    std::vector<std::unique_ptr<FenceWindow>> rebuilt;
    rebuilt.reserve(saved.size());
    for (auto& s : saved) {
        auto f = std::make_unique<FenceWindow>(s.data);
        if (!f->Hwnd()) {
            SetTimer(g_owner, 4, 1000, nullptr);
            return;
        }
        // The appearance lives only in the live render context: carry it
        // over, or the rebuilt fence would silently reset to the defaults
        // and the next save would persist them over the user's settings.
        f->GetRender().Appearance() = s.app;
        f->GetRender().RebuildStyles();
        if (!s.data.sourceFolder.empty()) {
            f->SetSortPreset(s.data.sortCol, s.data.sortAsc);
            f->MapToFolder(s.data.sourceFolder);
        } else
            f->SetIcons(s.icons);
        if (s.collapsed) {
            // GetData() saved the collapsed pill height: restore the full
            // height first so expanding later returns to the real size.
            if (s.expandedH > 0)
                SetWindowPos(f->Hwnd(), nullptr, 0, 0, (int)f->GetRender().Width(), s.expandedH,
                             SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
            f->ToggleCollapse();
        }
        if (g_allHidden) f->Hide();
        rebuilt.push_back(std::move(f));
    }

    // Ne remplacer l'ancienne génération qu'après validation de toutes les nouvelles.
    g_fences.clear();
    g_fences = std::move(rebuilt);
    // The fences are recreated under the fresh icon list; drop the parked
    // state (the watcher re-parks on the next tick if explorer still hides
    // the list).
    g_extParked = false;
    // The fresh desktop came back with its icons visible; if the user had
    // them hidden, re-hide them (and park the fences on SHELLDLL_DefView
    // again, exactly like ToggleDesktopIcons does).
    if (g_deskHidden) {
        HWND lv = FindDesktopLV();
        HWND defview = lv ? GetParent(lv) : nullptr;
        if (lv && defview) {
            for (auto& f : g_fences) ReparentFence(f->Hwnd(), defview);
            ShowWindow(lv, SW_HIDE);
        } else {
            g_deskHidden = false;   // no icon list right now; drop stale state
        }
    }
}

LRESULT CALLBACK OwnerWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_taskbarCreated && g_taskbarCreated) {
        // Explorer restarted: every tray icon was dropped with it, so put
        // ours back before doing anything else.
        AddTrayIcon(hwnd);
        // Floating fences are top-level popups: the desktop teardown did not
        // touch them, so there is nothing to salvage. Rebuilding would drag
        // them back into the tree the user asked to leave.
        if (g_floating) return 0;
        // A nested UI (settings panel or Fluent menu) still has a fence
        // object on its call stack; freeing the fences now would leave that
        // frame pointing at destroyed memory. Retry once the UI closes.
        if (NestedUiActive()) {
            SetTimer(hwnd, 4, 400, nullptr);
            return 0;
        }
        RebuildFences();
        return 0;
    }
    switch (msg) {
    case WM_CREATE: AddTrayIcon(hwnd); return 0;
    case WM_TRAYICON: {
        // Right click, the shell's context-menu message, and the keyboard
        // selection notifications all open the menu; only the anchor differs
        // (cursor vs. the icon's own rectangle).
        UINT ev = LOWORD(lp);
        if (ev == WM_RBUTTONUP) {
            POINT pt = {};
            GetCursorPos(&pt);
            ShowTrayMenu(hwnd, pt);
        } else if (ev == WM_CONTEXTMENU || ev == NIN_KEYSELECT) {
            ShowTrayMenu(hwnd, TrayIconAnchor(hwnd));
        } else if (ev == WM_LBUTTONUP || ev == NIN_SELECT) {
            // The UP closing a double click was already accounted for by the
            // first UP: toggling again would undo it.
            if (s_traySwallowUp) s_traySwallowUp = false;
            // Pinned fences stay in front: a click re-raises instead of
            // dismissing them (uncheck the option to get the alternation).
            else if (!g_floating || g_pinOnTop) BringFencesToFront();
            else ToggleFloating();
        } else if (ev == WM_LBUTTONDBLCLK) {
            s_traySwallowUp = true;
        }
        return 0;
    }
    case WM_HOTKEY:
        if (wp == 1) ToggleDesktopIcons();
        return 0;
    case WM_DISPLAYCHANGE:
    case WM_SETTINGCHANGE:
        // Resolution / personalization broadcasts only reach top-level
        // windows; the fences are children of explorer's desktop tree, so
        // fan out here. Each fence debounces the actual re-capture on its
        // own timer-2 — without this the frosted glass keeps showing stale
        // wallpaper pixels after a resolution switch.
        for (auto& f : g_fences) f->ScheduleBackdropRefresh();
        // Windows switched between light and dark: only matters when the
        // global theme follows Windows (SyncTheme is a no-op otherwise).
        // WM_DISPLAYCHANGE empaquette largeur/hauteur dans lParam : ce n'est
        // pas une chaîne. Seul WM_SETTINGCHANGE fournit ce pointeur de texte.
        if (msg == WM_SETTINGCHANGE && lp &&
            wcscmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0)
            SyncTheme(false);
        return 0;
    case WM_TIMER:
        if (wp == 5) {   // suppression de zone différée derrière une UI imbriquée
            if (!g_pendingFenceDelete) { KillTimer(hwnd, 5); return 0; }
            if (NestedUiActive()) return 0;
            HWND target = g_pendingFenceDelete;
            g_pendingFenceDelete = nullptr;
            KillTimer(hwnd, 5);
            PostMessage(hwnd, WM_FENCE_DELETE, (WPARAM)target, 0);
            return 0;
        }
        if (wp == 2) {   // desktop icon-size watcher
            // Keep fences alive across explorer's own icon hide/show.
            WatchDesktopIconVisibility();
            // Partager le dernier résultat de la requête asynchrone.
            int px = QueryDesktopIconSizePx();
            for (auto& f : g_fences) {
                // A fence born while the desktop was missing (explorer still
                // starting) is a top-level popup; adopt it into the desktop
                // tree as soon as the icon list exists.
                f->EnsureHosted();
                // Display topology changes move the desktop icon list; keep
                // every fence at its saved screen position.
                f->RestoreAnchor();
                if (px > 0) f->SyncDesktopIconSize(px);
            }
            return 0;
        }
        if (wp == Config::kSaveTimer || wp == Config::kSaveRetryTimer) {
            // SetTimer creates a PERIODIC timer: without this kill it would
            // keep firing (and rewriting config.json) every 800 ms for the
            // rest of the session after the first change.
            KillTimer(hwnd, wp);
            const auto result = Config::SaveNow();
            if (result != Config::SaveResult::Saved &&
                (wp == Config::kSaveRetryTimer || !SetTimer(hwnd, Config::kSaveRetryTimer, 2000, nullptr)))
                NotifySaveFailure(hwnd, result);
            return 0;
        }
        if (wp == 4) {   // explorer-restart rebuild deferred behind a modal UI
            if (g_floating) { KillTimer(hwnd, 4); return 0; }   // nothing to rebuild
            if (NestedUiActive()) return 0;
            KillTimer(hwnd, 4);
            RebuildFences();
            return 0;
        }
        return 0;
    case WM_FENCE_RAISE: {
        if (NestedUiActive()) return 0;
        BringFencesToFront();
        HWND target = (HWND)wp;
        if (target && IsWindow(target)) {
            BringWindowToTop(target);
            SetForegroundWindow(target);
        }
        return 0;
    }
    case WM_FENCE_NEW: {
        // Asked from a fence's context menu: cascade from that fence so the
        // new zone is clearly related to it, clamped to its monitor.
        float s = ScreenScale();
        POINT anchor = {};
        HWND nearWnd = (HWND)wp;
        if (nearWnd && IsWindow(nearWnd)) {
            RECT nr = {};
            GetWindowRect(nearWnd, &nr);
            anchor = POINT{ nr.left + (int)(40 * s), nr.top + (int)(40 * s) };
        } else {
            GetCursorPos(&anchor);
        }
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfoW(MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST), &mi);
        int w = (int)(300 * s), h = (int)(220 * s);
        int maxX = (std::max)((int)mi.rcWork.left, (int)mi.rcWork.right - w);
        int maxY = (std::max)((int)mi.rcWork.top, (int)mi.rcWork.bottom - h);
        int x = (std::min)((std::max)((int)anchor.x, (int)mi.rcWork.left), maxX);
        int y = (std::min)((std::max)((int)anchor.y, (int)mi.rcWork.top), maxY);
        CreateFence(x, y);
        return 0;
    }
    case WM_FENCE_DELETE: {
        HWND target = (HWND)wp;
        if (NestedUiActive()) {
            g_pendingFenceDelete = target;
            SetTimer(hwnd, 5, 200, nullptr);
            return 0;
        }
        g_pendingFenceDelete = nullptr;
        auto it = std::find_if(g_fences.begin(), g_fences.end(),
            [target](auto& f) { return f->Hwnd() == target; });
        if (it == g_fences.end()) return 0;
        std::wstring text = L"Supprimer la zone \"" + (*it)->GetData().title +
                            L"\" ?\n\nCette action est irréversible.";
        MainNestedOperationGuard nestedGuard;
        if (MessageBoxW(g_owner, text.c_str(), L"openFences",
                MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
            // Le dialogue a pu laisser passer d'autres messages : retrouver la
            // cible au lieu de conserver un itérateur potentiellement invalide.
            auto current = std::find_if(g_fences.begin(), g_fences.end(),
                [target](auto& f) { return f->Hwnd() == target; });
            if (current != g_fences.end()) {
                FenceWindow::ClearTransientState();
                g_fences.erase(current);
                Config::MarkDirty();
            }
        }
        return 0;
    }
    case WM_ENDSESSION:
        if (wp) {
            // Windows may terminate the process without destroying the owner
            // window; do not leave the latest edits on the debounce timer.
            KillTimer(hwnd, Config::kSaveTimer);
            KillTimer(hwnd, Config::kSaveRetryTimer);
            const auto result = Config::SaveNow();
            if (result != Config::SaveResult::Saved) OutputDebugStringW(SaveFailureText(result));
        }
        return 0;
    case WM_DESTROY:
        Config::SaveNow();   // safety net; the tray Exit path saves too
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ── Pare-feu ──
// Runs on every launch: the two block rules are read back (allowed without
// elevation) and created/refreshed only when missing or stale. A standard
// user cannot write firewall rules, so that rare case re-launches this same
// executable elevated (UAC once) through the --firewall-rules helper below;
// launch-time verification stays silent once the rules exist.
static std::wstring CurrentExePath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
        if (n == 0) return {};
        if (n < buf.size()) { buf.resize(n); return buf; }
        if (buf.size() >= 32768) return {};
        buf.resize(buf.size() * 2);
    }
}

static bool IsFirewallHelper() {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return false;
    bool helper = argc == 2 && _wcsicmp(argv[1], L"--firewall-rules") == 0;
    LocalFree(argv);
    return helper;
}

static std::wstring PreserveUnreadableConfig(const std::wstring& path) {
    const std::wstring base = path + L".bad";
    for (int i = 0; i < 1000; ++i) {
        std::wstring backup = i == 0 ? base : base + L"." + std::to_wstring(i);
        if (CopyFileW(path.c_str(), backup.c_str(), TRUE)) return backup;
        DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) break;
    }
    return {};
}

static void EnsureFirewallRules(const std::wstring& exePath) {
    if (exePath.empty()) return;
    if (FirewallRules::Check(exePath) == FirewallRules::State::Present) return;
    HRESULT hr = FirewallRules::Add(exePath);
    if (hr != E_ACCESSDENIED && hr != HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED)) return;

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"runas";
    sei.lpFile = exePath.c_str();
    sei.lpParameters = L"--firewall-rules";
    sei.nShow = SW_HIDE;
    if (ShellExecuteExW(&sei) && sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 15000);
        CloseHandle(sei.hProcess);
    }
}

// ── Entry ──
int WINAPI wWinMain(_In_ HINSTANCE hInst, _In_opt_ HINSTANCE, _In_ PWSTR, _In_ int) {
    // Helper mode runs before the single-instance mutex: the elevated copy
    // only creates the firewall rules and exits, alongside the main instance.
    if (IsFirewallHelper()) {
        ComInit helperCom;
        FirewallRules::Add(CurrentExePath());
        return 0;
    }

    // Un second instance redessinerait les zones en double sur le même bureau ;
    // le mutex nommé garantit une instance unique (libéré par le système si le
    // processus plante, sans interblocage résiduel).
    HANDLE singleInstance = CreateMutexW(nullptr, TRUE, L"openFences_SingleInstance");
    if (!singleInstance || GetLastError() == ERROR_ALREADY_EXISTS) return 0;

    EnableDpiAwareness();
    ComInit com;
    EnsureFirewallRules(CurrentExePath());
    InitCommonControls();
    FenceWindow::RegisterClass(hInst);

    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = OwnerWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = L"OpenFencesOwner";
    RegisterClassExW(&wc);

    g_owner = CreateWindowExW(0, L"OpenFencesOwner", nullptr, WS_POPUP,
        0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);

    FenceWindow::SetOwner(g_owner);
    RegisterHotKey(g_owner, 1, MOD_CONTROL | MOD_SHIFT, 'H');
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");

    // Scale default layout to physical pixels (design values are at 96 DPI)
    float s = ScreenScale();

    // Restore the persisted layout (fences, icons, appearance). A missing
    // config starts from the three starter fences. An existing but
    // unreadable file is kept aside as .bad (it may still be repaired by
    // hand) and, when a valid backup exists, offered for restoration before
    // falling back to the defaults.
    bool loaded = Config::LoadApp();
    if (!loaded) {
        const std::wstring& cfgPath = Config::Path();
        bool hadFile = GetFileAttributesW(cfgPath.c_str()) != INVALID_FILE_ATTRIBUTES;
        bool restored = false;
        if (hadFile) {
            std::wstring preserved = PreserveUnreadableConfig(cfgPath);
            if (preserved.empty()) {
                MessageBoxW(nullptr,
                    L"Impossible de conserver une copie de config.json.\n\n"
                    L"Vérifiez que le dossier est accessible, puis relancez openFences.\n\n"
                    L"Aucun fichier de configuration n'a été remplacé.",
                    L"openFences", MB_OK | MB_ICONERROR);
                return 0;
            }
            if (Config::BackupAvailable()) {
                std::wstring msg =
                    L"Le fichier de configuration (config.json) est illisible ou corrompu.\n\n"
                    L"Restaurer la dernière sauvegarde valide (config.json.bak) ?\n\n"
                    L"Oui : revenir à la sauvegarde.\n"
                    L"Non : repartir d'une configuration par défaut.\n\n"
                    L"Copie de l'original : " + preserved;
                // "Non" par défaut : convention de l'application pour toute
                // action qui remplace des données.
                if (MessageBoxW(nullptr, msg.c_str(), L"openFences",
                        MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES) {
                    restored = Config::RestoreBackup() && Config::LoadApp();
                    if (!restored) {
                        MessageBoxW(nullptr, L"Impossible de restaurer config.json.bak.",
                                    L"openFences", MB_OK | MB_ICONERROR);
                        return 0;
                    }
                }
            }
        }
        if (!restored) {
            FenceData fences[] = {
                { L"f1", L"Applications",
                  (int)(50*s),  (int)(50*s),  (int)(280*s), (int)(280*s) },
                { L"f2", L"Documents",
                  (int)(370*s), (int)(50*s),  (int)(280*s), (int)(380*s) },
                { L"f3", L"Projets",
                  (int)(50*s),  (int)(360*s), (int)(280*s), (int)(220*s) },
            };
            for (auto& fd : fences) {
                auto f = std::make_unique<FenceWindow>(fd);
                if (f->Hwnd()) g_fences.push_back(std::move(f));
            }
            // The portable layout promises a config file next to the exe:
            // create it now instead of waiting for the first edit.
            const auto result = Config::SaveNow(hadFile);
            if (result != Config::SaveResult::Saved &&
                !SetTimer(g_owner, Config::kSaveRetryTimer, 2000, nullptr))
                NotifySaveFailure(g_owner, result);
        }
    }

    // Bring the zones in line with the saved global theme. When nothing
    // changed since the last run this is a no-op, so hand-tuned per-zone
    // colors are kept; when the theme was switched (or Windows changed while
    // in "automatic") every zone is repainted with the new palette.
    SyncTheme(false);

    // If explorer's icons are hidden right now (we restarted, or the user
    // hid them before launching us), park immediately instead of sitting
    // invisible under the hidden list until the first timer-2 tick.
    WatchDesktopIconVisibility();

    // Follow desktop icon zoom live (Ctrl+wheel / View menu): each tick
    // measures the icon list's live glyph size out of explorer's address
    // space (the registry value is persisted lazily and lags wheel zoom)
    // and every fence re-adopts it. Each fence early-outs unless the size
    // actually changed.
    SetTimer(g_owner, 2, 300, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_fences.clear();
    return 0;
}
