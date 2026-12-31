#include "render.h"
#include "icon_extract.h"
#include <shellapi.h>
#include <shlobj.h>
#include <exdisp.h>
#include <shlguid.h>
#include <commoncontrols.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdint>
#include <string_view>
#include <unordered_set>
#include <wchar.h>

RenderContext::RenderContext(UINT w, UINT h) : m_width(w), m_height(h) {
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                IID_PPV_ARGS(&m_d2dFactory))))
        return;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&m_wicFactory))))
        return;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                  (IUnknown**)&m_dwFactory)))
        return;

    if (FAILED(m_wicFactory->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA,
                                          WICBitmapCacheOnLoad, &m_wicBitmap)))
        return;

    // Real screen DPI — only used to scale the appearance metrics below.
    // The render target itself runs at 96 DPI so that 1 DIP == 1 physical
    // pixel and all layout math (which is done in pixels) stays exact.
    HDC sdpi = GetDC(nullptr);
    m_dpiX = sdpi ? (float)GetDeviceCaps(sdpi, LOGPIXELSX) : 96.0f;
    if (sdpi) ReleaseDC(nullptr, sdpi);
    if (m_dpiX <= 0) m_dpiX = 96.0f;   // never scale the whole UI to zero
    ScaleAppearance();
    AdoptDesktopIconSize(QueryDesktopIconSizePx());   // 0 = keep the design size

    D2D1_RENDER_TARGET_PROPERTIES rt = {};
    rt.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
    rt.pixelFormat = { DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED };
    rt.dpiX = 96.0f; rt.dpiY = 96.0f;
    rt.usage = D2D1_RENDER_TARGET_USAGE_NONE;
    rt.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;
    if (FAILED(m_d2dFactory->CreateWicBitmapRenderTarget(m_wicBitmap, &rt,
                                                         &m_d2dTarget)) ||
        !m_d2dTarget)
        return;   // every later stage needs a live target

    // Rounded stroke for the collapse chevron. Factory-level and independent
    // of the render target, so it is created exactly once per RenderContext —
    // the redraw path must not allocate.
    D2D1_STROKE_STYLE_PROPERTIES chevronSp = {};
    chevronSp.startCap = D2D1_CAP_STYLE_ROUND;
    chevronSp.endCap   = D2D1_CAP_STYLE_ROUND;
    chevronSp.lineJoin = D2D1_LINE_JOIN_ROUND;
    m_d2dFactory->CreateStrokeStyle(chevronSp, nullptr, 0, &m_chevronStroke);

    CreateBrushes();
    CreateTextFormats();
    BuildChevronPath();
    BuildTitleBarPaths();
    CreateDibDC();
}

bool FenceAppearance::SetOpacityPercent(int percent) {
    const float panelOpacity = std::clamp(percent, kMinOpacityPercent, kMaxOpacityPercent) / 100.0f;
    const float titleOpacity = (std::min)(1.0f, panelOpacity + 0.10f);
    if (bg[3] == panelOpacity && title[3] == titleOpacity) return false;
    bg[3] = panelOpacity;
    title[3] = titleOpacity;
    return true;
}

void RenderContext::ScaleAppearance() {
    // FenceAppearance defaults are designed at 96 DPI; grow them to physical
    // pixels so fences keep the same apparent size at any display scaling.
    float s = m_dpiX / 96.0f;
    m_app.r        *= s;
    m_app.titleH   *= s;
    m_app.searchH  *= s;
    m_app.fontSize *= s;
    m_app.iconSize *= s;
    m_app.cellW    *= s;
    m_app.cellH    *= s;
    m_app.imgSize  *= s;
}

namespace {
std::atomic<int> s_desktopIconSize{0};
std::atomic<bool> s_desktopIconQueryPending{false};

int ReadDesktopIconSize() {
    CComPtr<IShellWindows> shell;
    if (FAILED(shell.CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER)))
        return 0;
    CComVariant desktop(CSIDL_DESKTOP), root;
    long desktopHwnd = 0;
    CComPtr<IDispatch> dispatch;
    if (FAILED(shell->FindWindowSW(&desktop, &root, SWC_DESKTOP, &desktopHwnd,
                                  SWFO_NEEDDISPATCH, &dispatch)) || !dispatch)
        return 0;
    CComQIPtr<IServiceProvider> provider(dispatch);
    CComPtr<IShellBrowser> browser;
    if (!provider || FAILED(provider->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) ||
        !browser)
        return 0;
    CComPtr<IShellView> view;
    if (FAILED(browser->QueryActiveShellView(&view)) || !view) return 0;
    CComQIPtr<IFolderView2> folder(view);
    FOLDERVIEWMODE mode = FVM_AUTO;
    int size = 0;
    if (!folder || FAILED(folder->GetViewModeAndIconSize(&mode, &size))) return 0;
    return size;
}

DWORD WINAPI ProbeDesktopIconSize(void* shell) {
    int size = 0;
    if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
        size = ReadDesktopIconSize();
        CoUninitialize();
    }
    if (GetShellWindow() != static_cast<HWND>(shell)) size = 0;
    s_desktopIconSize.store(size);
    s_desktopIconQueryPending.store(false);
    return 0;
}
} // namespace

int QueryDesktopIconSizePx() {
    // Explorer peut bloquer un appel COM. Une seule requête en attente suffit,
    // même si plusieurs fenêtres ont besoin de la taille au même moment.
    static ULONGLONG nextProbe = 0;
    HWND shell = GetShellWindow();
    const ULONGLONG now = GetTickCount64();
    if (shell && now >= nextProbe && !s_desktopIconQueryPending.exchange(true)) {
        nextProbe = now + 750;
        if (!QueueUserWorkItem(ProbeDesktopIconSize, shell, WT_EXECUTELONGFUNCTION))
            s_desktopIconQueryPending.store(false);
    }
    const int live = shell ? s_desktopIconSize.load() : 0;
    if (live > 0) return live;

    // Le registre couvre le démarrage et le redémarrage d'Explorer.
    DWORD logical = 0, cb = sizeof(logical);
    if (RegGetValueW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\Shell\\Bags\\1\\Desktop",
            L"IconSize", RRF_RT_DWORD, nullptr, &logical, &cb) == ERROR_SUCCESS
        && logical >= 16 && logical <= 256) {
        HDC hdc = GetDC(nullptr);
        const int dpi = hdc ? GetDeviceCaps(hdc, LOGPIXELSX) : 0;
        if (hdc) ReleaseDC(nullptr, hdc);
        return MulDiv(static_cast<int>(logical), dpi > 0 ? dpi : 96, 96);
    }
    return 0;
}

bool RenderContext::AdoptDesktopIconSize(int physicalPx) {
    float g = (float)physicalPx;
    if (g < 16.0f || g > 256.0f) return false;   // implausible — keep as-is
    float k = g / m_app.imgSize;
    if (k > 0.99f && k < 1.01f) return false;
    m_app.imgSize = g;
    m_app.cellW *= k;   // cells follow the glyph so spacing stays proportional
    m_app.cellH *= k;
    // Cached glyphs were picked (and sized) for the old glyph box; drop them
    // so the next redraw re-selects renditions for the new size.
    m_iconCache.clear();
    return true;
}

RenderContext::~RenderContext() {
    m_iconCache.clear();
    if (m_memDC) {
        if (m_oldBmp) SelectObject(m_memDC, m_oldBmp);
        DeleteDC(m_memDC);
    }
    if (m_dib) DeleteObject(m_dib);
}

bool RenderContext::CreateBrushes() {
    if (!m_d2dTarget) return false;
    auto b = [&](const float* c, ID2D1SolidColorBrush** out) {
        D2D1_COLOR_F color{c[0], c[1], c[2], c[3]};
        m_d2dTarget->CreateSolidColorBrush(color, out);
    };
    b(m_app.bg,       &m_bgBrush);
    b(m_app.title,    &m_titleBrush);
    b(m_app.sep,      &m_sepBrush);
    b(m_app.text,     &m_textBrush);
    b(m_app.iconText, &m_iconTextBrush);
    m_d2dTarget->CreateSolidColorBrush(D2D1::ColorF(0.2f, 0.45f, 0.9f, 0.9f),
        &m_titleSelBrush);
    m_d2dTarget->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f),
        &m_titleSelTextBrush);
    // Rubber-band marquee: accent rgb like the selection plate, light fill +
    // stronger edge. Created once here (never per frame) because a live band
    // repaints on every mouse move.
    m_d2dTarget->CreateSolidColorBrush(
        D2D1::ColorF(m_app.accent[0], m_app.accent[1], m_app.accent[2], 0.26f),
        &m_marqueeFillBrush);
    m_d2dTarget->CreateSolidColorBrush(
        D2D1::ColorF(m_app.accent[0], m_app.accent[1], m_app.accent[2], 0.75f),
        &m_marqueeEdgeBrush);

    // Border gradient: brighter at the top edge (key-light direction),
    // dimmer towards the bottom — the flat 1px white ring read as "dead".
    // RGB follows the shared border color; only the alphas are styled.
    {
        const float kBorderAlphaTop = 0.16f;
        const float kBorderAlphaBottom = 0.05f;
        D2D1_GRADIENT_STOP stops[2] = {
            { 0.0f, { m_app.border[0], m_app.border[1], m_app.border[2], kBorderAlphaTop } },
            { 1.0f, { m_app.border[0], m_app.border[1], m_app.border[2], kBorderAlphaBottom } },
        };
        CComPtr<ID2D1GradientStopCollection> stopsCol;
        m_d2dTarget->CreateGradientStopCollection(stops, 2,
            D2D1_GAMMA_2_2, D2D1_EXTEND_MODE_CLAMP, &stopsCol);
        if (stopsCol) {
            D2D1_LINEAR_GRADIENT_BRUSH_PROPERTIES gp = {};
            gp.startPoint = { 0.0f, 0.0f };
            // m_height is set before every CreateBrushes call (ctor and
            // Resize both order it so); guard the degenerate case anyway.
            gp.endPoint = { 0.0f, (float)(std::max)(1u, m_height) };
            m_d2dTarget->CreateLinearGradientBrush(gp, stopsCol, &m_borderGradBrush);
        }
    }

    // Overlay tints (top-edge highlight, collapse chevron, hover plate) are
    // white on the dark palette and near-black on the light one, so they stay
    // visible whichever palette the global theme applied.
    const float ink = IsLightTheme() ? 0.0f : 1.0f;

    // Top-edge highlight strip. Cached here because a live marquee / drag
    // repaints every mouse move — the redraw path must not allocate.
    m_d2dTarget->CreateSolidColorBrush(
        D2D1::ColorF(ink, ink, ink, IsLightTheme() ? 0.05f : 0.07f),
        &m_topHiBrush);

    // Collapse chevron. Idle color is deliberately dimmer than the title
    // text (it is a control, not content); DrawFence brightens it on hover
    // and dims it on press via SetColor — no per-frame brush allocation.
    m_d2dTarget->CreateSolidColorBrush(
        D2D1::ColorF(ink, ink, ink, 0.62f), &m_chevronBrush);
    // Caption-button style hover/press plate behind the chevron; alpha is
    // tuned per state (hover vs press) with SetColor at draw time.
    m_d2dTarget->CreateSolidColorBrush(
        D2D1::ColorF(ink, ink, ink, IsLightTheme() ? 0.06f : 0.08f),
        &m_chevronPlate);
    return true;
}

