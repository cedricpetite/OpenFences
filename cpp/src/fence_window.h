#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <string>
#include <string_view>
#include <vector>
#include <memory>
#include <algorithm>
#include "render.h"

#define WM_FENCE_DELETE  (WM_APP + 100)
#define WM_FENCE_RESHOW  (WM_APP + 101)   // posted to undo an external hide (Win+D)
#define WM_FENCE_REFRESH (WM_APP + 102)   // source folder changed → re-enumerate
#define WM_FENCE_NEW     (WM_APP + 103)   // create a fence (wParam = near HWND)
#define WM_FENCE_RAISE   (WM_APP + 104)   // click in a fence: raise every fence

inline constexpr int kMaxFenceDimension = 7680;
inline constexpr int kMaxFencePixels = 33554432;

struct FenceData {
    std::wstring id, title;
    int x, y, w, h;
    std::wstring sourceFolder;
    int sortCol = 0;        // 0=Name, 1=DateModified, 2=Size, 3=Type
    bool sortAsc = true;
    // Keep the icons sorted by name after every change that adds or moves one
    // (drop, rename, drag), so the fence always reads alphabetically.
    bool autoSort = false;
    // Fit the window height to the content (icons, list rows, title/search
    // bands) instead of a user-chosen height. Vertical resizing is disabled
    // while this is on; the width stays free.
    bool autoHeight = false;
};

class FenceWindow {
public:
    FenceWindow(const FenceData& data);
    ~FenceWindow();

    HWND Hwnd() const { return m_hwnd; }
    void Show();
    void Hide();
    void Redraw();
    void SetIcons(const std::vector<IconEntry>& entries);
    // atX/atY = desired cell *center* (drop point); the icon snaps to the
    // nearest free cell of the icon grid
    void AddIcon(const std::wstring& name, const std::wstring& path, float atX, float atY);
    /// Re-snap every icon onto the icon grid and resolve overlaps. Call after
    /// anything that moves the grid (resize, title-bar height change).
    void RelayoutIcons();
    /// Follow a desktop icon-size change (polled by the owner window, which
    /// measures the live size once per tick via QueryDesktopIconSizePx and
    /// passes it to every fence): adopt the new glyph/cell metrics, re-seat
    /// the icons, repaint. Skipped while a drag/move/resize gesture is live
    /// so it is never fought mid-gesture; the fence catches up on the next
    /// poll once the gesture ends.
    void SyncDesktopIconSize(int physicalPx);
    /// Debounced frosted-glass backdrop re-capture (~150 ms, on the fence's
    /// own timer-2). The owner window fans this out on WM_DISPLAYCHANGE /
    /// WM_SETTINGCHANGE: those broadcasts only reach top-level windows, and
    /// fences are children of explorer's icon list, so they never see them.
    /// Safe to call repeatedly — SetTimer restarts the countdown.
    void ScheduleBackdropRefresh();
    /// Put the fence back at its saved screen position when something moved
    /// it without a user gesture — the desktop icon list shifts when the
    /// virtual screen origin moves (monitor plugged in left/above), and a
    /// child keeps parent-relative coordinates, so it would drift with the
    /// parent. An anchor that fell off-screen (its monitor unplugged) is
    /// clamped into the nearest monitor's work area. Called from the owner
    /// window's 300ms tick; no-op while a move/resize/drag is live.
    void RestoreAnchor();
    /// A fence created while the desktop host was unavailable starts life as
    /// a top-level popup. Called from the owner's tick: once explorer's icon
    /// list exists, become its WS_CHILD at the same screen position, so the
    /// fence joins the desktop tree (Win+D, parking, icon-list geometry)
    /// again. No-op for fences that are already children.
    void EnsureHosted();
    /// Bring-to-front mode: detach from the desktop tree so the fence becomes
    /// a top-level window raised above other applications. `stayOnTop` keeps
    /// it in the topmost band (the user's persistent option); otherwise any
    /// activated window may cover it again, like a normal window. Coming
    /// back is a full rebuild of the fences (see main.cpp), so there is no
    /// reverse operation here. The saved screen position (m_x / m_y) is
    /// unchanged by the detach.
    void DetachToTopLevel(bool stayOnTop);
    /// Switch an already-detached fence between topmost and normal z-order.
    void SetTopmost(bool on);
    bool IsFloating() const { return m_floating; }
    void SetDragOver(bool over);
    FenceData GetData() const;
    RenderContext& GetRender() { return *m_render; }
    const std::vector<IconEntry>& Icons() const { return m_icons; }
    // Vrai pendant un drag, un déplacement, un redimensionnement ou un rectangle
    // de sélection : les mutations indexées doivent alors être différées.
    bool HasActiveGesture() const {
        return m_dragIcon >= 0 || m_moving || m_resizeMask || m_marquee || m_iconRenameSelecting;
    }

