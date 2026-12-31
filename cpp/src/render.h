#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d2d1.h>
#include <wincodec.h>
#include <dwrite.h>
#include <atlbase.h>
#include <string>
#include <vector>
#include <unordered_map>

// Simple COM/OLE init RAII. OleInitialize is required for RegisterDragDrop
// and other OLE features (drag-and-drop, clipboard); it internally calls
// CoInitializeEx so COM interfaces work as well. The result is kept: if OLE
// failed to start (or was already initialized on this thread with another
// apartment model), calling OleUninitialize would be wrong.
struct ComInit {
    HRESULT hr;
    ComInit()  : hr(OleInitialize(nullptr)) {}
    ~ComInit() { if (SUCCEEDED(hr)) OleUninitialize(); }
};

/// Live desktop icon glyph size, in physical pixels — the size the desktop
/// is *currently* drawing its icons at, which follows Ctrl+wheel zoom.
/// Measured out of explorer's address space via LVM_GETITEMRECT (the icon
/// rect height minus its fixed 4px vertical padding; calibrated against the
/// known anchors: medium icons = 48px glyph, jumbo plateau = 256px). The
/// registry IconSize is NOT consulted for the live value because explorer
/// persists it lazily — it stays stale throughout a wheel-zoom session and
/// only serves as fallback when the live read fails. Returns 0 when no size
/// could be determined at all.
int QueryDesktopIconSizePx();

struct FenceAppearance {
    static constexpr int kMinOpacityPercent = 20;
    static constexpr int kMaxOpacityPercent = 100;
    int OpacityPercent() const { return static_cast<int>(bg[3] * 100.0f + 0.5f); }
    bool SetOpacityPercent(int percent);

    // Alpha values are tuned for the frosted-glass backdrop: a lower alpha
    // lets the blurred desktop snapshot show through the panel tint.
    float bg[4]      = {0.08f, 0.08f, 0.10f, 0.55f};
    float title[4]   = {0.05f, 0.05f, 0.07f, 0.80f};
    float border[4]  = {1.0f, 1.0f, 1.0f, 0.10f};
    float sep[4]     = {1.0f, 1.0f, 1.0f, 0.06f};
    float text[4]    = {1.0f, 1.0f, 1.0f, 0.93f};
    float iconText[4]= {1.0f, 1.0f, 1.0f, 0.65f};
    float accent[4]  = {0.35f, 0.55f, 0.95f, 1.0f};
    float r          = 12.0f;
    float titleH     = 34.0f;
    float searchH    = 28.0f;   // search box height (mapped fences only)
    float fontSize   = 12.0f;
    float iconSize   = 11.0f;   // icon *label* font size
    int   titleAlign = 0;       // title text: 0 = left, 1 = center, 2 = right
    int   displayMode = 0;      // 0 = grid (icons in a grid), 1 = list (one per row)
    WCHAR fontName[64] = L"Segoe UI";

    // Icon cell metrics. Shared by rendering AND mouse hit-testing so the
    // icon you see is exactly the icon you click. All appearance values are
    // designed at 96 DPI and scaled to physical pixels by RenderContext, and
    // AdoptDesktopIconSize then snaps imgSize/cellW/cellH to the size the
    // desktop itself uses for its icons, so fence glyphs read the same size
    // as their desktop counterparts.
    float cellW      = 96.0f;   // icon cell width
    float cellH      = 74.0f;   // icon cell height
    float imgSize    = 48.0f;   // drawn glyph size (design fallback)
};

struct IconEntry {
    std::wstring name;
    std::wstring path;  // full file path for icon extraction
    std::wstring ext;   // extension incl. '.' (PathFindExtensionW), for Type sort
    ULONGLONG size = 0;
    FILETIME lastWrite = {};
    bool isDir = false;
    float x = 0.0f;     // cell top-left inside the fence client area; icons
    float y = 0.0f;     // rest on the icon grid (snapped on drop/release)
};

struct FenceViewState {
    const std::vector<int>* filter = nullptr;   // null = show all
    const std::wstring* searchText = nullptr;   // null = no search box
    bool caretOn = false;
    bool loading = false;
    // L'extension affichée reste en dehors de la sélection du nom.
    int renameIcon = -1;
    const std::wstring* iconRenameText = nullptr;
    size_t renameCaret = 0;
    size_t renameAnchor = 0;
    bool renameCaretVisible = false;
    // Titre de zone : tout le texte est sélectionné pendant le renommage.
    bool titleSelectAll = false;
    int titleCaret = -1;             // index d'insertion, ou -1 si masqué
};

class RenderContext {
public:
    RenderContext(UINT w, UINT h);
    ~RenderContext();