void RenderContext::BuildChevronPath() {
    // ONE open figure with two segments: the apex is then a true round JOIN.
    // (The old implementation drew two separate lines — their round CAPS
    // overlapped at the apex and produced a visible bulge.) Points up;
    // DrawFence mirrors it about the title-bar midline for the collapsed
    // state. Geometry lives in layout pixels and follows the title-bar
    // height, so it is rebuilt with the styles and on Resize.
    m_chevronPath.Release();
    if (!m_d2dFactory) return;
    float cx = (float)m_width - m_app.titleH * 0.5f;   // arrow box center
    float cy = m_app.titleH * 0.5f;
    float a  = m_app.titleH * 0.16f;   // half width; 90° aperture (Fluent)
    CComPtr<ID2D1PathGeometry> path;
    if (FAILED(m_d2dFactory->CreatePathGeometry(&path)) || !path) return;
    CComPtr<ID2D1GeometrySink> sink;
    if (FAILED(path->Open(&sink)) || !sink) return;
    sink->BeginFigure({cx - a, cy + a * 0.55f}, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddLine({cx, cy - a * 0.45f});
    sink->AddLine({cx + a, cy + a * 0.55f});
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    m_chevronPath = path;
}

void RenderContext::BuildTitleBarPaths() {
    m_titleBarPath.Release();
    m_topHiPath.Release();
    if (!m_d2dFactory) return;
    const float w = (float)m_width, th = m_app.titleH;
    // Match D2D's rounded-rect clamp: a radius larger than half a side
    // collapses, so the window's real top arc is min(r, w/2, h/2).
    const float effR = (std::min)(m_app.r,
        (std::min)((std::min)(w, (float)m_height) * 0.5f, th));
    if (effR <= 0.5f) return;   // degenerate — caller falls back to plain rects

    CComPtr<ID2D1PathGeometry> title;
    if (FAILED(m_d2dFactory->CreatePathGeometry(&title)) || !title) return;
    CComPtr<ID2D1GeometrySink> sink;
    if (FAILED(title->Open(&sink)) || !sink) return;
    sink->BeginFigure({0.0f, effR}, D2D1_FIGURE_BEGIN_FILLED);
    D2D1_ARC_SEGMENT arc = {};
    arc.size = {effR, effR};
    arc.rotationAngle = 0.0f;
    arc.sweepDirection = D2D1_SWEEP_DIRECTION_CLOCKWISE;
    arc.arcSize = D2D1_ARC_SIZE_SMALL;
    arc.point = {effR, 0.0f};      // top-left arc: left edge → top edge
    sink->AddArc(arc);
    sink->AddLine({w - effR, 0.0f});
    arc.point = {w, effR};         // top-right arc
    sink->AddArc(arc);
    sink->AddLine({w, th});
    sink->AddLine({0.0f, th});
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();
    m_titleBarPath = title;

    // Highlight strip clipped to the rounded shape (rect ∩ title path), so
    // it cannot poke into the transparent corner cutouts.
    CComPtr<ID2D1RectangleGeometry> stripRect;
    if (FAILED(m_d2dFactory->CreateRectangleGeometry(
            D2D1_RECT_F{0.0f, 0.0f, w, 1.5f}, &stripRect)) || !stripRect) return;
    CComPtr<ID2D1PathGeometry> strip;
    if (FAILED(m_d2dFactory->CreatePathGeometry(&strip)) || !strip) return;
    CComPtr<ID2D1GeometrySink> ssink;
    if (FAILED(strip->Open(&ssink)) || !ssink) return;
    if (FAILED(m_titleBarPath->CombineWithGeometry(stripRect.p,
            D2D1_COMBINE_MODE_INTERSECT, nullptr, 0.25f, ssink.p))) {
        ssink->Close();
        return;
    }
    ssink->Close();
    m_topHiPath = strip;
}

bool RenderContext::CreateTextFormats() {
    if (!m_dwFactory) return false;
    m_dwFactory->CreateTextFormat(m_app.fontName, nullptr,
        DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, m_app.fontSize, L"fr-FR", &m_titleFormat);
    if (!m_titleFormat) return false;   // nothing else can be drawn safely
    m_titleFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    // Vertical centering + configurable horizontal alignment (left/center/right)
    m_titleFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    DWRITE_TEXT_ALIGNMENT ta = DWRITE_TEXT_ALIGNMENT_LEADING;
    if (m_app.titleAlign == 1)      ta = DWRITE_TEXT_ALIGNMENT_CENTER;
    else if (m_app.titleAlign == 2) ta = DWRITE_TEXT_ALIGNMENT_TRAILING;
    m_titleFormat->SetTextAlignment(ta);

    m_dwFactory->CreateTextFormat(m_app.fontName, nullptr,
        DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, m_app.iconSize, L"fr-FR", &m_iconFormat);
    if (!m_iconFormat) return false;
    m_iconFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    m_iconFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);  // center labels under icons

    // Ellipsis for long icon names
    CComPtr<IDWriteInlineObject> ellipsis;
    m_dwFactory->CreateEllipsisTrimmingSign(m_iconFormat, &ellipsis);
    DWRITE_TRIMMING trim = { DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
    m_iconFormat->SetTrimming(&trim, ellipsis);

    // List-mode format: left-aligned, vertically centered, same font/size as icons
    m_dwFactory->CreateTextFormat(m_app.fontName, nullptr,
        DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, m_app.iconSize, L"fr-FR", &m_listFormat);
    if (m_listFormat) {
        m_listFormat->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        m_listFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        m_listFormat->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        CComPtr<IDWriteInlineObject> ellipsis2;
        m_dwFactory->CreateEllipsisTrimmingSign(m_listFormat, &ellipsis2);
        m_listFormat->SetTrimming(&trim, ellipsis2);
    }

    return true;
}

void RenderContext::RebuildStyles() {
    // Release only the brushes and text formats, then rebuild them from the
    // current FenceAppearance. Deliberately does NOT touch the render target,
    // WIC bitmap, DIB, icon cache or backdrop — that keeps this cheap enough
    // to run on every slider tick for live preview.
    m_bgBrush.Release(); m_titleBrush.Release(); m_sepBrush.Release();
    m_textBrush.Release(); m_iconTextBrush.Release();
    m_titleSelBrush.Release(); m_titleSelTextBrush.Release();
    m_titleLayout.Release();
    m_titleLayoutText.clear();
    m_iconRenameLayout.Release();
    m_iconRenameBackground.Release();
    m_iconRenameAccent.Release();
    m_borderGradBrush.Release(); m_topHiBrush.Release();
    m_marqueeFillBrush.Release(); m_marqueeEdgeBrush.Release();
    m_chevronBrush.Release(); m_chevronPlate.Release();
    m_titleFormat.Release(); m_iconFormat.Release(); m_listFormat.Release();
    CreateBrushes();
    CreateTextFormats();
    BuildChevronPath();   // geometry follows the (possibly changed) titleH
    BuildTitleBarPaths();
    // Label metrics depend on the icon text format — stale after a rebuild.
    m_selLabelPath.clear();
    m_selLabelName.clear();
    // Search width is measured with the list format, which also changed.
    m_searchTextCache.clear();
    m_searchTextW = 0.0f;
}

bool RenderContext::CreateDibDC() {
    HDC screenDC = GetDC(nullptr);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = m_width;
    bmi.bmiHeader.biHeight = -(int)m_height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    m_dib = CreateDIBSection(screenDC, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    m_memDC = CreateCompatibleDC(screenDC);
    ReleaseDC(nullptr, screenDC);
    if (!m_dib || !m_memDC) {
        // Leave nothing half-created: the destructor only cleans a complete
        // pair, so free the partial one here.
        if (m_dib) { DeleteObject(m_dib); m_dib = nullptr; }
        if (m_memDC) { DeleteDC(m_memDC); m_memDC = nullptr; }
        m_oldBmp = nullptr;
        return false;
    }
    m_oldBmp = SelectObject(m_memDC, m_dib);
    if (!m_oldBmp || m_oldBmp == HGDI_ERROR) {
        DeleteDC(m_memDC);
        DeleteObject(m_dib);
        m_memDC = nullptr;
        m_dib = nullptr;
        m_oldBmp = nullptr;
        return false;
    }
    return true;
}

// ── Icon loading ──

CComPtr<ID2D1Bitmap> RenderContext::MakeBitmapFromPixels(const BYTE* bgra, int w, int h) {
    if (!m_wicFactory || w <= 0 || h <= 0) return nullptr;
    CComPtr<IWICBitmap> wicBmp;
    HRESULT hr = m_wicFactory->CreateBitmapFromMemory(
        (UINT)w, (UINT)h, GUID_WICPixelFormat32bppPBGRA,
        (UINT)w * 4, (UINT)((size_t)w * h * 4), const_cast<BYTE*>(bgra), &wicBmp);
    if (FAILED(hr) || !wicBmp) return nullptr;
    // Render target runs at 96 DPI → WIC bitmap DIP size equals its pixel
    // size, so layout math in pixels stays exact.
    wicBmp->SetResolution(96.0f, 96.0f);
    if (!m_d2dTarget) return nullptr;
    CComPtr<ID2D1Bitmap> d2dIcon;
    if (FAILED(m_d2dTarget->CreateBitmapFromWicBitmap(wicBmp.p, nullptr, &d2dIcon)))
        return nullptr;
    return d2dIcon;
}

CComPtr<ID2D1Bitmap> RenderContext::TryLoadIcon(int iconIndex, int imgList,
                                                bool cropPadded) {
    CComPtr<IImageList> spImageList;
    if (FAILED(SHGetImageList(imgList, IID_PPV_ARGS(&spImageList))) || !spImageList)
        return nullptr;
    HICON hIcon = nullptr;
    if (FAILED(spImageList->GetIcon(iconIndex, ILD_TRANSPARENT, &hIcon)) || !hIcon)
        return nullptr;

    std::vector<BYTE> px;
    int w = 0, h = 0;
    bool ok = ExtractIconPixels(hIcon, px, w, h);
    DestroyIcon(hIcon);
    if (!ok || px.empty()) return nullptr;

    // Normally the canvas is kept intact: its art-to-canvas ratio is the
    // shell's own composition, and scaling the whole bitmap reproduces the
    // exact proportions Explorer shows. The jumbo list is the exception — it
    // pads some entries with enormous margins (tiny art on a huge canvas,
    // seen for types without real high-res art), so when it is the source
    // the glyph is cropped down to its opaque bounds.
    if (cropPadded) {
        int bx0, by0, bx1, by1;
        if (TightBounds(px.data(), w, h, bx0, by0, bx1, by1)) {
            int bw = bx1 - bx0 + 1, bh = by1 - by0 + 1;
            if (bw * 10 < w * 9 || bh * 10 < h * 9) {
                std::vector<BYTE> crop((size_t)bw * bh * 4);
                for (int y = 0; y < bh; y++)
                    memcpy(crop.data() + (size_t)y * bw * 4,
                           px.data() + ((size_t)(by0 + y) * w + bx0) * 4,
                           (size_t)bw * 4);
                px = std::move(crop);
                w = bw; h = bh;
            }
        }
    }

    return MakeBitmapFromPixels(px.data(), w, h);
}

void RenderContext::RetainFileIcons(const std::vector<IconEntry>& icons) {
    if (m_iconCache.empty()) return;
    std::unordered_set<std::wstring_view> paths;
    paths.reserve(icons.size());
    for (const auto& icon : icons) paths.emplace(icon.path);
    std::erase_if(m_iconCache, [&](const auto& entry) { return !paths.contains(entry.first); });
}

ID2D1Bitmap* RenderContext::LoadFileIcon(const std::wstring& filePath) {
    constexpr size_t kMaxCachedIcons = 512;
    const ULONGLONG now = GetTickCount64();
    auto it = m_iconCache.find(filePath);
    if (it != m_iconCache.end()) {
        it->second.lastUse = now;
        if (it->second.bmp || now < it->second.retryAt)
            return it->second.bmp.p;
        // Stale failure: fall through and ask the shell again.
    } else if (m_app.displayMode == 1 && m_iconCache.size() >= kMaxCachedIcons) {
        auto oldest = std::min_element(m_iconCache.begin(), m_iconCache.end(),
            [](const auto& a, const auto& b) { return a.second.lastUse < b.second.lastUse; });
        m_iconCache.erase(oldest);
    }

    CComPtr<ID2D1Bitmap> d2dIcon;

    SHFILEINFOW shfi = {};
    // Namespace paths (::{CLSID}) need PIDL-based resolution;
    // SHGetFileInfoW on a raw parse string does not always resolve the icon.
    bool isNamespacePath = filePath.size() > 2 && filePath[0] == L':' && filePath[1] == L':';
    bool gotIcon = false;
    if (isNamespacePath) {
        PIDLIST_ABSOLUTE pidl = nullptr;
        if (SUCCEEDED(SHParseDisplayName(filePath.c_str(), nullptr, &pidl, 0, nullptr)) && pidl) {
            gotIcon = SHGetFileInfoW((LPCWSTR)pidl, 0, &shfi, sizeof(shfi),
                                     SHGFI_PIDL | SHGFI_SYSICONINDEX) && shfi.iIcon != -1;
            CoTaskMemFree(pidl);
        }
    } else {
        gotIcon = SHGetFileInfoW(filePath.c_str(), 0, &shfi, sizeof(shfi),
                                 SHGFI_SYSICONINDEX) && shfi.iIcon != -1;
    }
    if (gotIcon) {
        // Pick the smallest image list whose canvas still covers the glyph
        // box, then draw the whole bitmap into the box: the shell keeps the
        // art-to-canvas ratio consistent across the LARGE/EXTRALARGE lists,
        // so an uncropped bitmap scaled to the desktop icon size reproduces
        // the desktop's own rendering (minimal scaling keeps it crisp). The
        // jumbo list is only reached for very large glyphs and is cropped by
        // TryLoadIcon, guarding its disproportionately padded entries.
        static const int lists[3] = { SHIL_LARGE, SHIL_EXTRALARGE, SHIL_JUMBO };
        float need = m_app.imgSize;
        for (int L : lists) {
            CComPtr<ID2D1Bitmap> bmp = TryLoadIcon(shfi.iIcon, L, L == SHIL_JUMBO);
            if (!bmp) continue;
            d2dIcon = bmp;
            D2D1_SIZE_F sz = bmp->GetSize();
            if ((std::max)(sz.width, sz.height) + 0.5f >= need) break;
        }
    }

    // Failures are cached with a short retry delay: re-querying the shell on
    // every redraw would be far too slow (redraws run at drag frequency), but
    // a transient failure must not blank the glyph forever.
    CachedIcon& entry = m_iconCache[filePath];
    entry.bmp = d2dIcon;
    entry.lastUse = now;
    entry.retryAt = d2dIcon ? 0 : now + 2000;
    return entry.bmp.p;
}

// ── Frosted-glass backdrop ──
//
// The DWM acrylic blur (SetWindowCompositionAttribute) is incompatible with
// WS_EX_LAYERED + UpdateLayeredWindow, so we approximate frosted glass here:
// FenceWindow captures the desktop behind the window, these helpers blur the
// pixels, and DrawFence paints them under the translucent panel tint.
//
// Pipeline (Acrylic-style, downsample → blur → upsample): two 2×2 box
// downsamples shrink the capture to ¼ size; the separable sliding-window
// box filter (2 passes per axis, r = 5) then runs on the small image —
// cheap, and effectively ~4× wider than the same radius at full
// resolution; saturation is boosted and a fixed grain baked in (both kill
// the flat color bands a box blur leaves behind). The small texture is
// uploaded through WIC and stretched back to the capture size by the
// bitmap brush's transform (the brush samples 1:1 and would NOT stretch on
// its own), with linear interpolation supplying the final smoothing.

static inline int ClampIdx(int v, int hi) {
    return v < 0 ? 0 : (v > hi ? hi : v);
}

static void BlurRows(BYTE* dst, const BYTE* src, int w, int h, int r) {
    const int div = 2 * r + 1;
    for (int y = 0; y < h; y++) {
        const BYTE* row = src + (size_t)y * w * 4;
        BYTE* out = dst + (size_t)y * w * 4;
        int s0 = 0, s1 = 0, s2 = 0;
        for (int i = -r; i <= r; i++) {
            const BYTE* p = row + (size_t)ClampIdx(i, w - 1) * 4;
            s0 += p[0]; s1 += p[1]; s2 += p[2];
        }
        for (int x = 0; x < w; x++) {
            out[x * 4 + 0] = (BYTE)(s0 / div);
            out[x * 4 + 1] = (BYTE)(s1 / div);
            out[x * 4 + 2] = (BYTE)(s2 / div);
            out[x * 4 + 3] = 255;  // DIB alpha byte is undefined; force opaque
            const BYTE* pa = row + (size_t)ClampIdx(x + r + 1, w - 1) * 4;
            const BYTE* ps = row + (size_t)ClampIdx(x - r, w - 1) * 4;
            s0 += pa[0] - ps[0]; s1 += pa[1] - ps[1]; s2 += pa[2] - ps[2];
        }
    }
}

static void BlurCols(BYTE* dst, const BYTE* src, int w, int h, int r) {
    const int div = 2 * r + 1;
    for (int x = 0; x < w; x++) {
        int s0 = 0, s1 = 0, s2 = 0;
        for (int i = -r; i <= r; i++) {
            const BYTE* p = src + ((size_t)ClampIdx(i, h - 1) * w + x) * 4;
            s0 += p[0]; s1 += p[1]; s2 += p[2];
        }
        for (int y = 0; y < h; y++) {
            BYTE* o = dst + ((size_t)y * w + x) * 4;
            o[0] = (BYTE)(s0 / div);
            o[1] = (BYTE)(s1 / div);
            o[2] = (BYTE)(s2 / div);
            o[3] = 255;
            const BYTE* pa = src + ((size_t)ClampIdx(y + r + 1, h - 1) * w + x) * 4;
            const BYTE* ps = src + ((size_t)ClampIdx(y - r, h - 1) * w + x) * 4;
            s0 += pa[0] - ps[0]; s1 += pa[1] - ps[1]; s2 += pa[2] - ps[2];
        }
    }
}

// 2×2 box-average downsample: each output pixel is the mean of a 2×2 block
// of source pixels. Requires w,h >= 2 (callers guard on >= 8).
static void HalfSizeBox(BYTE* dst, const BYTE* src, int w, int h) {
    const int dw = w / 2, dh = h / 2;
    for (int y = 0; y < dh; y++) {
        const BYTE* r0 = src + (size_t)(2 * y) * w * 4;
        const BYTE* r1 = r0 + (size_t)w * 4;
        BYTE* out = dst + (size_t)y * dw * 4;
        for (int x = 0; x < dw; x++) {
            const BYTE* a = r0 + (size_t)(2 * x) * 4;
            const BYTE* b = r1 + (size_t)(2 * x) * 4;
            for (int c = 0; c < 3; c++)
                out[x * 4 + c] = (BYTE)((a[c] + a[c + 4] + b[c] + b[c + 4] + 2) / 4);
            out[x * 4 + 3] = 255;   // alpha byte is unused; force opaque
        }
    }
}

// Acrylic saturation boost: pull each channel away from the pixel's luma
// (1.0 = unchanged, 1.25 = +25 %). Bytes are in B,G,R order.
static void SaturatePx(BYTE* px, int w, int h, float amount) {
    const size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++) {
        BYTE* p = px + i * 4;
        // Cheap integer-weighted luma: (2R + 5G + B) / 8
        const float luma = (2.0f * p[2] + 5.0f * p[1] + p[0]) / 8.0f;
        for (int c = 0; c < 3; c++) {
            int v = (int)(luma + (p[c] - luma) * amount + 0.5f);
            p[c] = (BYTE)(v < 0 ? 0 : (v > 255 ? 255 : v));
        }
    }
}

// Fixed-seed xorshift32 grain, baked into the blurred backdrop. A box blur
// leaves flat color bands in smooth regions (sky, gradient wallpapers); a
// few levels of noise dissolve them the way Acrylic's noise texture does.
// The seed is a constant so the grain is part of the style — it must not
// crawl between re-captures. Applied at ¼ resolution, the grain grows to
// ~4 px blobs on screen.
static void ApplyNoise(BYTE* px, int w, int h) {
    uint32_t s = 0x2545F491u;
    const size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++) {
        BYTE* p = px + i * 4;
        for (int c = 0; c < 3; c++) {
            s ^= s << 13; s ^= s >> 17; s ^= s << 5;
            int v = p[c] + (int)(s & 7) - 4;   // −4 … +3 levels
            p[c] = (BYTE)(v < 0 ? 0 : (v > 255 ? 255 : v));
        }
    }
}