    void EnterRename();
    void ExitRename(bool commit);
    /// In-place icon rename: an edit box replaces the icon label. The commit
    /// only changes the entry's display name (saved as "name" in
    /// config.json) — the file on disk is never renamed.
    void EnterIconRename(int idx);
    void ExitIconRename(bool commit);

    void ToggleCollapse();
    bool IsCollapsed() const { return m_collapsed; }
    /// Full (expanded) height: the live height, or the remembered one while
    /// collapsed. Used when carrying a fence across an explorer restart.
    int ExpandedHeight() const {
        return m_collapsed ? m_expandedH : (int)m_render->Height();
    }
    /// While collapsed, re-apply the window height so a live-edited title bar
    /// height shows immediately (no-op when expanded).
    void SyncCollapsedSize();

    // Display mode save/restore: called by the settings panel before/after
    // switching between grid (0) and list (1) mode.
    void SaveGridLayout();
    void RestoreGridLayout();

    // Folder mapping: replace fence contents with the files inside a folder,
    // and watch it for live updates.
    const std::wstring& SourceFolder() const { return m_sourceFolder; }
    void MapToFolder(const std::wstring& folderPath);
    void UnmapFolder();
    void RefreshFromSource();

    // Sort (mapped fences only): read/write the current sort column and
    // direction. SetSort applies immediately + relayouts; SetSortPreset
    // stores values for the next enumeration without re-sorting.
    void SetSort(int column, bool ascending);
    void SetSortPreset(int column, bool ascending);

    // Automatic sort: when enabled, the icons are re-sorted by name after
    // every change that adds or moves one (drop, rename, drag). Persisted
    // per fence (config.json "autoSort").
    bool AutoSortEnabled() const { return m_autoSort; }
    void SetAutoSort(bool on);

    // Automatic height: when on, the window height follows the content.
    bool AutoHeightEnabled() const { return m_autoHeight; }
    void SetAutoHeight(bool on);
    /// Re-fit the window to its content now (no-op when the option is off,
    /// the fence is collapsed, or a re-fit is already in flight).
    void ApplyAutoHeight();

    // Search / filter (mapped fences only)
    bool IsMapped() const { return !m_sourceFolder.empty(); }
    float ContentTop() const;
    int  SortColumn() const { return m_sortColumn; }
    bool SortAscending() const { return m_sortAscending; }
    void ClearSearch();

    static void RegisterClass(HINSTANCE hInst);
    /// The desktop window fences are parented to: Progman, or the WorkerW
    /// that hosts SHELLDLL_DefView. Being a child of the desktop tree is
    /// what keeps fences visible through Win+D (the shell only hides
    /// foreign top-level windows). Null when explorer is not up yet.
    static HWND DesktopHost();
    static void SetOwner(HWND owner) { s_owner = owner; }
    static HWND Owner() { return s_owner; }
    static const wchar_t* ClassName() { return L"OpenFencesFence"; }
    /// Drop the app-wide undo history and icon clipboard. Both key off fence
    /// HWNDs, which Windows can recycle after a zone is deleted or rebuilt
    /// across an explorer restart; stale entries would target the wrong zone.
    static void ClearTransientState();
    // Vrai pendant une boucle imbriquée (OLE, menu, confirmation) qui conserve
    // des pointeurs de zones sur sa pile d'appels.
    static bool IsNestedOperationActive();
    static void BeginNestedOperation();
    static void EndNestedOperation();

private:
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    // Make this fence own the keyboard focus (attaches our input queue to the
    // foreground thread when needed) so F2 and rename editing can work.
    void TakeKeyboardFocus();
    void CaptureBackdrop();   // re-snapshot the desktop behind the fence
    int  HitTestIcon(int mx, int my) const;   // → icon index or -1
    void ClampIconPos(float& x, float& y) const;