    bool BeginDraw();
    bool EndDraw();
    // hoverIcon is an index into `icons` (-1 = none) and renders the
    // Explorer-style hover plate. `selectedPaths` is the set of selected
    // icon paths (multi-select): each gets the selection plate, and
    // `dragActive` gives every member the translucent "picked up" look while
    // a group drag is live. `marquee` is the rubber-band rect (client px)
    // drawn while a left-drag selection is in progress; null = no band.
    // `chevronHover`/`chevronDown` drive the collapse button's states:
    // it brightens on hover and shows a caption-button-style plate while
    // hovered/pressed.
    bool DrawFence(const std::wstring& title, const std::vector<IconEntry>& icons,
                   bool renaming, bool dragOver = false, bool collapsed = false,
                   int hoverIcon = -1,
                   const std::vector<std::wstring>* selectedPaths = nullptr,
                   bool dragActive = false,
                   const RECT* marquee = nullptr,
                   bool chevronHover = false, bool chevronDown = false,
                   float scrollY = 0.0f,
                   const FenceViewState* view = nullptr);
    bool Resize(UINT w, UINT h);
    bool Present(HWND hwnd, int x, int y);

    /// Cheap style refresh: release and recreate only the brushes and text
    /// formats from the current FenceAppearance. The render target, DIB,
    /// WIC bitmap, icon cache and backdrop are left untouched, so this is
    /// safe to call at slider-drag frequency for live preview.
    void RebuildStyles();

    /// Adopt a new desktop icon glyph size (physical px, as measured by
    /// QueryDesktopIconSizePx) when it differs from the current one. The
    /// cell metrics scale with the glyph so spacing stays proportional, and
    /// the icon cache is dropped on a change because list selection depends
    /// on the glyph size. Early-outs unless the value actually moved, so it
    /// is safe to call on every poll tick. Returns true when the metrics
    /// changed (caller should relayout and repaint).
    bool AdoptDesktopIconSize(int physicalPx);

    /// Use captured desktop pixels as the frosted-glass backdrop.
    /// `bgrx` is top-down, w*h*4 bytes in B,G,R,X order; the pixels are
    /// blurred internally before being stored as a D2D bitmap brush.
    void SetBackdrop(const BYTE* bgrx, int w, int h);

    UINT Width()  const { return m_width; }
    UINT Height() const { return m_height; }
    /// True when the title text is dark, i.e. the light palette is active.
    /// Overlay tints (top highlight, chevron, hover plates) invert with it.
    bool IsLightTheme() const {
        return 0.2126f * m_app.text[0] + 0.7152f * m_app.text[1]
             + 0.0722f * m_app.text[2] < 0.5f;
    }

    FenceAppearance& Appearance() { return m_app; }
    void RetainFileIcons(const std::vector<IconEntry>& icons);

    // Raw access for custom drawing (the settings panel paints its own UI).
    ID2D1RenderTarget* Target() const { return m_d2dTarget.p; }
    IDWriteFactory* WriteFactory() const { return m_dwFactory.p; }
    bool HasBackdrop() const { return m_backdropBrush.p != nullptr; }
    ID2D1BitmapBrush* BackdropBrush() const { return m_backdropBrush.p; }

    // Position du curseur du titre en coordonnées client et index le plus
    // proche d'un clic. La mise en page DirectWrite est partagée avec le rendu.
    float TitleCaretX(const std::wstring& text, size_t caret);
    int TitleCaretFromX(const std::wstring& text, float x);
    bool HitTestIconRename(float x, float y) const;
    size_t IconRenameCaretFromX(float x) const;

private:
    bool CreateBrushes();
    bool CreateTextFormats();
    void BuildChevronPath();
    void BuildTitleBarPaths();
    bool CopyWicToDib();
    bool CreateDibDC();
    D2D1_RECT_F TitleTextRect() const;
    IDWriteTextLayout* EnsureTitleLayout(const std::wstring& text);
    float TitleCaretXFromLayout(IDWriteTextLayout* layout, const std::wstring& text,
                                size_t caret) const;
    void DrawIconRename(const FenceViewState& view, D2D1_RECT_F rect,
                        IDWriteTextFormat* format, bool centered);
    CComPtr<IDWriteTextLayout> m_iconRenameLayout;
    std::wstring m_iconRenameLayoutText;
    std::vector<DWRITE_HIT_TEST_METRICS> m_iconRenameHighlights;
    CComPtr<ID2D1SolidColorBrush> m_iconRenameBackground, m_iconRenameAccent;
    D2D1_RECT_F m_iconRenameRect = {};
    D2D1_POINT_2F m_iconRenameOrigin = {};
    float m_iconRenameScroll = 0;
    bool m_iconRenameDrawn = false;
    void ScaleAppearance();   // grow 96-DPI design metrics to physical pixels
    ID2D1Bitmap* LoadFileIcon(const std::wstring& filePath);
    // Extract one glyph from a shell image list. Returns null when the list
    // has nothing usable for the index. When cropPadded is set the glyph is
    // cropped to its opaque bounds if the entry pads small artwork inside a
    // much larger canvas (seen in the jumbo list for a few file types).
    CComPtr<ID2D1Bitmap> TryLoadIcon(int iconIndex, int imgList, bool cropPadded);
    // Wrap premultiplied BGRA pixels (96 DPI) into a D2D bitmap.
    CComPtr<ID2D1Bitmap> MakeBitmapFromPixels(const BYTE* bgra, int w, int h);