void RenderContext::SetBackdrop(const BYTE* bgrx, int w, int h) {
    if (!m_wicFactory || !m_d2dTarget || !bgrx || w <= 0 || h <= 0) return;

    std::vector<BYTE> px((size_t)w * h * 4);
    memcpy(px.data(), bgrx, px.size());

    // Downsample twice (2×2 box average per level) to ¼ size before
    // blurring. Each level wants >= 8 px in both dimensions to keep the
    // following blur meaningful — collapsed fences are only ~34 px tall,
    // so they still pass one or two levels.
    int cw = w, ch = h;
    for (int level = 0; level < 2; level++) {
        if (cw < 8 || ch < 8) break;
        // (Not "small": rpcndr.h #defines that token to `char`.)
        std::vector<BYTE> down((size_t)(cw / 2) * (ch / 2) * 4);
        HalfSizeBox(down.data(), px.data(), cw, ch);
        px = std::move(down);
        cw /= 2; ch /= 2;
    }

    // Blur on the small image: 2 passes per axis approximate a Gaussian.
    std::vector<BYTE> tmp(px.size());
    const int r = 5;
    for (int pass = 0; pass < 2; pass++) {
        BlurRows(tmp.data(), px.data(), cw, ch, r);
        BlurCols(px.data(), tmp.data(), cw, ch, r);
    }

    // Acrylic finishing passes on the blurred image: +25 % saturation so
    // the glass reads colorful instead of gray, then a fixed-seed grain
    // that breaks up the banding a box blur leaves in flat regions.
    SaturatePx(px.data(), cw, ch, 1.25f);
    ApplyNoise(px.data(), cw, ch);

    // Upload the SMALL image through WIC → D2D bitmap. The render target
    // runs at 96 DPI, so bitmap pixels map 1:1 to window pixels.
    CComPtr<IWICBitmap> wb;
    HRESULT hr = m_wicFactory->CreateBitmapFromMemory(
        cw, ch, GUID_WICPixelFormat32bppBGRA,
        (UINT)cw * 4, (UINT)px.size(), px.data(), &wb);
    if (FAILED(hr) || !wb) return;
    wb->SetResolution(96.0f, 96.0f);

    CComPtr<ID2D1Bitmap> bmp;
    if (FAILED(m_d2dTarget->CreateBitmapFromWicBitmap(wb.p, nullptr, &bmp)) || !bmp)
        return;

    m_backdropBrush.Release();
    m_backdropBmp = bmp;

    D2D1_BITMAP_BRUSH_PROPERTIES bp = {};
    bp.extendModeX = D2D1_EXTEND_MODE_CLAMP;
    bp.extendModeY = D2D1_EXTEND_MODE_CLAMP;
    bp.interpolationMode = D2D1_BITMAP_INTERPOLATION_MODE_LINEAR;
    m_d2dTarget->CreateBitmapBrush(m_backdropBmp.p, bp, &m_backdropBrush);

    // ID2D1BitmapBrush samples source pixels 1:1 — it does NOT stretch the
    // bitmap across the filled rect. Scale the ¼-size texture back up to
    // the capture's original size; the LINEAR interpolation set above does
    // the smoothing on the way up.
    if (m_backdropBrush)
        m_backdropBrush->SetTransform(
            D2D1::Matrix3x2F::Scale((float)w / cw, (float)h / ch));
}

