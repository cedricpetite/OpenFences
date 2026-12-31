#include "config.h"
#include "fence_window.h"
#include <nlohmann/json.hpp>
#include <vector>
#include <memory>
#include <cwchar>
#include <algorithm>
#include <cmath>

using json = nlohmann::json;

// App state owned by main.cpp — serialized here on save, rebuilt on load.
extern std::vector<std::unique_ptr<FenceWindow>> g_fences;
extern bool g_allHidden;

namespace {

// Entries that could not be rebuilt this session (the desktop host was not
// available, or the geometry was degenerate). They are written back verbatim
// by SaveNow so a failed load can never silently erase a saved fence.
json g_orphans = json::array();

// App-wide alignment grid for fence moves (96-DPI design pixels, 0 = off).
int g_snapGrid = 20;

// Global theme: the user's choice (0 dark, 1 light, 2 follow Windows) and the
// palette actually applied last time (0/1). Keeping the two apart lets the
// startup pass leave hand-tuned per-fence colors alone when nothing changed.
int g_theme = 0;
int g_appliedTheme = 0;

// Full path of the running executable. Grows the buffer until the API stops
// truncating: MAX_PATH is not a real limit on modern Windows, and a truncated
// path would point the settings file at the wrong directory.
std::wstring ExePath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            return buf;
        }
        if (buf.size() >= 32768) return {};   // the API cannot return more
        buf.resize(buf.size() * 2);
    }
}

// nlohmann stores narrow strings as UTF-8; the app works in UTF-16.
std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                        s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring FromUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(),
                                nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(),
                        w.data(), n);
    return w;
}

// Whole small text file reader shared by the config loader and the backup
// validation. Rejects implausible sizes instead of allocating gigabytes:
// a real config is a few KB. GetFileSizeEx keeps the full 64-bit size so a
// huge file cannot wrap around the 64 MiB guard.
constexpr size_t kMaxConfigBytes = 64ULL * 1024 * 1024;
enum class FileRead { Ok, Missing, Unreadable };

FileRead ReadWholeFile(const std::wstring& path, std::string& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        return (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
            ? FileRead::Missing : FileRead::Unreadable;
    }
    LARGE_INTEGER fileSize = {};
    if (!GetFileSizeEx(h, &fileSize) || fileSize.QuadPart < 0 ||
        static_cast<ULONGLONG>(fileSize.QuadPart) > kMaxConfigBytes) {
        CloseHandle(h);
        return FileRead::Unreadable;
    }
    DWORD size = (DWORD)fileSize.QuadPart;
    out.resize(size);
    DWORD got = 0;
    BOOL ok = size == 0 || ReadFile(h, out.data(), size, &got, nullptr);
    CloseHandle(h);
    if (!ok || got != size) {
        out.clear();
        return FileRead::Unreadable;
    }
    return FileRead::Ok;
}

// A config or backup is only trusted when it parses with the root shape
// LoadApp expects. In particular, an object with a non-array "fences" member
// is corrupt, not a legitimate empty layout.
bool HasValidConfigShape(const json& j) {
    return j.is_object() && j.contains("fences") && j["fences"].is_array();
}

bool IsValidConfigFile(const std::wstring& path) {
    std::string txt;
    if (ReadWholeFile(path, txt) != FileRead::Ok) return false;
    json j = json::parse(txt.begin(), txt.end(), nullptr, false);
    return !j.is_discarded() && HasValidConfigShape(j);
}

