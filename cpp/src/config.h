#pragma once
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <string>

/// App-wide persistence.
///
/// State lives in ONE JSON file, config.json next to the executable
/// (nlohmann/json): the "hide all fences" flag and every fence
/// with its layout, per-fence appearance and icons. The autostart flag is
/// deliberately NOT in this file — Windows reads it from the HKCU Run key,
/// so the registry value is the single source of truth for it.
///
/// Writes are debounced (Config::MarkDirty) because many interactions fire
/// bursts of changes (drag = dozens of moves); a normal exit saves once more
/// synchronously so nothing rides on the debounce.
namespace Config {

/// Full path of the settings file (config.json next to the executable).
const std::wstring& Path();

/// Serialize the current app state to Path(). Atomic: writes a .tmp file
/// first, then renames it over the target, so a crash mid-write can never
/// corrupt the existing settings. Returns false when nothing could be
/// written (read-only folder, sharing, …) — callers treat saves as
/// best-effort and never surface the failure to the user.
bool SaveNow();

/// Schedule a debounced SaveNow (~0.8 s after the last change) on the owner
/// window's timer-3. Safe to call from any interaction handler.
void MarkDirty();

/// Restore saved state: creates the persisted fences (layout + appearance +
/// icons) and applies hide-all. Returns false when the file is missing,
/// unreadable or lacks the expected root shape — the caller then falls back
/// to recovery or defaults, so a corrupt file can never prevent startup.
bool LoadApp();

/// Autostart with Windows: presence of the "openFences" value under
/// HKCU\Software\Microsoft\Windows\CurrentVersion\Run (data = quoted exe
/// path). SetAutoStart(false) simply deletes the value.
bool AutoStartEnabled();
void SetAutoStart(bool enable);

/// Alignment grid for moving fences, in 96-DPI design pixels (0 = free
/// movement). While a fence is dragged its origin snaps to multiples of the
/// grid, so neighbouring fences line up horizontally and vertically.
int  SnapGrid();
void SetSnapGrid(int designPx);   // persists via the debounced save

/// Thème global appliqué à toutes les zones : 0 = sombre, 1 = clair,
/// 2 = automatique (suit le réglage clair/sombre de Windows).
///
/// `AppliedTheme` retient le thème réellement appliqué la dernière fois
/// (0 ou 1). Il sert de garde au démarrage : si le thème effectif n'a pas
/// changé, les couleurs personnalisées d'une zone ne sont pas écrasées.
int  Theme();
int  AppliedTheme();
void SetTheme(int choice);                 // 0/1/2, persisted on the debounce
void SetAppliedTheme(int effective);       // 0/1, persisted on the debounce

/// True when Windows itself is set to the light app theme
/// (HKCU\...\Themes\Personalize\AppsUseLightTheme). Read-only.
bool WindowsPrefersLight();

/// Safety copy of the last known-good configuration: SaveNow copies the
/// existing file to `config.json.bak` (atomically) before replacing it,
/// but only while that existing file still has the expected valid shape.
/// A corrupt config.json therefore never overwrites the last good backup.
///
/// True when `config.json.bak` exists and is itself a valid configuration.
bool BackupAvailable();

/// Replace the unreadable config.json with the valid backup (atomic).
/// The caller then calls LoadApp() again. Returns false when the backup is
/// missing/invalid or the copy fails.
bool RestoreBackup();

} // namespace Config