// ── Drawing ──

// D2D1_BITMAP_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC. Declared in d2d1_1.h;
// spelled out numerically (its stable ABI value) so we don't require the
// D2D 1.1 headers.
static const D2D1_BITMAP_INTERPOLATION_MODE INTERP_HIGH_QUALITY_CUBIC =
    (D2D1_BITMAP_INTERPOLATION_MODE)1;

bool RenderContext::BeginDraw() {
    if (!m_d2dTarget) return false;
    m_d2dTarget->BeginDraw();
    return true;
}
bool RenderContext::EndDraw() { return m_d2dTarget && SUCCEEDED(m_d2dTarget->EndDraw()); }

D2D1_RECT_F RenderContext::TitleTextRect() const {
    const float w = (float)m_width;
    const float th = m_app.titleH;
    const float pad = 14.0f;
    const float right = (std::max)(pad,
        (m_app.titleAlign == 0) ? (w - th) : (w - th - pad));
    return D2D1_RECT_F{ pad, 0.0f, right, th };
}

IDWriteTextLayout* RenderContext::EnsureTitleLayout(const std::wstring& text) {
    const D2D1_RECT_F rect = TitleTextRect();
    if (m_titleLayout && text == m_titleLayoutText &&
        rect.left == m_titleLayoutRect.left && rect.top == m_titleLayoutRect.top &&
        rect.right == m_titleLayoutRect.right && rect.bottom == m_titleLayoutRect.bottom)
        return m_titleLayout.p;
    m_titleLayout.Release();
    m_titleLayoutText = text;
    m_titleLayoutRect = rect;
    if (!m_dwFactory || !m_titleFormat) return nullptr;
    m_dwFactory->CreateTextLayout(text.c_str(), (UINT32)text.size(), m_titleFormat.p,
        (std::max)(1.0f, rect.right - rect.left),
        (std::max)(1.0f, rect.bottom - rect.top), &m_titleLayout);
    return m_titleLayout.p;
}

float RenderContext::TitleCaretXFromLayout(IDWriteTextLayout* layout,
        const std::wstring& text, size_t caret) const {
    const D2D1_RECT_F rect = m_titleLayoutRect;
    auto fallback = [&]() {
        if (m_app.titleAlign == 1) return (rect.left + rect.right) * 0.5f;
        if (m_app.titleAlign == 2) return rect.right;
        return rect.left;
    };
    if (!layout || text.empty()) return fallback();
    caret = (std::min)(caret, text.size());
    const bool atEnd = caret == text.size();
    const UINT32 index = (UINT32)(atEnd ? caret - 1 : caret);
    float x = 0.0f, y = 0.0f;
    DWRITE_HIT_TEST_METRICS metrics = {};
    if (FAILED(layout->HitTestTextPosition(index, atEnd ? TRUE : FALSE,
                                           &x, &y, &metrics)))
        return fallback();
    return rect.left + x;
}

float RenderContext::TitleCaretX(const std::wstring& text, size_t caret) {
    return TitleCaretXFromLayout(EnsureTitleLayout(text), text, caret);
}