    // ── Icon grid (desktop-style snap-to-grid placement) ──
    // The fence body is tiled with cellW×cellH cells; icons always rest on a
    // cell. Placement is free (any cell), but positions snap on release and
    // cells never hold two icons — same rules as the Windows desktop.
    struct IconGrid { int cols, rows; float x0, y0, cw, ch; };
    IconGrid GetIconGrid() const;                 // grid metrics for this fence
    int  CellOf(const IconEntry& e) const;        // nearest cell index (r*cols+c)
    void PlaceIconAt(IconEntry& e, int cell) const;   // seat on the cell top-left
    int  FindFreeCell(int prefer, const std::vector<int>& occupied) const;
    // Same-row-first, drag-direction-first variant used when pushing a cell's
    // occupant out of the way (desktop icons flow sideways along the row).
    int  FindPushCell(int prefer, const std::vector<int>& occupied, int dirX) const;
    std::vector<int> OccupiedCells(const std::vector<int>& excludes) const;
    void PushOccupantOf(int cell, const std::vector<int>& excludes, int dirX = 0);
    void PushGroupOut();             // clear bystanders from every cell the
                                     // dragged group currently covers
    void SettleDragGroup();          // snap every member + end the drag
    // The gesture left the fence: switch from the internal capture drag to a
    // real shell drag so the item can land on another fence or in Explorer.
    void BeginShellDrag();
    void RemoveIconsByPath(const std::vector<std::wstring>& paths);
    static HWND s_owner;

    HWND m_hwnd = nullptr;
    std::unique_ptr<RenderContext> m_render;
    std::wstring m_title, m_id;
    std::vector<IconEntry> m_icons;
    int m_x = 0, m_y = 0;

    bool m_dragOver = false;
    // True while the app itself has hidden the fence (tray "hide all").
    // External hides (Win+D) leave it false and are undone via WM_FENCE_RESHOW.
    bool m_appHidden = false;
    bool m_floating = false;    // detached from the desktop, shown topmost

    // In-fence icon dragging (mouse capture based). The press picks up the
    // WHOLE selection: one icon when the press collapsed the selection to a
    // single icon, a group when it landed on a member of a marquee
    // multi-selection. The group follows the cursor by one shared delta;
    // bystanders are pushed aside live and every member snaps to its own
    // free cell on release.
    int   m_dragIcon = -1;        // the pressed icon (gesture sentinel)
    int   m_dragHoverCell = -1;   // grid cell currently under the pressed icon
    int   m_dragDirX = 0;         // last horizontal drag direction (-1 / +1);
                                  // pushed occupants flow that way along the row
    struct DragStart { int idx; float x, y; };   // per-member lift-off state;
    std::vector<DragStart> m_dragGroup;          // indexes stay valid for the
                                                 // whole gesture (no reorders
                                                 // happen mid-drag)
    std::vector<int> m_dragExcludes;             // group indexes, for occupancy
    bool  m_dragMoved = false;    // cursor passed the system drag threshold
    int   m_dragGrabX = 0, m_dragGrabY = 0;   // LBUTTONDOWN point (client)

    // Internal icon clipboard (Ctrl+C / Ctrl+X / Ctrl+V), shared app-wide.
    // A cut only removes the source entries after a successful paste.
    void CopySelection(bool cut);
    void PasteClipboard();
    // Recycle-bin delete for the whole selection, confirmation included.
    // Used when the shell's single-item context menu cannot cover it.
    void DeleteSelectedIcons();
    // Confirmation before dropping entries from the zone (files untouched).
    bool ConfirmRemoveFromZone(int count);

    // Explorer-style icon states. Hover is an index; the selection is a set
    // of paths (keyed, not indexed, so it survives the bring-to-front
    // reorder a drag performs).
    int m_hoverIcon = -1;
    std::vector<std::wstring> m_selectedPaths;
    // Anchor for Shift+click range selection (path-keyed: the bring-to-front
    // reorder a press performs invalidates indexes).
    std::wstring m_selAnchorPath;
    // Selection is exclusive app-wide: selecting here clears every other
    // fence (one highlighted zone at a time, like the desktop itself).
    void ClaimSelection();
    bool IsPathSelected(const std::wstring& path) const;
    void ClearSelection();
    void SelectOnly(int idx);     // selection = { icon }; idx < 0 clears
    int  SelectedIndex() const;   // first selected icon's index, or -1
    void BringSelectedToFront();  // draw order: selected icons on top
    void PruneSelectionToIcons(bool visibleOnly = false);
    void SelectVisibleRange(int anchorIdx, int targetIdx);

    // Keyboard navigation: arrows move the selection over the grid (or the
    // list order), Home/End jump to the ends, Page keys page the list,
    // Shift extends from the anchor, Enter opens, Escape clears.
    bool IconVisible(int idx) const;   // respects a live search filter
    int  NeighborIcon(int from, int dx, int dy) const;   // spatial step
    void NavigateIcons(int vk, bool extend);
    void ScrollIconIntoView(int idx);  // list mode only
    void OpenSelection();
    void OpenIcon(std::wstring path);
    bool ReplaceIconSource(const std::wstring& oldPath, const std::wstring& newPath);