// Atomic copy (write a sibling .tmp, then rename) so a crash mid-copy can
// never leave a truncated backup behind.
bool CopyFileAtomic(const std::wstring& src, const std::wstring& dst) {
    std::wstring tmp = dst + L".tmp";
    if (!CopyFileW(src.c_str(), tmp.c_str(), FALSE)) return false;
    if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

bool WriteFileAtomic(const std::wstring& path, const std::string& text) {
    std::wstring tmp = path + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    DWORD size = static_cast<DWORD>(text.size());
    BOOL ok = WriteFile(h, text.data(), size, &written, nullptr);
    CloseHandle(h);
    if (!ok || written != size ||
        !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

// Copy a JSON array of 4 numbers into an rgba float[4]; untouched when the
// value is missing or malformed (keeps the design default).
void GetColor4(const json& j, const char* key, float out[4]) {
    if (!j.contains(key) || !j[key].is_array() || j[key].size() != 4) return;
    float values[4];
    for (int i = 0; i < 4; i++) {
        if (!j[key][i].is_number()) return;
        values[i] = j[key][i].get<float>();
        if (!std::isfinite(values[i])) return;
    }
    for (int i = 0; i < 4; i++) out[i] = values[i];
}

json SaveFence(FenceWindow& f) {
    FenceData d = f.GetData();
    const FenceAppearance& app = f.GetRender().Appearance();
    json jf;
    jf["id"]        = ToUtf8(d.id);
    jf["title"]     = ToUtf8(d.title);
    jf["x"]         = d.x;          // screen coords; the ctor converts to
    jf["y"]         = d.y;          // parent-client on creation
    jf["w"]         = d.w;
    // Persist the expanded height even while collapsed: the live height is
    // then just the title pill, and restoring that as the full height would
    // silently shrink the zone on the next expand.
    jf["h"]         = f.ExpandedHeight();
    jf["collapsed"] = f.IsCollapsed();
    jf["bg"]        = { app.bg[0], app.bg[1], app.bg[2], app.bg[3] };
    jf["titleColor"]= { app.title[0], app.title[1], app.title[2], app.title[3] };
    // The rest of the palette is written too: the global theme changes it,
    // and a restart with the same theme must not fall back to the dark
    // defaults for text/accents while keeping a light background.
    jf["borderColor"]  = { app.border[0], app.border[1], app.border[2], app.border[3] };
    jf["sepColor"]     = { app.sep[0], app.sep[1], app.sep[2], app.sep[3] };
    jf["textColor"]    = { app.text[0], app.text[1], app.text[2], app.text[3] };
    jf["iconTextColor"]= { app.iconText[0], app.iconText[1], app.iconText[2], app.iconText[3] };
    jf["accentColor"]  = { app.accent[0], app.accent[1], app.accent[2], app.accent[3] };
    jf["titleAlign"]= app.titleAlign;
    jf["displayMode"]= app.displayMode;
    jf["source"]    = ToUtf8(d.sourceFolder);
    jf["sortCol"]   = d.sortCol;
    jf["sortAsc"]   = d.sortAsc;
    jf["autoSort"]  = d.autoSort;
    jf["autoHeight"]= d.autoHeight;
    jf["titleH"]    = app.titleH;   // physical px (appearance is pre-scaled)
    jf["fontSize"]  = app.fontSize;
    jf["fontName"]  = ToUtf8(app.fontName);
    json icons = json::array();
    for (const IconEntry& e : f.Icons()) {
        icons.push_back({
            { "name", ToUtf8(e.name) },
            { "path", ToUtf8(e.path) },
            { "x", e.x }, { "y", e.y },
        });
    }
    jf["icons"] = std::move(icons);
    return jf;
}

void LoadFence(const json& jf, int legacyOpacity) {
    if (!jf.is_object()) {
        // Preserve malformed entries verbatim instead of silently dropping
        // them on the next save; valid sibling fences can still be loaded.
        g_orphans.push_back(jf);
        return;
    }
    FenceData fd;
    fd.id    = FromUtf8(jf.value("id", std::string()));
    fd.title = FromUtf8(jf.value("title", std::string()));
    fd.x     = jf.value("x", 0);
    fd.y     = jf.value("y", 0);
    fd.w     = jf.value("w", 0);
    fd.h     = jf.value("h", 0);
    fd.autoSort = jf.value("autoSort", false);
    fd.autoHeight = jf.value("autoHeight", false);
    // Des dimensions trop petites signalent une entrée mal formée.
    if (fd.w < 40 || fd.h < 20) {
        g_orphans.push_back(jf);
        return;
    }
    // Les versions précédentes pouvaient enregistrer des zones trop grandes.
    // Réduire leur surface plutôt que rendre leur contenu inaccessible.
    fd.w = std::min(fd.w, kMaxFenceDimension);
    fd.h = std::min(fd.h, std::min(kMaxFenceDimension, kMaxFencePixels / fd.w));

    auto f = std::make_unique<FenceWindow>(fd);
    if (!f->Hwnd()) {                     // no desktop host right now
        g_orphans.push_back(jf);
        return;
    }

    // Appearance: restore exactly the fields the settings panel edits.
    FenceAppearance& app = f->GetRender().Appearance();
    GetColor4(jf, "bg", app.bg);
    GetColor4(jf, "titleColor", app.title);
    if (legacyOpacity < FenceAppearance::kMaxOpacityPercent)
        app.SetOpacityPercent(legacyOpacity);
    GetColor4(jf, "borderColor", app.border);
    GetColor4(jf, "sepColor", app.sep);
    GetColor4(jf, "textColor", app.text);
    GetColor4(jf, "iconTextColor", app.iconText);
    GetColor4(jf, "accentColor", app.accent);
    // config.json is user-editable: clamp every metric the renderer divides
    // by or hands to DirectWrite, so a hand-edited 0 can never crash it.
    app.titleAlign = std::clamp(jf.value("titleAlign", app.titleAlign), 0, 2);
    app.displayMode = std::clamp(jf.value("displayMode", app.displayMode), 0, 1);
    app.titleH     = std::clamp(jf.value("titleH", app.titleH), 1.0f, 400.0f);
    app.fontSize   = std::clamp(jf.value("fontSize", app.fontSize), 1.0f, 512.0f);
    if (jf.contains("fontName") && jf["fontName"].is_string()) {
        std::wstring fn = FromUtf8(jf["fontName"].get<std::string>());
        if (fn.size() >= _countof(app.fontName)) {
            g_orphans.push_back(jf);
            return;
        }
        if (!fn.empty())
            wcscpy_s(app.fontName, _countof(app.fontName), fn.c_str());
    }
    f->GetRender().RebuildStyles();

    fd.sourceFolder = FromUtf8(jf.value("source", std::string()));

    if (jf.contains("sortCol"))
        f->SetSortPreset(std::clamp(jf.value("sortCol", 0), 0, 3),
                         jf.value("sortAsc", true));

    if (!fd.sourceFolder.empty()) {
        f->MapToFolder(fd.sourceFolder);
    } else {
        // Icons: restore positions as saved, then re-snap onto the current grid
        // (a no-op unless the desktop icon size changed between sessions).
        std::vector<IconEntry> icons;
        if (jf.contains("icons") && jf["icons"].is_array()) {
            icons.reserve(jf["icons"].size());
            for (const auto& ji : jf["icons"]) {
                if (!ji.is_object()) continue;
                IconEntry e;
                e.name = FromUtf8(ji.value("name", std::string()));
                e.path = FromUtf8(ji.value("path", std::string()));
                e.x = ji.value("x", 0.0f);
                e.y = ji.value("y", 0.0f);
                if (e.path.empty()) continue;
                icons.push_back(std::move(e));
            }
        }
        f->SetIcons(icons);
        f->RelayoutIcons();
    }

    // Collapse LAST: while expanded the window still has its saved height,
    // so ToggleCollapse remembers the right m_expandedH.
    if (jf.value("collapsed", false)) f->ToggleCollapse();

    g_fences.push_back(std::move(f));
}

} // namespace

namespace Config {

const std::wstring& Path() {
    static const std::wstring p = [] {
        // Portable layout: the settings live next to the executable, so the
        // app can be moved (or carried on a USB stick) together with its
        // configuration. An existing file is read; otherwise SaveNow creates
        // it on the first save.
        std::wstring exe = ExePath();
        std::wstring dir;
        if (!exe.empty()) {
            size_t slash = exe.find_last_of(L"\\/");
            if (slash != std::wstring::npos) dir = exe.substr(0, slash);
        }
        if (dir.empty()) {
            // Cannot happen in a healthy process; fall back to the working
            // directory rather than writing to the drive root.
            wchar_t cwd[MAX_PATH] = {};
            if (GetCurrentDirectoryW(MAX_PATH, cwd)) dir = cwd;
        }
        return dir.empty() ? std::wstring(L"config.json")
                           : dir + L"\\config.json";
    }();
    return p;
}

SaveResult SaveNow(bool unreadableCopyPreserved) {
    json j;
    j["version"]  = 1;
    j["hideAll"]  = g_allHidden;
    j["snapGrid"] = g_snapGrid;
    j["theme"]    = g_theme;
    j["appliedTheme"] = g_appliedTheme;
    json fences = json::array();
    for (const auto& f : g_fences)
        fences.push_back(SaveFence(*f));
    // Entries that could not be rebuilt this session are carried over
    // untouched: a fence that fails to load must never be dropped from disk.
    for (const auto& jo : g_orphans)
        fences.push_back(jo);
    j["fences"] = std::move(fences);
    // Indented on purpose: the tray menu invites users to open this file.
    std::string txt = j.dump(2);
    if (txt.size() > kMaxConfigBytes) return SaveResult::WriteFailed;

    // Atomic replace next to the exe: write .tmp, then rename over the real
    // file (the exe directory always exists, so no directory creation).
    std::wstring path = Path();
    // Keep the last known-good file as config.json.bak before overwriting
    // it. Only a current file that still parses is promoted, so a corrupt
    // config.json can never replace the last good backup.
    std::string previous;
    FileRead read = ReadWholeFile(path, previous);
    if (read == FileRead::Unreadable && !unreadableCopyPreserved)
        return SaveResult::BackupFailed;
    if (read == FileRead::Ok) {
        if (previous == txt) return SaveResult::Saved;
        json prior = json::parse(previous, nullptr, false);
        if (HasValidConfigShape(prior) && !WriteFileAtomic(path + L".bak", previous))
            return SaveResult::BackupFailed;
    }
    return WriteFileAtomic(path, txt) ? SaveResult::Saved : SaveResult::WriteFailed;
}

void MarkDirty() {
    HWND owner = FenceWindow::Owner();
    if (!owner) return;
    // Same-ID SetTimer restarts the countdown — a burst of changes (a drag
    // fires dozens) collapses into one write once things go quiet.
    KillTimer(owner, kSaveRetryTimer);
    SetTimer(owner, kSaveTimer, 800, nullptr);
}

bool LoadApp() {
    std::string txt;
    if (ReadWholeFile(Path(), txt) != FileRead::Ok) return false;

    // allow_exceptions=false: a corrupt file degrades to "no config", and
    // the caller falls back to the defaults instead of failing to start.
    json j = json::parse(txt.begin(), txt.end(), nullptr, false);
    if (j.is_discarded() || !HasValidConfigShape(j)) return false;

    // L'ancien multiplicateur à 100 % ne changeait aucune zone. Une autre
    // valeur est reprise comme opacité commune, puis enregistrée par zone.
    const auto opacity = j.find("fenceOpacityPercent");
    const int legacyOpacity = opacity != j.end() && opacity->is_number_integer()
        ? static_cast<int>(std::clamp(opacity->get<double>(),
                                     static_cast<double>(FenceAppearance::kMinOpacityPercent),
                                     static_cast<double>(FenceAppearance::kMaxOpacityPercent)))
        : FenceAppearance::kMaxOpacityPercent;

    for (const auto& jf : j["fences"]) {
        size_t before = g_fences.size();
        try { LoadFence(jf, legacyOpacity); }
        catch (const json::exception&) {
            // A malformed entry must survive the next save: keep its raw
            // JSON unless LoadFence already parked it as an orphan.
            if (g_fences.size() == before) g_orphans.push_back(jf);
        }
    }

    // An empty array is a legitimate state (the user deleted every fence):
    // do not replace it with the starter layout.
    try { g_allHidden = j.value("hideAll", false); } catch (const json::exception&) {}
    try { g_snapGrid = j.value("snapGrid", g_snapGrid); } catch (const json::exception&) {}
    try { g_theme = j.value("theme", g_theme); } catch (const json::exception&) {}
    try { g_appliedTheme = j.value("appliedTheme", g_appliedTheme); } catch (const json::exception&) {}
    g_theme = std::clamp(g_theme, 0, 2);
    g_appliedTheme = std::clamp(g_appliedTheme, 0, 1);
    if (g_allHidden)
        for (auto& f : g_fences) f->Hide();
    if (legacyOpacity < FenceAppearance::kMaxOpacityPercent) MarkDirty();
    return true;
}

int SnapGrid() { return g_snapGrid; }

void SetSnapGrid(int designPx) {
    if (designPx < 0) designPx = 0;
    if (designPx == g_snapGrid) return;
    g_snapGrid = designPx;
    MarkDirty();
}

bool AutoStartEnabled() {
    wchar_t stored[1024] = {};
    DWORD cb = sizeof(stored);
    if (RegGetValueW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            L"openFences", RRF_RT_REG_SZ, nullptr, stored, &cb) != ERROR_SUCCESS)
        return false;
    // The app is portable: if it has been moved since the entry was written,
    // the command still points at the old location, and logon would start
    // nothing while the menu showed a check mark. Heal the value in place.
    std::wstring want = L"\"" + ExePath() + L"\"";
    if (_wcsicmp(stored, want.c_str()) != 0)
        SetAutoStart(true);
    return true;
}

void SetAutoStart(bool enable) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            0, KEY_SET_VALUE, &key) != ERROR_SUCCESS)
        return;
    if (enable) {
        std::wstring exe = ExePath();
        if (exe.empty()) {
            RegCloseKey(key);
            return;
        }
        // Quote the path — it may contain spaces (C:\Program Files\…).
        std::wstring cmd = std::wstring(L"\"") + exe + L"\"";
        RegSetValueExW(key, L"openFences", 0, REG_SZ,
            (const BYTE*)cmd.c_str(),
            (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(key, L"openFences");   // absent = disabled
    }
    RegCloseKey(key);
}

int Theme() { return g_theme; }

int AppliedTheme() { return g_appliedTheme; }

void SetTheme(int choice) {
    choice = std::clamp(choice, 0, 2);
    if (choice == g_theme) return;
    g_theme = choice;
    MarkDirty();
}

void SetAppliedTheme(int effective) {
    effective = std::clamp(effective, 0, 1);
    if (effective == g_appliedTheme) return;
    g_appliedTheme = effective;
    MarkDirty();
}

bool WindowsPrefersLight() {
    DWORD value = 0;
    DWORD cb = sizeof(value);
    // Missing value (older builds, stripped profiles) means the dark default
    // the app has always shipped with; only a real 1 switches to light.
    if (RegGetValueW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &value, &cb)
            != ERROR_SUCCESS)
        return false;
    return value != 0;
}

bool BackupAvailable() {
    return IsValidConfigFile(Path() + L".bak");
}

bool RestoreBackup() {
    std::wstring bak = Path() + L".bak";
    if (!IsValidConfigFile(bak)) return false;
    return CopyFileAtomic(bak, Path());
}

} // namespace Config