int RenderContext::TitleCaretFromX(const std::wstring& text, float x) {
    IDWriteTextLayout* layout = EnsureTitleLayout(text);
    if (text.empty()) return 0;
    if (!layout) return (int)text.size();
    int best = 0;
    float bestDistance = 1e30f;
    for (size_t i = 0; i <= text.size(); i++) {
        const float distance = fabsf(x - TitleCaretXFromLayout(layout, text, i));
        if (distance < bestDistance) {
            bestDistance = distance;
            best = (int)i;
        }
    }
    return best;
}

bool RenderContext::HitTestIconRename(float x, float y) const {
    const auto& rect = m_iconRenameRect;
    return m_iconRenameDrawn && x >= rect.left && x < rect.right &&
        y >= rect.top && y < rect.bottom;
}

size_t RenderContext::IconRenameCaretFromX(float x) const {
    if (!m_iconRenameDrawn) return m_iconRenameLayoutText.size();
    BOOL trailing = FALSE, inside = FALSE;
    DWRITE_HIT_TEST_METRICS hit = {};
    if (FAILED(m_iconRenameLayout->HitTestPoint(x - m_iconRenameOrigin.x,
            (m_iconRenameRect.top + m_iconRenameRect.bottom) * 0.5f - m_iconRenameOrigin.y,
            &trailing, &inside, &hit)))
        return 0;
    return hit.textPosition + (trailing ? hit.length : 0);
}

void RenderContext::DrawIconRename(const FenceViewState& view, D2D1_RECT_F rect,
                                  IDWriteTextFormat* format, bool centered) {
    if (!m_dwFactory || !format || rect.right <= rect.left || rect.bottom <= rect.top) return;
    const auto& text = *view.iconRenameText;
    const float width = rect.right - rect.left;
    const float height = rect.bottom - rect.top;
    if (!m_iconRenameLayout || text != m_iconRenameLayoutText ||
        width != m_iconRenameLayout->GetMaxWidth() || height != m_iconRenameLayout->GetMaxHeight()) {
        m_iconRenameLayout.Release();
        if (FAILED(m_dwFactory->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                format, width, height, &m_iconRenameLayout)))
            return;
        m_iconRenameLayoutText = text;
        // L'édition garde le texte complet : le défilement suit le curseur.
        const DWRITE_TRIMMING noTrim = {};
        m_iconRenameLayout->SetTrimming(&noTrim, nullptr);
        m_iconRenameLayout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        m_iconRenameLayout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    auto& layout = *m_iconRenameLayout.p;
    DWRITE_TEXT_METRICS metrics = {};
    layout.GetMetrics(&metrics);

    float caretX = 0, caretY = 0;
    DWRITE_HIT_TEST_METRICS caret = {};
    const bool end = view.renameCaret == text.size();
    if (!text.empty())
        layout.HitTestTextPosition(static_cast<UINT32>(end ? view.renameCaret - 1 : view.renameCaret),
                                   end, &caretX, &caretY, &caret);
    const float maxScroll = (std::max)(0.0f, metrics.widthIncludingTrailingWhitespace - width + 2.0f);
    if (caretX < m_iconRenameScroll) m_iconRenameScroll = caretX;
    if (caretX > m_iconRenameScroll + width - 2.0f)
        m_iconRenameScroll = caretX - width + 2.0f;
    m_iconRenameScroll = std::clamp(m_iconRenameScroll, 0.0f, maxScroll);
    const float inset = centered && maxScroll == 0 ? (width - metrics.width) * 0.5f : 0;
    m_iconRenameOrigin = {rect.left + inset - m_iconRenameScroll, rect.top};
    m_iconRenameRect = rect;
    m_iconRenameDrawn = true;

    auto& ctx = *m_d2dTarget.p;
    D2D1_ROUNDED_RECT box{{rect.left - 2.0f, rect.top, rect.right + 2.0f, rect.bottom},
                          m_app.r * 0.25f, m_app.r * 0.25f};
    auto& bg = m_iconRenameBackground;
    auto& accent = m_iconRenameAccent;
    if (!bg)
        ctx.CreateSolidColorBrush(IsLightTheme() ? D2D1::ColorF(0.98f, 0.98f, 0.99f, 0.96f)
                                               : D2D1::ColorF(0.11f, 0.12f, 0.15f, 0.96f), &bg);
    if (!accent)
        ctx.CreateSolidColorBrush(D2D1::ColorF(m_app.accent[0], m_app.accent[1], m_app.accent[2], 0.9f),
                                  &accent);
    if (bg) ctx.FillRoundedRectangle(box, bg.p);
    if (accent) {
        accent->SetOpacity(1);
        ctx.DrawRoundedRectangle(box, accent.p, 1.0f);
    }
    ctx.PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_ALIASED);
    if (view.renameCaret != view.renameAnchor && accent) {
        accent->SetOpacity(0.42f);
        const auto start = static_cast<UINT32>((std::min)(view.renameCaret, view.renameAnchor));
        const auto length = static_cast<UINT32>((std::max)(view.renameCaret, view.renameAnchor) - start);
        UINT32 count = 0;
        layout.HitTestTextRange(start, length, m_iconRenameOrigin.x, m_iconRenameOrigin.y, nullptr, 0, &count);
        if (count > 0) {
            m_iconRenameHighlights.resize(count);
            if (SUCCEEDED(layout.HitTestTextRange(start, length, m_iconRenameOrigin.x, m_iconRenameOrigin.y,
                                                    m_iconRenameHighlights.data(), count, &count))) {
                for (const auto& range : m_iconRenameHighlights)
                    ctx.FillRectangle({range.left, range.top, range.left + range.width,
                                       range.top + range.height}, accent.p);
            }
        }
    }
    if (m_textBrush) {
        ctx.DrawTextLayout(m_iconRenameOrigin, &layout, m_textBrush.p, D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
        if (view.renameCaretVisible && view.renameCaret == view.renameAnchor) {
            const float x = m_iconRenameOrigin.x + caretX;
            const float y = rect.top + caretY;
            ctx.FillRectangle({x, y + 1.0f, x + 1.5f,
                               (std::min)(rect.bottom, y + (caret.height > 0 ? caret.height : height))},
                              m_textBrush.p);
        }
    }
    ctx.PopAxisAlignedClip();
}