    float m_dpiX = 96.0f;

    CComPtr<ID2D1Factory>      m_d2dFactory;
    CComPtr<IWICImagingFactory> m_wicFactory;
    CComPtr<IDWriteFactory>     m_dwFactory;
    CComPtr<IWICBitmap>         m_wicBitmap;
    CComPtr<ID2D1RenderTarget>  m_d2dTarget;
    CComPtr<ID2D1SolidColorBrush> m_bgBrush, m_titleBrush, m_sepBrush;
    // Border: vertical gradient (brighter top edge reads as key light,
    // dimmer bottom) instead of a uniform 1px ring.
    CComPtr<ID2D1LinearGradientBrush> m_borderGradBrush;
    // Cached top-edge highlight strip (was a per-frame brush allocation in
    // DrawFence — redraws run at drag frequency).
    CComPtr<ID2D1SolidColorBrush> m_topHiBrush;
    CComPtr<ID2D1SolidColorBrush> m_textBrush, m_iconTextBrush;
    CComPtr<ID2D1SolidColorBrush> m_titleSelBrush, m_titleSelTextBrush;
    CComPtr<IDWriteTextLayout> m_titleLayout;
    std::wstring m_titleLayoutText;
    D2D1_RECT_F m_titleLayoutRect = {};
    // Rubber-band marquee (accent color, light fill / stronger edge). Cached
    // because a live band repaints on every mouse move — no per-frame brushes.
    CComPtr<ID2D1SolidColorBrush> m_marqueeFillBrush, m_marqueeEdgeBrush;
    CComPtr<IDWriteTextFormat>  m_titleFormat, m_iconFormat, m_listFormat;
    CComPtr<ID2D1StrokeStyle>   m_chevronStroke;   // round caps/joins for the collapse arrow
    // Collapse arrow: ONE open path (its apex is a true round join — two
    // separate lines would double a round cap there and bulge). Points up;
    // DrawFence flips it for the collapsed state. Rebuilt with the styles
    // because its geometry follows the title-bar height.
    CComPtr<ID2D1PathGeometry>  m_chevronPath;
    // Title bar fill + top highlight strip as cached paths carrying the
    // window's top corner arcs — a flat rect would paint square corners over
    // the rounded body shape. Rebuilt with the styles and on Resize.
    CComPtr<ID2D1PathGeometry>  m_titleBarPath;
    CComPtr<ID2D1PathGeometry>  m_topHiPath;
    CComPtr<ID2D1SolidColorBrush> m_chevronBrush;  // dim idle, brightens on hover
    CComPtr<ID2D1SolidColorBrush> m_chevronPlate;  // caption-button hover/press plate

    HDC     m_memDC   = nullptr;
    HBITMAP m_dib     = nullptr;
    HGDIOBJ m_oldBmp  = nullptr;
    UINT    m_width   = 0, m_height = 0;
    FenceAppearance m_app;

    // A failed shell extraction is cached only briefly: the shell can be busy
    // or the file locked for a moment, and a permanent negative entry would
    // keep the glyph blank for the rest of the session.
    struct CachedIcon {
        CComPtr<ID2D1Bitmap> bmp;
        ULONGLONG retryAt = 0;   // failed load: retry once this tick is past
        ULONGLONG lastUse = 0;
    };
    std::unordered_map<std::wstring, CachedIcon> m_iconCache;

    // Frosted-glass backdrop: blurred snapshot of the desktop behind the fence
    CComPtr<ID2D1Bitmap>      m_backdropBmp;
    CComPtr<ID2D1BitmapBrush> m_backdropBrush;

    // Measured size of the selected icon's label, cached so the accent label
    // box does not re-run IDWriteTextLayout on every frame (redraws fire at
    // drag frequency). The key includes text and cell metrics as well as path.
    std::wstring m_selLabelPath, m_selLabelName;
    float m_selLabelW = 0.0f, m_selLabelH = 0.0f;
    float m_selLabelCellW = -1.0f, m_selLabelCellH = -1.0f;

    // Search box text width (cached per text value to avoid per-frame layout).
    std::wstring m_searchTextCache;
    float m_searchTextW = 0.0f;
};