    // Marquee (left-drag rubber band) multi-select, desktop style: the band
    // selects every icon whose cell it touches, live while it sweeps. Ctrl
    // at press time keeps the current selection and adds to it instead of
    // replacing it; a press that never passes the drag threshold is a plain
    // click and only clears the selection.
    bool m_marquee = false;
    bool m_marqueeMoved = false;   // cursor passed the system drag threshold
    bool m_marqueeAdd = false;     // Ctrl held at press → additive
    int  m_marqAX = 0, m_marqAY = 0;   // anchor (client)
    int  m_marqCX = 0, m_marqCY = 0;   // live cursor (client)
    std::vector<std::wstring> m_marqueeBase;   // selection at press (additive)
    RECT MarqueeRect() const;      // normalized, clamped to the fence body
    void UpdateMarqueeSelection();

    // Manual move / resize. A desktop-child window cannot ride DefWindowProc's
    // HTCAPTION drag or edge-size loops (those only work for top-level
    // windows), so both are reimplemented with mouse capture.
    bool m_moving = false;
    int  m_moveOffX = 0, m_moveOffY = 0;    // cursor offset from the origin
    int  m_resizeMask = 0;                  // 1=left 2=right 4=top 8=bottom
    int  m_resizeHT = 0;                    // HT* code → sizing cursor while dragging
    RECT m_resizeStart = {};                // rect at drag start (parent-client)
    int  m_resizePtX = 0, m_resizePtY = 0;  // cursor at drag start (parent-client)

    bool m_renaming = false;
    // Last click landed on the title bar: F2 then renames the zone, not a
    // selected icon (which stays selected when the title is clicked).
    bool m_titleFocus = false;
    std::wstring m_renameBuf;
    size_t m_titleRenameCaret = 0;
    bool m_titleRenameSelectAll = false;
    int  m_renameIcon = -1;           // icon being renamed (-1 = none)
    std::wstring m_iconRenameBuf;     // base name (extension kept separately)
    std::wstring m_iconRenameExt;
    size_t m_iconRenameCaret = 0;     // insertion point inside m_iconRenameBuf
    size_t m_iconRenameAnchor = 0;
    bool m_iconRenameSelecting = false;
    void ReplaceIconRenameSelection(std::wstring_view replacement);
    bool m_cursorVisible = false;
    UINT_PTR m_cursorTimer = 0;

    // ── Display mode save/restore state ──
    int  m_gridH = 0;
    std::vector<std::pair<float, float>> m_gridPositions;

    // List-mode scroll
    float m_listScroll = 0;
    bool  m_scrollbarDrag = false;
    float m_scrollDragStartY = 0;
    float m_scrollDragStartOffset = 0;
    float ListMaxScroll() const;
    void  ClampListScroll();

    // ── Folder mapping (source folder + change notification) ──
    std::wstring m_sourceFolder;
    bool m_refreshPending = false;
    UINT_PTR m_sourceWatchId = 0;
    HANDLE m_stopEvent = nullptr;
    void StartSourceWatch();
    void StopSourceWatch();
    void EnumerateSourceFolder(bool keepPositions);
    static DWORD WINAPI ChangeThreadProc(LPVOID param);

    // ── Sort state (mapped fences only) ──
    int  m_sortColumn = 0;        // 0=Name, 1=DateModified, 2=Size, 3=Type
    bool m_sortAscending = true;
    bool m_sortInitialized = false;
    bool m_autoSort = false;      // re-sort by name on every add/move
    bool m_autoHeight = false;    // window height follows the content
    bool m_autoHeightBusy = false; // re-entrancy guard for our own resize
    void ApplySort();
    void SortIconsByName();       // one sort pass + relayout + save
    void AutoSortIfEnabled();     // SortIconsByName when m_autoSort

    // ── Search / filter (mapped fences only) ──
    bool m_loading = false;   // shown during folder enumeration
    std::wstring m_searchText;
    bool m_searchFocused = false;
    std::vector<int>  m_filterIdx;
    std::vector<BYTE> m_filterBits;  // O(1) visibility for marquee/drag
    bool SearchActive() const { return !m_searchText.empty(); }
    int  VisibleCount() const;
    void RebuildFilter();
    void RelayoutFiltered();
    void FocusSearch();

    // Collapse / expand (arrow in the title bar's top-right corner).
    // Caption-button semantics: the press only ARMS the button (plate shows);
    // the fence toggles on release, and only while the cursor is still over
    // the button — same as real window caption buttons.
    bool m_collapsed = false;
    bool m_chevronHover = false;
    bool m_chevronDown = false;
    int  m_expandedH = 0;       // full height remembered while collapsed
    // Icon metrics changed while collapsed: the grid cannot be rebuilt with
    // the window folded (its height is just the title bar), so the relayout
    // is deferred until the fence expands again.
    bool m_relayoutPending = false;
};