bool RenderContext::DrawFence(const std::wstring& title,
                               const std::vector<IconEntry>& icons,
                               bool renaming, bool dragOver, bool collapsed,
                               int hoverIcon,
                               const std::vector<std::wstring>* selectedPaths,
                               bool dragActive,
                               const RECT* marquee,
                               bool chevronHover, bool chevronDown,
                               float scrollY,
                               const FenceViewState* view) {
    m_iconRenameDrawn = false;
    if (!view || view->renameIcon < 0) m_iconRenameScroll = 0;
    if (!m_d2dTarget) return false;
    float w = (float)m_width, h = (float)m_height;
    float r = m_app.r, th = m_app.titleH;
    auto& ctx = *m_d2dTarget.p;

    ctx.Clear(D2D1::ColorF(0, 0, 0, 0));

    // Collapse/expand chevron in the title bar's top-right corner. Points the
    // way the body will move when clicked: up = fold away, down = unfold.
    // The geometry is the cached m_chevronPath (one open figure — a true
    // round join at the apex). Idle it is dimmer than the title text; hover
    // brightens it and shows a caption-button plate, press dims the plate —
    // state changes go through SetColor on the cached brushes, so the redraw
    // path still allocates nothing.
    auto drawChevron = [&](bool isCollapsed) {
        if (!m_chevronPath || !m_chevronBrush) return;
        const float ink = IsLightTheme() ? 0.0f : 1.0f;
        float cy = th * 0.5f;
        // Caption-button style plate under hover/press.
        if ((chevronHover || chevronDown) && m_chevronPlate) {
            const float inset = th * 0.14f;
            D2D1_ROUNDED_RECT plate{
                {w - th + inset, inset, w - inset, th - inset},
                th * 0.16f, th * 0.16f};
            const float plateBase = IsLightTheme() ? 0.06f : 0.08f;
            m_chevronPlate->SetColor(D2D1::ColorF(ink, ink, ink,
                chevronDown ? plateBase * 0.65f : plateBase));
            ctx.FillRoundedRectangle(plate, m_chevronPlate.p);
        }
        const float alpha = chevronDown ? 0.75f
                          : (chevronHover ? 0.93f : 0.62f);
        m_chevronBrush->SetColor(D2D1::ColorF(ink, ink, ink, alpha));
        const float sw = (std::max)(1.6f, th * 0.055f);
        // Collapsed: mirror the (upward) path about the title-bar midline.
        // Row-vector matrices: A * B applies A first.
        ctx.SetTransform(isCollapsed
            ? D2D1::Matrix3x2F::Scale(1.0f, -1.0f)
                * D2D1::Matrix3x2F::Translation(0.0f, 2.0f * cy)
            : D2D1::Matrix3x2F::Identity());
        ctx.DrawGeometry(m_chevronPath.p, m_chevronBrush.p, sw, m_chevronStroke.p);
        ctx.SetTransform(D2D1::Matrix3x2F::Identity());
    };

    auto drawTitleText = [&](const D2D1_RECT_F& textRect) {
        const bool selectAll = renaming && view && view->titleSelectAll;
        if (!selectAll) {
            ctx.DrawText(title.c_str(), (UINT32)title.size(), m_titleFormat.p,
                textRect, m_textBrush.p, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            if (view && view->titleCaret >= 0) {
                const float inset = (std::min)(2.0f, th * 0.15f);
                float caretX = TitleCaretX(title, (size_t)view->titleCaret);
                caretX = (std::max)(textRect.left,
                    (std::min)(caretX, textRect.right - 1.5f));
                ctx.FillRectangle(D2D1_RECT_F{
                    caretX, textRect.top + inset,
                    caretX + 1.5f, textRect.bottom - inset}, m_textBrush.p);
            }
            return;
        }
        const float maxW = textRect.right - textRect.left;
        float textW = title.empty() ? 0.0f : maxW;
        if (!title.empty()) {
            IDWriteTextLayout* layout = EnsureTitleLayout(title);
            if (layout) {
                DWRITE_TEXT_METRICS tm = {};
                layout->GetMetrics(&tm);
                if (tm.width > 0.0f) textW = tm.width;
            }
        }
        textW = (std::min)(textW, maxW);
        float left = textRect.left;
        float right = left + textW;
        if (m_app.titleAlign == 1) {
            left = textRect.left + (maxW - textW) * 0.5f;
            right = left + textW;
        } else if (m_app.titleAlign == 2) {
            right = textRect.right;
            left = right - textW;
        }
        const float inset = (std::min)(2.0f, th * 0.15f);
        D2D1_RECT_F selection{
            (std::max)(textRect.left, left - inset), textRect.top + inset,
            (std::min)(textRect.right, right + inset), textRect.bottom - inset
        };
        if (m_titleSelBrush) {
            m_titleSelBrush->SetColor(D2D1::ColorF(
                m_app.accent[0], m_app.accent[1], m_app.accent[2], 0.90f));
            ctx.FillRectangle(selection, m_titleSelBrush.p);
        }
        ID2D1Brush* ink = m_textBrush.p;
        if (m_titleSelTextBrush) {
            m_titleSelTextBrush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f));
            ink = m_titleSelTextBrush.p;
        }
        ctx.DrawText(title.c_str(), (UINT32)title.size(), m_titleFormat.p,
            textRect, ink, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };

    // ── Collapsed: the whole window is the title bar (one rounded pill) ──
    if (collapsed) {
        D2D1_ROUNDED_RECT rr{{0, 0, w, h}, r, r};
        if (m_backdropBrush) ctx.FillRoundedRectangle(rr, m_backdropBrush.p);
        if (renaming) {
            // Edit highlight: dark blue behind white title text on the dark
            // palette, pale blue behind the dark text on the light one.
            const bool light = IsLightTheme();
            CComPtr<ID2D1SolidColorBrush> eb;
            ctx.CreateSolidColorBrush(D2D1::ColorF(
                light ? 0.80f : 0.10f, light ? 0.88f : 0.22f,
                light ? 1.00f : 0.42f, 0.92f), &eb);
            ctx.FillRoundedRectangle(rr, eb.p);
        } else {
            ctx.FillRoundedRectangle(rr, m_titleBrush.p);
        }
        if (m_topHiBrush) {
            if (m_topHiPath) ctx.FillGeometry(m_topHiPath.p, m_topHiBrush.p);
            else ctx.FillRectangle(D2D1_RECT_F{0, 0, w, 1.5f}, m_topHiBrush.p);
        }
        drawTitleText(TitleTextRect());
        drawChevron(true);
        if (m_borderGradBrush) ctx.DrawRoundedRectangle(rr, m_borderGradBrush.p, 1.0f);
        return true;
    }

    // ── Background ──
    D2D1_ROUNDED_RECT rr{{0, 0, w, h}, r, r};
    // Frosted glass: blurred desktop snapshot first, translucent tint on top.
    if (m_backdropBrush) {
        ctx.FillRoundedRectangle(rr, m_backdropBrush.p);
    }
    ctx.FillRoundedRectangle(rr, m_bgBrush.p);

    // ── Title bar ──
    // A flat FillRectangle would paint square corners over the window's
    // rounded top shape; the cached path carries the same top arcs.
    D2D1_RECT_F titleRect{0, 0, w, th};
    CComPtr<ID2D1SolidColorBrush> eb;
    ID2D1Brush* titleFill = m_titleBrush.p;
    if (renaming) {
        // Same edit highlight as the collapsed pill, tuned per palette.
        const bool light = IsLightTheme();
        ctx.CreateSolidColorBrush(D2D1::ColorF(
            light ? 0.80f : 0.10f, light ? 0.88f : 0.22f,
            light ? 1.00f : 0.42f, 0.92f), &eb);
        if (eb) titleFill = eb.p;
    }
    if (m_titleBarPath) ctx.FillGeometry(m_titleBarPath.p, titleFill);
    else ctx.FillRectangle(titleRect, titleFill);

    // ── Top highlight (subtle 3D edge) — cached brush, redraws are hot ──
    if (m_topHiBrush) {
        if (m_topHiPath) ctx.FillGeometry(m_topHiPath.p, m_topHiBrush.p);
        else ctx.FillRectangle(D2D1_RECT_F{0, 0, w, 1.5f}, m_topHiBrush.p);
    }

    // ── Separator ──
    D2D1_RECT_F sepRect{0, th - 0.5f, w, th + 0.5f};
    ctx.FillRectangle(sepRect, m_sepBrush.p);

    // ── Title text (right edge leaves room for the collapse chevron) ──
    {
        drawTitleText(TitleTextRect());
    }

    // ── Collapse chevron ──
    drawChevron(false);

    // ── Search box (mapped fences) ──
    float bodyTop = th;
    if (view && view->searchText) {
        float sh = m_app.searchH;
        bodyTop = th + sh;
        float sx = 8.0f, sy = th + 4.0f, sw = w - 16.0f, sbh = sh - 8.0f;
        // Search chrome is tinted with the title ink: white on dark, dark on
        // light, so the box and magnifier stay readable in both palettes.
        const float ink = IsLightTheme() ? 0.0f : 1.0f;

        // Field background
        D2D1_ROUNDED_RECT sbox{ {sx, sy, sx + sw, sy + sbh}, 4.0f, 4.0f };
        CComPtr<ID2D1SolidColorBrush> sb;
        ctx.CreateSolidColorBrush(D2D1::ColorF(ink, ink, ink, 0.07f), &sb);
        if (sb) ctx.FillRoundedRectangle(sbox, sb.p);
        CComPtr<ID2D1SolidColorBrush> se;
        ctx.CreateSolidColorBrush(D2D1::ColorF(ink, ink, ink, 0.10f), &se);
        if (se) ctx.DrawRoundedRectangle(sbox, se.p, 1.0f);

        // Magnifier icon (circle + handle)
        float mgCx = sx + 14.0f, mgCy = sy + sbh * 0.5f, mgR = 5.0f;
        CComPtr<ID2D1SolidColorBrush> mgb;
        ctx.CreateSolidColorBrush(D2D1::ColorF(ink, ink, ink, 0.35f), &mgb);
        if (mgb) {
            D2D1_ELLIPSE mgEllipse{ {mgCx, mgCy}, mgR, mgR };
            ctx.DrawEllipse(mgEllipse, mgb.p, 1.5f);
            float a45 = 3.14159f / 4.0f;
            float hx = mgCx + mgR * cosf(a45), hy = mgCy + mgR * sinf(a45);
            float hx2 = mgCx + (mgR + 3.5f) * cosf(a45);
            float hy2 = mgCy + (mgR + 3.5f) * sinf(a45);
            ctx.DrawLine({hx, hy}, {hx2, hy2}, mgb.p, 1.5f);
        }

        // Text or placeholder
        float tx = sx + 28.0f;
        D2D1_RECT_F stxt{ tx, sy, sx + sw - 8.0f, sy + sbh };
        if (view->searchText->empty()) {
            CComPtr<ID2D1SolidColorBrush> phb;
            ctx.CreateSolidColorBrush(D2D1::ColorF(ink, ink, ink, 0.25f), &phb);
            const wchar_t* kSearchHint = L"Rechercher\u2026";
            if (phb) ctx.DrawText(kSearchHint, (UINT32)wcslen(kSearchHint),
                m_listFormat.p, stxt, phb.p, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            m_searchTextW = 0.0f;   // caret at start of field
            m_searchTextCache.clear();
        } else {
            ctx.DrawText(view->searchText->c_str(), (UINT32)view->searchText->size(),
                m_listFormat.p, stxt, m_iconTextBrush.p,
                D2D1_DRAW_TEXT_OPTIONS_CLIP);
            if (*view->searchText != m_searchTextCache) {
                m_searchTextCache = *view->searchText;
                m_searchTextW = 0.0f;
                CComPtr<IDWriteTextLayout> layout;
                if (SUCCEEDED(m_dwFactory->CreateTextLayout(
                        view->searchText->c_str(), (UINT32)view->searchText->size(),
                        m_listFormat.p, 2000.0f, sbh, &layout)) && layout) {
                    DWRITE_TEXT_METRICS tm = {};
                    layout->GetMetrics(&tm);
                    m_searchTextW = tm.width;
                }
            }
        }

        // Caret (blinks regardless of whether text is present)
        if (view->caretOn) {
            float cx = tx + m_searchTextW + 1.0f;
            cx = (std::max)(tx, (std::min)(cx, stxt.right - 1.5f));
            CComPtr<ID2D1SolidColorBrush> cb;
            ctx.CreateSolidColorBrush(D2D1::ColorF(ink, ink, ink, 0.7f), &cb);
            if (cb) ctx.FillRectangle(
                D2D1_RECT_F{ cx, sy + 4.0f, cx + 1.5f, sy + sbh - 4.0f }, cb.p);
        }
    }

    // ── Loading placeholder (shown during folder mapping enumeration) ──
    if (view && view->loading && !collapsed) {
        const wchar_t* kLoading = L"Chargement\u2026";
        D2D1_RECT_F lr{ 4.0f, bodyTop, w - 4.0f, h };
        ctx.DrawText(kLoading, (UINT32)wcslen(kLoading),
            m_iconFormat.p, lr, m_iconTextBrush.p,
            D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // ── Icons (free placement: each entry carries its own position) ──
    if (!icons.empty() && !(view && view->loading)) {
        const bool listMode = (m_app.displayMode == 1);
        const float pad = 4.0f;   // same as kGridPad in fence_window.cpp

        // Explorer-style state plates share one rounded radius (half the
        // fence corner so the plate reads as a child of the panel).
        const float cellR = m_app.r * 0.5f;
        const size_t selCount = selectedPaths ? selectedPaths->size() : 0;

        // List mode: compact rows, small icon left, text right
        const float listIconSz = m_app.iconSize * 1.8f;
        const float listRowH = m_app.iconSize * 2.6f;

        int totalVisible = (int)icons.size();
        if (view && view->filter)
            totalVisible = (int)view->filter->size();

        for (int vi = 0; vi < totalVisible; vi++) {
            int i = view && view->filter ? (*view->filter)[vi] : vi;
            if (i < 0 || i >= (int)icons.size()) continue;
            float cx = icons[i].x, cy = icons[i].y;
            // L'extraction Shell et la recherche de sélection ne servent pas
            // pour les lignes qui seront ignorées par le dessin.
            float visY = cy - scrollY;
            if (listMode && (visY >= h || visY + listRowH <= bodyTop)) continue;
            const bool hovered  = i == hoverIcon;
            const bool selected = selectedPaths &&
                std::find(selectedPaths->begin(), selectedPaths->end(),
                          icons[i].path) != selectedPaths->end();
            const bool dragged  = dragActive && selected;
            const bool renamingThis = view && view->renameIcon == i &&
                                      view->iconRenameText != nullptr;

            const float cellW = listMode ? (w - 2 * pad) : m_app.cellW;
            const float cellH = listMode ? listRowH : m_app.cellH;
            const float iconSz = listMode ? listIconSz : m_app.imgSize;

            const float glyphAlpha = dragged ? 0.55f : 1.0f;
            auto* iconBmp = LoadFileIcon(icons[i].path);

            if (listMode) {
                // ── List mode: small icon left, text right ──
                // Apply scroll offset and clamp to the body area (below title bar).
                float clipTop = (std::max)(visY, bodyTop);
                float clipH = cellH - (clipTop - visY);
                if (clipH < cellH * 0.5f) continue;   // less than half visible → skip

                // Hover / selection plate (clipped to body)
                if ((hovered || selected) && !dragged && !renamingThis) {
                    float fillA, edgeA, cr, cg, cb;
                    if (selected) {
                        cr = m_app.accent[0]; cg = m_app.accent[1]; cb = m_app.accent[2];
                        fillA = hovered ? 0.34f : 0.26f;
                        edgeA = hovered ? 0.95f : 0.75f;
                    } else {
                        cr = cg = cb = 1.0f;
                        fillA = 0.12f;
                        edgeA = 0.28f;
                    }
                    D2D1_ROUNDED_RECT plate{{cx + 1, clipTop + 1,
                                             cx + cellW - 1, clipTop + clipH - 1},
                                            cellR, cellR};
                    CComPtr<ID2D1SolidColorBrush> fillB, edgeB;
                    ctx.CreateSolidColorBrush(D2D1::ColorF(cr, cg, cb, fillA), &fillB);
                    ctx.CreateSolidColorBrush(D2D1::ColorF(cr, cg, cb, edgeA), &edgeB);
                    if (fillB) ctx.FillRoundedRectangle(plate, fillB.p);
                    if (edgeB) ctx.DrawRoundedRectangle(plate, edgeB.p, 1.0f);
                }

                // Icon: vertically centered in the visible portion of the row
                float iconCY = clipTop + (std::max)(0.0f, clipH - listIconSz) * 0.5f;

                if (iconBmp && clipH > 2.0f) {
                    auto sz = iconBmp->GetSize();
                    float fit = (std::min)(listIconSz / sz.width, listIconSz / sz.height);
                    float drawW = sz.width * fit;
                    float drawH = sz.height * fit;
                    float dx = cx + 2.0f + (listIconSz - drawW) * 0.5f;
                    float dy = iconCY + (listIconSz - drawH) * 0.5f;
                    D2D1_RECT_F iconRect{dx, dy, dx + drawW, dy + drawH};
                    ctx.DrawBitmap(iconBmp, iconRect, glyphAlpha,
                                   INTERP_HIGH_QUALITY_CUBIC, nullptr);
                }

                // Text: positioned in the visible row portion
                float tx = cx + listIconSz + 8.0f;
                D2D1_RECT_F textRect{tx, clipTop, cx + cellW - 4.0f, clipTop + clipH};
                auto* listFmt = m_listFormat.p ? m_listFormat.p : m_iconFormat.p;
                auto* textBrush = selected ? m_textBrush.p : m_iconTextBrush.p;
                if (renamingThis) {
                    textRect.top += 1.0f;
                    textRect.bottom = (std::min)(h, textRect.bottom) - 1.0f;
                    DrawIconRename(*view, textRect, listFmt, false);
                } else if (dragged) {
                    CComPtr<ID2D1SolidColorBrush> faded;
                    ctx.CreateSolidColorBrush(D2D1::ColorF(
                        m_app.iconText[0], m_app.iconText[1], m_app.iconText[2],
                        m_app.iconText[3] * glyphAlpha), &faded);
                    ctx.DrawText(icons[i].name.c_str(), (UINT32)icons[i].name.size(),
                        listFmt, textRect, faded ? faded.p : m_iconTextBrush.p,
                        D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
                } else {
                    ctx.DrawText(icons[i].name.c_str(), (UINT32)icons[i].name.size(),
                        listFmt, textRect, textBrush,
                        D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
                }
            } else {
                // ── Grid mode ──
                // Hover / selection plate
                if ((hovered || selected) && !dragged && !renamingThis) {
                    float fillA, edgeA, cr, cg, cb;
                    if (selected) {
                        cr = m_app.accent[0]; cg = m_app.accent[1]; cb = m_app.accent[2];
                        fillA = hovered ? 0.34f : 0.26f;
                        edgeA = hovered ? 0.95f : 0.75f;
                    } else {
                        cr = cg = cb = 1.0f;
                        fillA = 0.12f;
                        edgeA = 0.28f;
                    }
                    D2D1_ROUNDED_RECT plate{{cx + 1, cy + 1,
                                             cx + cellW - 1, cy + cellH - 1},
                                            cellR, cellR};
                    CComPtr<ID2D1SolidColorBrush> fillB, edgeB;
                    ctx.CreateSolidColorBrush(D2D1::ColorF(cr, cg, cb, fillA), &fillB);
                    ctx.CreateSolidColorBrush(D2D1::ColorF(cr, cg, cb, edgeA), &edgeB);
                    if (fillB) ctx.FillRoundedRectangle(plate, fillB.p);
                    if (edgeB) ctx.DrawRoundedRectangle(plate, edgeB.p, 1.0f);
                }

                if (iconBmp) {
                    auto sz = iconBmp->GetSize();
                    float fit = (std::min)(iconSz / sz.width, iconSz / sz.height);
                    float drawW = sz.width * fit;
                    float drawH = sz.height * fit;
                    float ix = cx + (cellW - drawW) * 0.5f;
                    float iy = cy + 2.0f + (iconSz - drawH) * 0.5f;
                    D2D1_RECT_F iconRect{ix, iy, ix + drawW, iy + drawH};
                    ctx.DrawBitmap(iconBmp, iconRect, glyphAlpha,
                                   INTERP_HIGH_QUALITY_CUBIC, nullptr);
                }

                D2D1_RECT_F textRect{cx, cy + iconSz + 4.0f, cx + cellW, cy + cellH};
                if (renamingThis) {
                    textRect.left += 2.0f;
                    textRect.right -= 2.0f;
                    textRect.bottom = (std::min)(h, textRect.bottom);
                    DrawIconRename(*view, textRect, m_iconFormat.p, true);
                } else if (dragged) {
                    CComPtr<ID2D1SolidColorBrush> faded;
                    ctx.CreateSolidColorBrush(D2D1::ColorF(
                        m_app.iconText[0], m_app.iconText[1], m_app.iconText[2],
                        m_app.iconText[3] * glyphAlpha), &faded);
                    ctx.DrawText(icons[i].name.c_str(), (UINT32)icons[i].name.size(),
                        m_iconFormat.p, textRect, faded ? faded.p : m_iconTextBrush.p,
                        D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
                } else if (selected && selCount == 1) {
                    auto labelCacheMatches = [&]() {
                        return icons[i].path == m_selLabelPath &&
                               icons[i].name == m_selLabelName &&
                               cellW == m_selLabelCellW && cellH == m_selLabelCellH;
                    };
                    if (!labelCacheMatches()) {
                        // Do not reuse the previous label's box if measurement
                        // fails: path alone does not identify the rendered text.
                        m_selLabelPath.clear();
                        m_selLabelName.clear();
                        CComPtr<IDWriteTextLayout> layout;
                        if (SUCCEEDED(m_dwFactory->CreateTextLayout(
                                icons[i].name.c_str(), (UINT32)icons[i].name.size(),
                                m_iconFormat.p, cellW, cellH, &layout)) && layout) {
                            DWRITE_TEXT_METRICS tm = {};
                            layout->GetMetrics(&tm);
                            m_selLabelW = tm.width;
                            m_selLabelH = tm.height;
                            m_selLabelPath = icons[i].path;
                            m_selLabelName = icons[i].name;
                            m_selLabelCellW = cellW;
                            m_selLabelCellH = cellH;
                        }
                    }
                    if (labelCacheMatches()) {
                        float bx = cx + (cellW - m_selLabelW) * 0.5f;
                        D2D1_ROUNDED_RECT box{
                            {bx - 3.0f, textRect.top - 1.0f,
                             bx + m_selLabelW + 3.0f, textRect.top + m_selLabelH + 1.5f},
                            m_app.r * 0.25f, m_app.r * 0.25f};
                        CComPtr<ID2D1SolidColorBrush> boxB;
                        ctx.CreateSolidColorBrush(D2D1::ColorF(
                            m_app.accent[0], m_app.accent[1], m_app.accent[2], 0.92f), &boxB);
                        if (boxB) ctx.FillRoundedRectangle(box, boxB.p);
                    }
                    ctx.DrawText(icons[i].name.c_str(), (UINT32)icons[i].name.size(),
                        m_iconFormat.p, textRect, m_textBrush.p,
                        D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
                } else if (selected) {
                    ctx.DrawText(icons[i].name.c_str(), (UINT32)icons[i].name.size(),
                        m_iconFormat.p, textRect, m_textBrush.p,
                        D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
                } else {
                    ctx.DrawText(icons[i].name.c_str(), (UINT32)icons[i].name.size(),
                        m_iconFormat.p, textRect, m_iconTextBrush.p,
                        D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_NO_SNAP);
                }
            }
        }
    }

    // No-results placeholder (filter active, zero matches)
    if (view && view->filter && view->filter->empty() && view->searchText &&
        !view->searchText->empty() && !icons.empty()) {
        const wchar_t* kNoResults = L"Aucun résultat";
        D2D1_RECT_F nr{ 4.0f, bodyTop, w - 4.0f, h };
        ctx.DrawText(kNoResults, (UINT32)wcslen(kNoResults),
            m_iconFormat.p, nr, m_iconTextBrush.p,
            D2D1_DRAW_TEXT_OPTIONS_CLIP);
    }

    // ── List-mode scrollbar ──
    if (m_app.displayMode == 1 && !icons.empty()) {
        float rowH = m_app.iconSize * 2.6f;
        float contentH = h - bodyTop;
        int visCount = view && view->filter ? (int)view->filter->size() : (int)icons.size();
        float totalH = (float)visCount * rowH;
        float maxScroll = totalH - contentH;
        if (maxScroll > 0) {
            float sbW = 6.0f;
            float sbPad = 2.0f;
            float trackTop = bodyTop + sbPad;
            float trackBot = h - sbPad;
            float trackX = w - sbW - sbPad;
            float trackH = trackBot - trackTop;
            float thumbH = (std::max)(20.0f, trackH * contentH / totalH);
            float thumbTop = trackTop + (scrollY / maxScroll) * (trackH - thumbH);

            D2D1_ROUNDED_RECT track{{trackX, trackTop, trackX + sbW, trackBot},
                                    sbW * 0.5f, sbW * 0.5f};
            CComPtr<ID2D1SolidColorBrush> tb;
            ctx.CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.08f), &tb);
            if (tb) ctx.FillRoundedRectangle(track, tb.p);

            D2D1_ROUNDED_RECT thumb{{trackX, thumbTop, trackX + sbW, thumbTop + thumbH},
                                    sbW * 0.5f, sbW * 0.5f};
            CComPtr<ID2D1SolidColorBrush> mb;
            ctx.CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 0.25f), &mb);
            if (mb) ctx.FillRoundedRectangle(thumb, mb.p);
        }
    }

    // ── Rubber-band marquee (left-drag multi-select, desktop style) ──
    // Square corners like Explorer's band. The brushes are cached (redraws
    // fire on every mouse move while the band is up) and share the accent
    // color with the selection plates; the light fill keeps swept icons
    // visible through the band.
    if (marquee && marquee->right > marquee->left && marquee->bottom > marquee->top) {
        D2D1_RECT_F mr{(float)marquee->left, (float)marquee->top,
                       (float)marquee->right, (float)marquee->bottom};
        if (m_marqueeFillBrush) ctx.FillRectangle(mr, m_marqueeFillBrush.p);
        if (m_marqueeEdgeBrush) ctx.DrawRectangle(mr, m_marqueeEdgeBrush.p, 1.0f);
    }

    // ── Border (drawn last, on top): vertical gradient, bright top edge ──
    if (m_borderGradBrush) ctx.DrawRoundedRectangle(rr, m_borderGradBrush.p, 1.0f);

    // ── Drag-over accent ──
    if (dragOver) {
        CComPtr<ID2D1SolidColorBrush> hl2;
        ctx.CreateSolidColorBrush(D2D1::ColorF(
            m_app.accent[0], m_app.accent[1], m_app.accent[2], 0.55f), &hl2);
        if (hl2) {
            D2D1_ROUNDED_RECT hlRR{{1.5f, 1.5f, w - 1.5f, h - 1.5f}, r - 1, r - 1};
            ctx.DrawRoundedRectangle(hlRR, hl2.p, 2.0f);
        }
    }

    return true;
}

bool RenderContext::Resize(UINT w, UINT h) {
    if (!m_wicFactory || !m_d2dFactory || w == 0 || h == 0) return false;
    m_iconCache.clear();
    // Backdrop belongs to the old render target / old size; FenceWindow
    // re-captures it right after the resize settles.
    m_backdropBrush.Release();
    m_backdropBmp.Release();
    m_bgBrush.Release(); m_titleBrush.Release(); m_sepBrush.Release();
    m_textBrush.Release(); m_iconTextBrush.Release();
    m_titleSelBrush.Release(); m_titleSelTextBrush.Release();
    m_titleLayout.Release();
    m_titleLayoutText.clear();
    m_iconRenameLayout.Release();
    m_iconRenameBackground.Release();
    m_iconRenameAccent.Release();
    m_borderGradBrush.Release(); m_topHiBrush.Release();
    m_marqueeFillBrush.Release(); m_marqueeEdgeBrush.Release();
    m_chevronBrush.Release(); m_chevronPlate.Release();
    m_titleFormat.Release(); m_iconFormat.Release(); m_listFormat.Release();
    m_d2dTarget.Release();
    m_wicBitmap.Release();

    // Détruire l'ancien DIB avant toute allocation : un échec ci-dessous doit
    // laisser Present sans surface, jamais avec des dimensions et un DIB de tailles différentes.
    if (m_memDC) {
        if (m_oldBmp) SelectObject(m_memDC, m_oldBmp);
        DeleteDC(m_memDC);
        m_memDC = nullptr;
    }
    if (m_dib) { DeleteObject(m_dib); m_dib = nullptr; }
    m_oldBmp = nullptr;

    m_width = w; m_height = h;
    if (FAILED(m_wicFactory->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA,
                                          WICBitmapCacheOnLoad, &m_wicBitmap)))
        return false;

    D2D1_RENDER_TARGET_PROPERTIES rt = {};
    rt.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
    rt.pixelFormat = { DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED };
    rt.dpiX = 96.0f; rt.dpiY = 96.0f;   // 1 DIP == 1 physical pixel (see ctor)
    rt.usage = D2D1_RENDER_TARGET_USAGE_NONE;
    rt.minLevel = D2D1_FEATURE_LEVEL_DEFAULT;
    if (FAILED(m_d2dFactory->CreateWicBitmapRenderTarget(m_wicBitmap, &rt,
                                                         &m_d2dTarget)) ||
        !m_d2dTarget) {
        m_d2dTarget.Release();
        return false;
    }
    RebuildStyles();   // brushes + text formats against the fresh target
    return CreateDibDC();
}

bool RenderContext::CopyWicToDib() {
    CComPtr<IWICBitmapLock> lock;
    if (!m_wicBitmap || !m_memDC || !m_dib || !m_oldBmp) return false;
    if (FAILED(m_wicBitmap->Lock(nullptr, WICBitmapLockRead, &lock)) || !lock)
        return false;
    UINT bufSize = 0; BYTE* src = nullptr;
    if (FAILED(lock->GetDataPointer(&bufSize, &src)) || !src)
        return false;
    if ((size_t)bufSize < (size_t)m_width * m_height * 4) return false;

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = m_width;
    bmi.bmiHeader.biHeight = -(int)m_height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    // SetDIBits requires the destination bitmap to be out of every DC.
    // Restore the selection immediately afterwards for UpdateLayeredWindow.
    SelectObject(m_memDC, m_oldBmp);
    int rows = SetDIBits(m_memDC, m_dib, 0, m_height, src, &bmi, DIB_RGB_COLORS);
    SelectObject(m_memDC, m_dib);
    return rows != 0;
}

bool RenderContext::Present(HWND hwnd, int x, int y) {
    if (!CopyWicToDib()) return false;
    HDC screenDC = GetDC(nullptr);
    if (!screenDC) return false;
    BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    POINT ptDst = { x, y }, ptSrc = { 0, 0 };
    // UpdateLayeredWindow positions a WS_CHILD in its parent's client
    // coordinates (it routes through SetWindowPos); callers pass screen
    // coordinates, so translate when the window is a child. On a display
    // whose virtual origin is (0,0) the two spaces coincide — that is the
    // only reason this ever worked single-monitor.
    if (GetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD) {
        HWND parent = GetParent(hwnd);
        if (parent) ScreenToClient(parent, &ptDst);
    }
    SIZE size = { (int)m_width, (int)m_height };
    BOOL presented = UpdateLayeredWindow(hwnd, screenDC, &ptDst, &size,
        m_memDC, &ptSrc, 0, &blend, ULW_ALPHA);
    ReleaseDC(nullptr, screenDC);
    return presented != FALSE;
}
